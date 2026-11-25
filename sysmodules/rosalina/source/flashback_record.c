/*
*   This file is part of Luma3DS
*   Copyright (C) 2026 LiamTrader
*
*   This program is free software: you can redistribute it and/or modify
*   it under the terms of the GNU General Public License as published by
*   the Free Software Foundation, either version 3 of the License, or
*   (at your option) any later version.
*
*   This program is distributed in the hope that it will be useful,
*   but WITHOUT ANY WARRANTY; without even the implied warranty of
*   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
*   GNU General Public License for more details.
*
*   You should have received a copy of the GNU General Public License
*   along with this program.  If not, see <http://www.gnu.org/licenses/>.
*
*   Additional Terms 7.b and 7.c of GPLv3 apply to this file:
*       * Requiring preservation of specified reasonable legal notices or
*         author attributions in that material or in the Appropriate Legal
*         Notices displayed by works containing it.
*       * Prohibiting misrepresentation of the origin of that material,
*         or requiring that modified versions of such material be marked in
*         reasonable ways as different from the original version.
*/

// Flashback: the capture queue, staging, the writer, and starting and
// stopping recording (see flashback_internal.h).

#include <3ds.h>
#include <string.h>
#include "flashback_internal.h"
#include "csvc.h"
#include "fmt.h"
#include "menu.h"
#include "utils.h"

// Work memory (staging for frames and audio, and a capture buffer), allocated
// from the SYSTEM region when recording starts, never from the running game,
// and sized for the current resolution. The address is clear of the
// screenshot/menu framebuffer cache at 0x0D000000.
#define FLASHBACK_MEM_ADDR      0x0D800000

// Owned by the flashback thread.
bool  g_active;                         // memory allocated + ring file open
u8   *g_mem;
IFile g_ring;
u32   g_head;                           // next ring slot to write
volatile u32 g_count;                   // valid ring slots

// Grid slots each ring slot is shown for after its own: the ones where neither
// screen had changed (nothing to store), and the ones whose frame should have
// been recorded but wasn't (the thread fell behind, or a capture failed), which
// g_missed counts. Saving repeats the slot that many extra times, so clips
// keep real-time speed. (In g_mem, like the rest of what's known about the
// slots: see flashbackUseMem.)
u16  *g_repeat;
u16  *g_missed;

// What each ring slot holds: the top screen's frame (its size, or 0 if it was
// the same as before), then the bottom screen's on the next word (the same
// way), and how each is stored (FLASHBACK_FRAME_*). A frame as big as its
// screen's pixels is stored as it is (it wouldn't have gotten smaller).
u32  *g_slotLen;
u32  *g_slotBotLen;
u8   *g_slotFlags;
u32  *g_slotOffset;

// Staged frames are packed one after another, each taking only what it
// compressed to (rounded up to FLASHBACK_STAGE_ALIGN), and staging is used
// round and round: a frame that might not fit before the end goes at the start.
// Frames typically compress to a third or a half, so two or three times as
// many fit as uncompressed, and a card's slow spell (see
// docs/flashback-design.md, "Staging") is waited out for two or three times as
// long. A frame is only started where there's room for it uncompressed: its
// size is only known once it's compressed. Frame number p (counting every
// frame ever staged) has entry p % FLASHBACK_STAGE_ENTRIES: where it starts,
// its ring slot (so any ring size works) and its size. g_stageProduced -
// g_stageConsumed frames are waiting, oldest first; both counters only ever
// increase (and stay in step with the entries when they wrap, there being a
// power of two of them).
#ifndef FLASHBACK_STAGE_ALIGN
#define FLASHBACK_STAGE_ALIGN       0x1000      // a page; a multiple of the SD sector (writes are rounded up to whole ones)
#endif
u32 g_stageSlots;                      // staging size, in uncompressed frames (flashbackStart)
u32 g_stageBytes;                       // ...and in bytes (flashbackLayout)
static u32 g_stageHead;                 // where the frame after the newest staged one may go (packer thread)
static u32 g_stageOff[FLASHBACK_STAGE_ENTRIES];      // where each staged frame starts in staging
static u32 g_stageRingIdx[FLASHBACK_STAGE_ENTRIES];  // ring slot of each staged frame
static u32 g_stageLen[FLASHBACK_STAGE_ENTRIES];      // bytes to write for each staged frame
static u32 g_stagePart[FLASHBACK_STAGE_ENTRIES];     // the part of a recording each staged frame is in
static volatile u32 g_stageProduced;    // frames staged (packer thread)
static volatile u32 g_stageConsumed;    // frames written or given up on (writer thread)
volatile bool g_writeFailed;            // a ring write failed (writer -> capture thread)
bool g_ringLost;                        // a save couldn't reopen/recreate the ring file
LightEvent g_writeEvent;                // signaled when a frame is staged

// The capture queue (see FLASHBACK_CAPTURE_BUFS_MAX).
u32 g_capBufs;                          // capture buffers in use (flashbackStart)
u32 g_capStride;                        // bytes between them (the first at g_frameOffset)
static volatile u32 g_capProduced;      // frames captured (capture thread)
static volatile u32 g_capConsumed;      // frames packed (packer thread): their buffers are free again
static u32 g_capAudioFrame[FLASHBACK_CAPTURE_BUFS_MAX];    // where the audio was at each capture
static u32 g_capMissedBefore[FLASHBACK_CAPTURE_BUFS_MAX];  // grid slots missed just before it (copies of the frame before)
static u8 g_capSecBuf[FLASHBACK_CAPTURE_BUFS_MAX];         // which of its buffers the second screen was captured into with it
                                                           // (FLASHBACK_NO_BUFFER: it wasn't)
static u32 g_capPart[FLASHBACK_CAPTURE_BUFS_MAX];          // the part of a recording it's in
static u64 g_capTicks[FLASHBACK_CAPTURE_BUFS_MAX];         // how long each capture took (stats)
static volatile u32 g_capTicksTotal;    // all captures' time, wrapping (stats: compressing leaves it out)
u32 g_pendingMissed;                    // capture thread: grid slots missed since the last capture
u64 g_capWaited;                        // how long the last capture slept, waiting out a buffer swap (flashbackCapture)
LightEvent g_packEvent;                 // signaled when a frame is captured

Result flashbackCreateDirectory(FS_Archive archive, const char *path)
{
    Result res = FSUSER_CreateDirectory(archive, fsMakePath(PATH_ASCII, path), 0);
    return (u32)res == 0xC82044BE ? 0 : res; // already exists
}

// ---------------------------------------------------------------------------
// Recordings
// ---------------------------------------------------------------------------
//
// With a recording (FLASHBACK_MODE_RECORDING), nothing goes round: everything
// is kept, from when recording is turned on until it's turned off, in files of
// FLASHBACK_PART_SECONDS each at most, "parts" (<name>_part01.flb,
// _part02.flb, ...). Each one is a clip like the ones a save makes (see
// flashback_clip.c), and Flashback Studio plays and exports them one after
// another. Unlike the ring's, a part's frames don't each have a slot of their
// own in its file: they're written one after another, each from the next
// 512-byte boundary, so a part takes the room its frames do and no more
// (about half a ring's), and its index says where each one is. On the SD
// cards tried, frames written that way took less time, and fewer were
// dropped, than in slots (see docs/flashback-design.md, "Recordings").
//
// A file's room is made before its frames need it: growing a file holds up the
// SD card, for seconds at times, more than an Old 3DS's staging can wait out.
// The first part's file is made as big as a part can get before anything is
// recorded (flashbackRecStart), as the ring is. The next part's is made while
// a part is written, and it and the part being written grow
// FLASHBACK_REC_STEP at a time, ahead of their frames, whenever the writer has
// nothing to write (flashbackRecGrowAhead). Only if that falls behind does a
// frame wait for its file to grow (flashbackRecRoom). A part's file ends up
// as big as its frames, inputs and index: flashbackWritePartTail trims it.
//
// The next part starts without a pause: once a part has lasted its length, the
// capture thread starts the next one with a frame it captures both screens for
// (flashbackCaptureNext). The packer stores that frame's screens whole, as a
// clip starts, and the writer writes it and the ones after it to the next
// part's file, and finishes the part before it (its inputs, index and trailer:
// flashbackRecFinishReady) while the frames after it wait in staging. What's
// known about the ring's slots, and the inputs' records, are kept long enough
// for that: for a part and the slots that can be waiting after it (see
// flashbackLayout).
//
// Each part has its audio ring at the start of its file, as a clip does, with
// the audio from where its first frame was captured to where the next part's
// was; an audio chunk around where a part starts goes in both. Which parts a
// chunk goes in is only known once it's known that no part starts before its
// end: the capture thread says up to where that is (g_recAudioSettled, after
// each frame), and the writer writes a chunk only then.

// Parts started (capture thread): part p starts with the frame captured at
// audio frame g_recPartAudio[p % FLASHBACK_REC_PARTS_HELD] and grid slot
// g_recPartGrid[...]; none starts before audio frame g_recAudioSettled.
volatile u32 g_recParts;
static u32 g_recPartAudio[FLASHBACK_REC_PARTS_HELD];
static u32 g_recPartGrid[FLASHBACK_REC_PARTS_HELD];
static volatile u32 g_recAudioSettled;
static u32 g_recPartTries;              // frames captured since the next part was due, without the second screen
volatile bool g_recSecondDue;           // (see flashbackCapture)

// The packer: the part of the frame it packed last, and the ring slot each part
// starts at (g_recPartSlot[p % FLASHBACK_REC_PARTS_HELD]). And the grid slots
// missed so far (copies), for the Flashback screen.
static u32 g_packPart;
static u32 g_recPartSlot[FLASHBACK_REC_PARTS_HELD];
volatile u32 g_recMissed;

// The writer: the parts' files, while they're open...
typedef struct FlashbackRecPart {
    IFile file;
    u64 size;                   // the file's size (see flashbackRecRoom)
    u32 pos;                    // where its next frame goes
    u32 audioFirst, audioEnd;   // the audio frames written to it (none: both 0)
    u32 audioMissed, audioFull; // g_audioMissed and g_audioFull as it was made
} FlashbackRecPart;
static FlashbackRecPart g_recPart[2];   // part p's at p % 2: parts g_recDone to g_recOpened - 1 are open
static u32 g_recOpened;                 // parts whose files were opened (or couldn't be made)
static volatile u32 g_recDone;          // parts finished
static volatile u32 g_recVideoPart;     // the part of the last frame written: the ones before it have all of theirs
static u32 g_recTailMax;                // the room a part's inputs and index can take (flashbackPartTailMax)
volatile bool g_recFull;
// ...the next part's file, made ahead of it (g_recNextFor: that part + 1; 0:
// none), whether making room ahead is over (a step failed: the SD card is
// nearly full), and whether the writer is taking a step (see flashbackStop)...
static FlashbackRecPart g_recNext;
static u32 g_recNextFor;
static bool g_recNoRoom;
static volatile bool g_recGrowing;
// ...the recording's name (its files' but for "_partNN.flb"), and the parts
// finished as clips, their frames, and the ones that couldn't be.
static char g_recName[64];
static u32 g_recSaved, g_recSavedFrames, g_recLost;

static void flashbackRecPath(char *out, u32 part)
{
    sprintf(out, "%s_part%02lu.flb", g_recName, (unsigned long)(part + 1));
}

static void flashbackRecDelete(u32 part)
{
    char path[96];
    FS_Archive archive;
    flashbackRecPath(path, part);
    if (R_SUCCEEDED(FSUSER_OpenArchive(&archive, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""))))
    {
        FSUSER_DeleteFile(archive, fsMakePath(PATH_ASCII, path));
        FSUSER_CloseArchive(archive);
    }
}

// The room a part's file has at least: its audio ring, and room for its inputs
// and index (flashbackPartTailMax).
static inline u64 flashbackRecBase(void)
{
    return (u64)g_videoOffset + g_recTailMax;
}

// The most room a part's file can need: as well, a frame's room for each ring
// slot a part can have (all but one: see the check in flashbackPackFrame). (At
// most what a file can be: in practice it stays under that, see
// flashbackRingSlots.)
static u64 flashbackRecFullSize(void)
{
    u64 size = flashbackRecBase() + (u64)(g_ringSlots - 1) * g_slotStride;
    return size < FLASHBACK_FILE_MAX ? size : FLASHBACK_FILE_MAX;
}

// Makes part 'part's file, empty, as 'p' (writer thread, and
// flashbackRecStart for the first). Returns false if it couldn't be made.
static bool flashbackRecMake(FlashbackRecPart *p, u32 part)
{
    char path[96];
    FS_Archive archive;
    memset(p, 0, sizeof(*p));
    flashbackRecPath(path, part);
    if (R_FAILED(FSUSER_OpenArchive(&archive, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""))))
        return false;
    Result res = IFile_OpenFromArchive(&p->file, archive, fsMakePath(PATH_ASCII, path), FS_OPEN_CREATE | FS_OPEN_WRITE);
    FSUSER_CloseArchive(archive);
    if (R_FAILED(res))
        return false;
    FSFILE_SetPriority(p->file.handle, FLASHBACK_FS_PRIORITY);     // (behind the game's reads, as the ring)
    return true;
}

// Sets part file 'p's size (writer thread, and flashbackRecStart).
static bool flashbackRecResize(FlashbackRecPart *p, u64 size)
{
    if (R_FAILED(IFile_SetSize(&p->file, size)))
        return false;
    p->size = size;
    return true;
}

// Gives part file 'p' 'want' bytes, or with the SD card nearly full, as much
// as it has room for of 'need' (at least) rounded up to a megabyte, or just
// 'need'. Returns false if there's no room even for that.
static bool flashbackRecGrow(FlashbackRecPart *p, u64 want, u64 need)
{
    u64 mb = (need + 0xFFFFF) & ~0xFFFFFull;
    if (want < need)
        want = need;
    return flashbackRecResize(p, want) || (mb < want && flashbackRecResize(p, mb)) ||
           (need < mb && need < want && flashbackRecResize(p, need));
}

// Closes part file 'p', part 'part's, and deletes it.
static void flashbackRecDrop(FlashbackRecPart *p, u32 part)
{
    IFile_Close(&p->file);
    flashbackRecDelete(part);
}

// Gives up the next part's file made ahead, if there is one: the recording
// ends, or the SD card is nearly full and the part being written needs its
// room. Then no more room is made ahead (the part's file is made when it
// starts, if there's room for it then).
static void flashbackRecDropNext(void)
{
    if (g_recNextFor != 0)
        flashbackRecDrop(&g_recNext, g_recNextFor - 1);
    g_recNextFor = 0;
    g_recNoRoom = true;
}

// Makes sure part file 'p' has room for 'len' more bytes of frames, and its
// inputs and index after them (writer thread). Mostly it has: room is made
// ahead (flashbackRecGrowAhead). If not, the frame waits for a step now. With
// the SD card nearly full, the next part's file made ahead is given up for it.
// Returns false if there's no room for it.
static bool flashbackRecRoom(FlashbackRecPart *p, u32 len)
{
    u64 need = (u64)p->pos + len + g_recTailMax;
    if (need <= p->size)
        return true;
    u64 want = p->size + FLASHBACK_REC_STEP, full = flashbackRecFullSize();
    if (want > full)
        want = full;
    if (flashbackRecGrow(p, want, need))
        return true;
    bool next = g_recNextFor != 0;
    flashbackRecDropNext();
    return next && flashbackRecGrow(p, want, need);
}

// Opens the files of the parts started that the writer hasn't opened yet, two
// open at most (writer thread): the one made ahead for it, or else one made
// now (then its frames wait for that). Either way, with room for at least a
// step of frames. The audio and frames of a part whose file couldn't be made
// aren't written, and recording stops: the SD card is full.
static void flashbackRecOpenStarted(void)
{
    while (!g_writeFailed && g_recOpened < g_recParts && g_recOpened - g_recDone < 2)
    {
        u32 part = g_recOpened;
        FlashbackRecPart *p = &g_recPart[part % 2];
        bool ok = true;
        if (g_recNextFor == part + 1)
        {
            *p = g_recNext;
            g_recNextFor = 0;
        }
        else
            ok = flashbackRecMake(p, part);
        u64 base = flashbackRecBase(), want = base + FLASHBACK_REC_STEP, full = flashbackRecFullSize();
        if (want > full)
            want = full;
        if (ok && p->size < want && !flashbackRecGrow(p, want, base))
        {
            flashbackRecDrop(p, part);
            ok = false;
        }
        if (!ok)
        {
            g_recFull = true;
            g_writeFailed = true;
            return;
        }
        p->pos = g_videoOffset;
        p->audioFirst = p->audioEnd = 0;
        p->audioMissed = g_audioMissed;
        p->audioFull = g_audioFull;
        g_recOpened++;
    }
}

// A step of room for part file 'p', up to 'want' bytes (writer thread). If the
// SD card has no room for it, room is no longer made ahead.
static void flashbackRecStepAhead(FlashbackRecPart *p, u64 want)
{
    u64 size = p->size + FLASHBACK_REC_STEP < want ? p->size + FLASHBACK_REC_STEP : want;
    if (!flashbackRecResize(p, size))
        g_recNoRoom = true;
}

// Takes a step of room ahead, if one's due (see flashbackRecGrowAhead).
static bool flashbackRecGrowStep(void)
{
    u64 full = flashbackRecFullSize();
    u32 opened = g_recOpened, parts = g_recParts;

    // The part being written: FLASHBACK_REC_AHEAD past its frames.
    if (opened > g_recDone)
    {
        FlashbackRecPart *p = &g_recPart[(opened - 1) % 2];
        u64 want = (u64)p->pos + g_recTailMax + FLASHBACK_REC_AHEAD;
        if (want > full)
            want = full;
        if (p->size < want)
        {
            flashbackRecStepAhead(p, want);
            return true;
        }
    }

    // The next part's file, once the part being written is the only one open:
    // made, then given its audio ring, its index's room and
    // FLASHBACK_REC_AHEAD of frames.
    if (opened != parts || opened - g_recDone != 1)
        return false;
    if (g_recNextFor != opened + 1)
    {
        if (flashbackRecMake(&g_recNext, opened))
            g_recNextFor = opened + 1;
        else
            g_recNoRoom = true;
        return true;
    }
    u64 want = flashbackRecBase() + FLASHBACK_REC_AHEAD;
    if (want > full)
        want = full;
    if (g_recNext.size >= want)
        return false;
    flashbackRecStepAhead(&g_recNext, want);
    return true;
}

// While a recording's writer has nothing to write (writer thread): a step of
// making room ahead of the frames, if one's due (flashbackRecGrowStep).
// Returns whether it took one: the writer then writes whatever came
// meanwhile, and asks again. Not once the recording is stopping: its files
// are being finished (flashbackStop waits for a step under way).
bool flashbackRecGrowAhead(void)
{
    g_recGrowing = true;
    __sync_synchronize();   // (said before it looks: see flashbackStop)
    bool stepped = g_mode == FLASHBACK_MODE_RECORDING && g_active && !preTerminationRequested && !g_writeFailed &&
                   !g_recNoRoom && g_recAudioSettled != UINT32_MAX && g_stageProduced == g_stageConsumed &&
                   flashbackRecGrowStep();
    __sync_synchronize();
    g_recGrowing = false;
    return stepped;
}

// Whether audio frames 'first' to 'first' + 'n' - 1 go in part 'p' (of
// 'parts' started): they're from its first frame's on, and before the next
// part's.
static bool flashbackRecAudioIn(u32 p, u32 parts, u32 first, u32 n)
{
    return (p == 0 || first + n > g_recPartAudio[p % FLASHBACK_REC_PARTS_HELD]) &&
           (p + 1 >= parts || first < g_recPartAudio[(p + 1) % FLASHBACK_REC_PARTS_HELD]);
}

// Writes audio frames 'first' to 'first' + 'n' - 1, 'len' bytes from 'src', to
// the parts they go in, at 'pos' in their audio rings. Returns false if that
// can't be done yet: a part may yet start before they end, or one they go in
// has no file yet. *ok says whether the writes went well.
static bool flashbackRecWriteAudio(const u8 *src, u32 len, u64 pos, u32 first, u32 n, bool *ok)
{
    u32 settled = g_recAudioSettled;
    __sync_synchronize();   // (the parts started before it, as the capture thread left them)
    u32 parts = g_recParts;
    if (first + n > settled)
        return false;
    for (u32 p = g_recDone; p < parts; p++)
        if (p >= g_recOpened && flashbackRecAudioIn(p, parts, first, n))
            return false;

    *ok = true;
    for (u32 p = g_recDone; p < g_recOpened; p++)
    {
        if (!flashbackRecAudioIn(p, parts, first, n))
            continue;
        FlashbackRecPart *part = &g_recPart[p % 2];
        u64 total;
        part->file.pos = pos;
        if (R_FAILED(IFile_Write(&part->file, &total, src, len, 0)) || total != len)
        {
            *ok = false;
            continue;
        }
        if (part->audioEnd == 0)
            part->audioFirst = first;
        part->audioEnd = first + n;
    }
    return true;
}

// Writes the staged frame 'e' to its part's file, after the frames before it
// (writer thread). A frame of the next part means the part before has all its
// frames written (g_recVideoPart). After a failed write (or with the SD card
// full), frames are only discarded.
static void flashbackRecWriteFrame(u32 e)
{
    u32 part = g_stagePart[e];
    if (part != g_recVideoPart)
    {
        __sync_synchronize();   // (the frames before it written, before it's said: flashbackDrainWrites)
        g_recVideoPart = part;
    }
    if (g_writeFailed)
        return;
    if (part >= g_recOpened)
    {
        g_writeFailed = true;   // (never: its file is made as it starts)
        return;
    }

    FlashbackRecPart *p = &g_recPart[part % 2];
    u32 len = (g_stageLen[e] + 511) & ~511;     // (within the frame's space in staging: see FLASHBACK_STAGE_ALIGN)
    if (len > g_slotStride)
        len = g_slotStride;
    u64 t0 = svcGetSystemTick(), total;
    if (!flashbackRecRoom(p, len))
    {
        g_recFull = true;
        g_writeFailed = true;
        return;
    }
    p->file.pos = p->pos;
    if (R_FAILED(IFile_Write(&p->file, &total, g_mem + g_stageOff[e], len, 0)) || total != len)
    {
        g_writeFailed = true;
        return;
    }
    g_slotOffset[g_stageRingIdx[e]] = p->pos;
    p->pos += len;
    g_writeTotalUs += (u32)((svcGetSystemTick() - t0) * 1000000 / SYSCLOCK_ARM11);
    g_writeTotalFrames++;
}

// Finishes part 'part', whose ring slots end before 'endSlot' (writer thread,
// or flashbackStop's once the writer is idle): writes its inputs, index and
// trailer after its frames, which makes it a clip (flashbackWritePartTail),
// and closes it. A part without frames is deleted, and so is one that couldn't
// be finished (it can't be read without its index): a write failed, and
// recording stops, as after any failed write.
static void flashbackRecFinish(u32 part, u32 endSlot)
{
    if (part < g_recOpened)
    {
        FlashbackRecPart *p = &g_recPart[part % 2];
        FlashbackPartTail t = {
            .dataEnd = p->pos,
            .firstSlot = g_recPartSlot[part % FLASHBACK_REC_PARTS_HELD],
            .endSlot = endSlot,
            .gridFirst = g_recPartGrid[part % FLASHBACK_REC_PARTS_HELD],
            .audioFirst = p->audioFirst,
            .audioEnd = p->audioEnd,
            .audioMissed = g_audioMissed - p->audioMissed,
            .audioFull = g_audioFull - p->audioFull,
        };
        bool empty = t.firstSlot == endSlot;
        u32 frames = empty ? 0 : flashbackWritePartTail(&p->file, &t);
        IFile_Close(&p->file);
        if (frames == 0)
        {
            flashbackRecDelete(part);
            if (!empty)
            {
                g_recLost++;
                g_writeFailed = true;
            }
        }
        else
        {
            g_recSaved++;
            g_recSavedFrames += frames;
        }
    }
    __sync_synchronize();   // (done with the part, before it's said)
    g_recDone = part + 1;
    if (g_recOpened < g_recDone)
        g_recOpened = g_recDone;    // (one whose file couldn't be made)
}

// Finishes the oldest open part once all its frames are written (the next
// part's have started), and all its audio: up to where the next part's first
// frame was captured. Returns whether it did (writer thread).
static bool flashbackRecFinishReady(void)
{
    u32 part = g_recDone;
    if (part >= g_recVideoPart)
        return false;
    if (g_audio && g_audioFlushed < g_recPartAudio[(part + 1) % FLASHBACK_REC_PARTS_HELD] && !g_writeFailed)
        return false;
    flashbackRecFinish(part, g_recPartSlot[(part + 1) % FLASHBACK_REC_PARTS_HELD]);
    return true;
}

// Starts a recording (flashbackStart): names it after the time, and makes its
// first part's file. The ring file isn't used, so it's deleted: its room on
// the SD card is the recording's now.
static Result flashbackRecStart(FS_Archive archive)
{
    char dateTimeStr[32];
    FSUSER_DeleteFile(archive, fsMakePath(PATH_ASCII, FLASHBACK_RING_FILE));
    dateTimeToString(dateTimeStr, osGetTime(), true);
    sprintf(g_recName, FLASHBACK_DIR "/rec_%s", dateTimeStr);

    // No part started until its file is ready: the writer thread runs all the
    // while, and would make part 0's file itself on seeing a part started that
    // isn't open (a second open of the same file, counted as a second part).
    g_recParts = 0;
    g_recPartAudio[0] = 0;
    g_recPartGrid[0] = 0;
    g_recAudioSettled = 0;
    g_recPartTries = 0;
    g_recSecondDue = false;
    g_packPart = 0;
    g_recPartSlot[0] = 0;
    g_recMissed = 0;
    g_recOpened = 0;
    g_recDone = 0;
    g_recVideoPart = 0;
    g_recFull = false;
    g_recSaved = g_recSavedFrames = g_recLost = 0;
    g_recNextFor = 0;
    g_recNoRoom = false;
    g_recTailMax = (flashbackPartTailMax() + 511) & ~511;

    // The first part's file, as big as a part can get, so that its frames
    // never wait for room: made now, before anything's recorded, as the ring
    // is. (Near a full SD card, with what room there is, which then grows as
    // the frames need it.)
    u64 base = flashbackRecBase(), full = flashbackRecFullSize();
    FlashbackRecPart *p = &g_recPart[0];
    bool ok = flashbackRecMake(p, 0);
    if (ok && !flashbackRecResize(p, full) &&
        !flashbackRecGrow(p, base + FLASHBACK_REC_STEP < full ? base + FLASHBACK_REC_STEP : full, base))
    {
        flashbackRecDrop(p, 0);
        ok = false;
    }
    if (!ok)
        return -1;
    p->pos = g_videoOffset;
    p->audioMissed = g_audioMissed;
    p->audioFull = g_audioFull;
    g_recOpened = 1;
    __sync_synchronize();   // (opened before it's started: see above)
    g_recParts = 1;
    return 0;
}

// Ends a recording (flashbackStop, with every frame and all the audio
// written): finishes the parts still open, and says how it went on the
// Flashback screen (g_lastSaveResult: frames saved, 0 if none were
// recorded, or -3 if a part couldn't be finished).
static void flashbackRecEnd(void)
{
    while (g_recDone < g_recOpened)
    {
        u32 part = g_recDone;
        flashbackRecFinish(part, part + 1 < g_recParts ? g_recPartSlot[(part + 1) % FLASHBACK_REC_PARTS_HELD] : g_head);
    }
    flashbackRecDropNext();     // (a part that never started)
    g_lastSaveParts = g_recSaved;
    g_lastSaveSeconds = g_recSavedFrames / g_fps;
    g_lastSaveResult = g_recLost != 0 ? -3 : (s32)g_recSavedFrames;
    if (g_recSaved != 0)
    {
        char path[96];
        flashbackRecPath(path, 0);
        strcpy(g_lastClip, path + sizeof(FLASHBACK_DIR));   // (the name, without the folder)
    }
}

// ---------------------------------------------------------------------------
// Ring file
// ---------------------------------------------------------------------------

// Writes the next whole chunk of staged audio to the audio ring, or with
// 'unfinished', the frames of an unfinished chunk too (for a save; the chunk is
// written again once it's complete). Returns false if there was nothing to write
// (with a recording: nothing that can be written yet, see "Recordings").
static bool flashbackWriteAudio(bool unfinished)
{
    if (!g_audio)
        return false;

    u32 consumed = g_audioConsumed;     // always the start of a chunk
    u32 pending = g_audioProduced - consumed;
    if (pending < FLASHBACK_AUDIO_CHUNK_FRAMES && !(unfinished && pending != 0 && g_audioFlushed != consumed + pending))
        return false;
    __sync_synchronize();   // see the staged frames before writing them

    u32 n = pending < FLASHBACK_AUDIO_CHUNK_FRAMES ? pending : FLASHBACK_AUDIO_CHUNK_FRAMES;
    if (!g_writeFailed)
    {
        u64 total;
        bool ok = true;
        // (An unfinished chunk rounded up to whole sectors also overwrites the
        // start of the chunk's next frames: the ring's oldest audio, outside
        // any clip, and rewritten anyway once the chunk is complete.)
        u32 len = (n * FLASHBACK_AUDIO_FRAME_BYTES + 511) & ~511;
        const u8 *src = g_mem + g_audioStageOffset + (consumed % g_audioStageFrames) * FLASHBACK_AUDIO_FRAME_BYTES;
        u64 pos = (u64)(consumed % g_audioCapFrames) * FLASHBACK_AUDIO_FRAME_BYTES;
        if (g_mode == FLASHBACK_MODE_RECORDING)
        {
            if (!flashbackRecWriteAudio(src, len, pos, consumed, n, &ok))
                return false;
        }
        else
        {
            g_ring.pos = pos;
            ok = R_SUCCEEDED(IFile_Write(&g_ring, &total, src, len, 0)) && total == len;
        }
        if (!ok)
            g_writeFailed = true;
    }

    __sync_synchronize();   // finish with the staging before handing it back
    g_audioFlushed = consumed + n;
    if (n == FLASHBACK_AUDIO_CHUNK_FRAMES)
        g_audioConsumed = consumed + n;
    return true;
}

// Writes every staged frame to its ring slot, oldest first. Only the frame's
// (compressed) bytes are written, rounded up to whole SD sectors so the card
// never has to read back a partially covered one. Staged audio goes first: its
// writes are small and its staging is the smaller margin. Runs on the writer
// thread, or inline as frames are packed if the writer couldn't be started.
// (A recording's frames go to their part's file instead, and its parts' files
// are made and finished here too: see "Recordings".)
static void flashbackWritePending(void)
{
    bool recording = g_mode == FLASHBACK_MODE_RECORDING;
    for (;;)
    {
        if (recording)
            flashbackRecOpenStarted();
        if (flashbackWriteAudio(g_audioFlushRequest))
            continue;
        if (recording && flashbackRecFinishReady())
            continue;

        u32 consumed = g_stageConsumed;
        if (g_stageProduced == consumed)
            return;
        __sync_synchronize();   // see the staged frame, its ring slot and size before using them

        u32 e = consumed % FLASHBACK_STAGE_ENTRIES;

        // After a failure, frames are only discarded, so the capture thread
        // can stop recording without waiting on a broken card.
        if (recording)
            flashbackRecWriteFrame(e);
        else if (!g_writeFailed)
        {
            u64 total;
            u32 len = (g_stageLen[e] + 511) & ~511;     // (within the frame's space in staging: see FLASHBACK_STAGE_ALIGN)
            if (len > g_slotStride)
                len = g_slotStride;
            u64 t0 = svcGetSystemTick();

            g_ring.pos = g_videoOffset + (u64)g_stageRingIdx[e] * g_slotStride;   // pre-sized file: always an overwrite
            if (R_FAILED(IFile_Write(&g_ring, &total, g_mem + g_stageOff[e], len, 0)) || total != len)
                g_writeFailed = true;
            else
            {
                g_writeTotalUs += (u32)((svcGetSystemTick() - t0) * 1000000 / SYSCLOCK_ARM11);
                g_writeTotalFrames++;
            }
        }

        __sync_synchronize();   // finish with the frame's staging before handing it back
        g_stageConsumed = consumed + 1;
    }
}

void flashbackWriterThreadMain(void)
{
    // Keep going after termination is requested until recording has stopped
    // (flashbackStop): the capture thread waits for everything staged to be
    // written before closing the ring file, or finishing a recording's files.
    while (!preTerminationRequested || g_active || g_stageProduced != g_stageConsumed)
    {
        LightEvent_WaitTimeout(&g_writeEvent, 100 * 1000 * 1000LL);
        flashbackWritePending();
        // (A recording's files: room made ahead of the frames, a step at a
        // time, while there's nothing to write; the frames that came during a
        // step are written before the next.)
        while (flashbackRecGrowAhead())
            flashbackWritePending();
    }
}

// Waits until every staged frame (and audio, unfinished chunk included) has
// been written, so the ring file and the staging memory can be used or freed
// by the capture thread. Audio capture must be paused (flashbackAudioPause).
// (With a recording, also until every part before the last frame's is
// finished: the writer is done with them.)
void flashbackDrainWrites(void)
{
    g_audioFlushRequest = true;
    if (!g_writerRunning)
        flashbackWritePending();
    else
    {
        while (g_stageProduced != g_stageConsumed || g_audioFlushed != g_audioProduced ||
               (g_mode == FLASHBACK_MODE_RECORDING && g_recDone < g_recVideoPart))
        {
            LightEvent_Signal(&g_writeEvent);
            svcSleepThread(1 * 1000 * 1000LL);
        }
    }
    g_audioFlushRequest = false;
    __sync_synchronize();
}

// ---------------------------------------------------------------------------
// Starting and stopping, capturing and packing
// ---------------------------------------------------------------------------

// Opens (creating it if needed) the ring file at its full size. Allocating the
// whole ring up front claims the SD space now rather than during gameplay, and
// a full card fails here instead of mid-recording. Contents don't matter to a
// new buffer (g_count starts at 0); reopening an existing ring keeps them.
// (At FLASHBACK_FS_PRIORITY before it's sized: claiming that much of the card
// takes it a while.)
Result flashbackOpenRing(FS_Archive archive)
{
    Result res = IFile_OpenFromArchive(&g_ring, archive, fsMakePath(PATH_ASCII, FLASHBACK_RING_FILE),
                                       FS_OPEN_CREATE | FS_OPEN_READ | FS_OPEN_WRITE);
    if (R_SUCCEEDED(res))
    {
        FSFILE_SetPriority(g_ring.handle, FLASHBACK_FS_PRIORITY);
        res = IFile_SetSize(&g_ring, g_videoOffset + (u64)g_ringSlots * g_slotStride);
        if (R_FAILED(res))
            IFile_Close(&g_ring);
    }
    return res;
}

// The recorder's memory (g_memSize at FLASHBACK_MEM_ADDR) is taken in pieces of
// at most FLASHBACK_MEM_CHUNK, one after another, so it's still one range of
// addresses: a New 3DS's kernel turns down single requests of ~14 MB and more
// ("out of range") with that much memory free. Returns the first failure,
// with whatever was taken given back.
#define FLASHBACK_MEM_CHUNK     (4 * 1024 * 1024)

static Result flashbackAllocMem(u32 size)
{
    u32 tmp;
    for (u32 off = 0; off < size; off += FLASHBACK_MEM_CHUNK)
    {
        u32 n = size - off < FLASHBACK_MEM_CHUNK ? size - off : FLASHBACK_MEM_CHUNK;
        Result res = svcControlMemoryEx(&tmp, FLASHBACK_MEM_ADDR + off, 0, n,
                                        MEMOP_ALLOC | MEMOP_REGION_SYSTEM, MEMPERM_READWRITE, true);
        if (R_FAILED(res))
        {
            for (u32 o = 0; o < off; o += FLASHBACK_MEM_CHUNK)
                svcControlMemory(&tmp, FLASHBACK_MEM_ADDR + o, 0, FLASHBACK_MEM_CHUNK, MEMOP_FREE, 0);
            return res;
        }
    }
    return 0;
}

static void flashbackFreeMem(u32 size)
{
    u32 tmp;
    for (u32 off = 0; off < size; off += FLASHBACK_MEM_CHUNK)
        svcControlMemory(&tmp, FLASHBACK_MEM_ADDR + off, 0, size - off < FLASHBACK_MEM_CHUNK ? size - off : FLASHBACK_MEM_CHUNK,
                         MEMOP_FREE, 0);
}

Result flashbackStart(void)
{
    Result res;
    FS_Archive archive;

    flashbackAudioPause();

    // As much staging as there's memory for: more than the base only while
    // that leaves FLASHBACK_MEM_MARGIN free; then the base, halving down to the
    // least, then capture buffers (down to 1), and short of memory even then,
    // less audio staging.
    u64 sysFree = (u64)osGetMemRegionFree(MEMREGION_SYSTEM);
    g_stageSlots = FLASHBACK_STAGE_SLOTS_MAX;
    g_capBufs = FLASHBACK_CAPTURE_BUFS_MAX;
    g_audioStageFrames = FLASHBACK_AUDIO_STAGE_FRAMES;
    for (;;)
    {
        flashbackLayout();
        if (g_stageSlots > FLASHBACK_STAGE_SLOTS_BASE && (u64)g_memSize + FLASHBACK_MEM_MARGIN > sysFree)
        {
            g_stageSlots /= 2;
            continue;
        }
        res = flashbackAllocMem(g_memSize);
        if (R_SUCCEEDED(res))
            break;
        if (g_stageSlots > FLASHBACK_STAGE_SLOTS_MIN)
            g_stageSlots /= 2;
        else if (g_capBufs > 1)
            g_capBufs /= 2;
        else if (g_audio && g_audioStageFrames > FLASHBACK_AUDIO_STAGE_FRAMES_MIN)
            g_audioStageFrames = FLASHBACK_AUDIO_STAGE_FRAMES_MIN;
        else
            return res;
    }
    flashbackUseMem((u8 *)FLASHBACK_MEM_ADDR);

    res = FSUSER_OpenArchive(&archive, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""));
    if (R_SUCCEEDED(res))
    {
        res = flashbackCreateDirectory(archive, FLASHBACK_DIR);
        if (R_SUCCEEDED(res))
            res = g_mode == FLASHBACK_MODE_RECORDING ? flashbackRecStart(archive) : flashbackOpenRing(archive);
        FSUSER_CloseArchive(archive);
    }

    if (R_FAILED(res))
    {
        flashbackFreeMem(g_memSize);
        g_mem = NULL;
        return res;
    }

    flashbackNewRing();
    g_pendingMissed = 0;    // (the capture queue is empty: flashbackStop drained it)
    flashbackAudioReset();
    flashbackInputReset();
    g_writeFailed = false;
    g_ringLost = false;
    g_active = true;
    flashbackResetStats();
    return 0;
}

static void flashbackFillMissed(u32 missed);
static bool flashbackPackFrame(void);

// What a reader of the ring has on each screen, once it has read the newest
// slot. Only against that frame can one go unstored for being the same, or be
// stored as what changed. Packer thread (and the capture thread once it has
// drained it).
//
// The first screen's (see FlashbackPriority) is the frame in the capture
// buffer before the one being packed (g_priRef), or not (nothing stored yet, or
// the buffers have held something else since).
//
// The second screen's is the last of its frames that was stored: not every one
// is (see flashbackPackFrame), and a reader keeps the one before. It's in the
// second screen's buffer g_secRefBuf, which the capture thread leaves alone
// (flashbackCaptureFrame), or nowhere (FLASHBACK_NO_BUFFER, as for the first
// screen's).
static bool g_priRef;
static volatile u8 g_secRefBuf = FLASHBACK_NO_BUFFER;

// The second screen's next frame is to be stored whole, in a slot of its own
// if need be: set with every FLASHBACK_KEY_SLOTS-th slot, until that's done.
// (The capture thread reads it: flashbackCapture.)
volatile bool g_secKeyDue;

// The room a frame of the second screen's is taken to need beside the first
// screen's in a slot: whole (what the last one took and an eighth, or more
// than the room that the last one tried didn't fit), and as what changed (more
// than the room that didn't do for the last one tried, against the same frame).
// With less room, it isn't tried: it would be compressed for nothing, frame
// after frame, at the first screen's expense.
static u32 g_secWholeNeed, g_secDeltaNeed;

// How much of the frame being packed is as it was in the frame before, for
// each screen (flashbackSameShare): worked out once, though packing it can
// take several tries (while staging has no room).
static bool g_cmpDone;
static u32 g_cmpPri, g_cmpSec;
static u32 g_cmpPriUpTo, g_cmpSecUpTo;  // ...and how many of its first pixels are known to be the same
static u64 g_cmpTicks;

// The capture buffers no longer hold the frame before (they're new, or a save
// built the clip's index over them): each screen's next frame is stored whole.
void flashbackForgetFrames(void)
{
    g_priRef = false;
    g_secRefBuf = FLASHBACK_NO_BUFFER;
    g_secKeyDue = true;
    g_secWholeNeed = g_secDeltaNeed = 0;
    g_cmpDone = false;
}

// An empty ring: the first frame stored starts it.
void flashbackNewRing(void)
{
    g_head = 0;
    g_count = 0;
    g_packPart = 0;
    memset(g_repeat, 0, g_ringSlots * sizeof(*g_repeat));
    memset(g_missed, 0, g_ringSlots * sizeof(*g_missed));
    flashbackForgetFrames();
}

// As many captured frames can wait as there are buffers, less the one that
// keeps the frame before (see FLASHBACK_CAPTURE_BUFS_MAX).
static inline u32 flashbackCaptureQueue(void)
{
    return g_capBufs > 1 ? g_capBufs - 1 : 1;
}

// Whether packing is falling behind (packer thread): 'queued' frames are
// captured and not packed yet, this one included, and 'staged' staged and not
// written, the oldest of them the 'consumed'-th. It is when the next frame is
// already captured and waiting (the processor is behind), or staging is over
// half full (the SD card is). Half of all of it: a New 3DS's staging, up to
// ~25 MB, lets frames wait out a slow card for seconds first, and an Old 3DS's,
// ~3 MB, for under one. The second screen's frames give way then (see
// flashbackPackFrame), before the first screen's have to.
static bool flashbackFallingBehind(u32 queued, u32 staged, u32 consumed)
{
    if (queued >= 2)
        return true;
    if (staged == 0)
        return false;
    // (From the oldest staged frame to where the next one may go, round the
    // end if it's there: all of staging when the two meet.)
    u32 tail = g_stageOff[consumed % FLASHBACK_STAGE_ENTRIES];
    u32 used = g_stageHead > tail ? g_stageHead - tail : g_stageBytes - tail + g_stageHead;
    return used > g_stageBytes / 2;
}

// Waits until every captured frame is packed, then gives the grid slots missed
// since the last capture to it (as copies). Before the ring's state is used for
// a save, or the memory freed.
void flashbackDrainCaptures(void)
{
    while (g_capProduced != g_capConsumed)
    {
        if (g_packRunning)
            LightEvent_Signal(&g_packEvent);
        else if (flashbackPackFrame())
            continue;
        svcSleepThread(1 * 1000 * 1000LL);
    }
    __sync_synchronize();
    flashbackFillMissed(g_pendingMissed);
    g_pendingMissed = 0;
}

// (A recording ends here: once everything is written, its last part is
// finished, and any before it that weren't yet.)
void flashbackStop(void)
{
    if (!g_active)
        return;

    bool recording = g_mode == FLASHBACK_MODE_RECORDING;
    flashbackDrainCaptures();   // (before the writer: packing hands it frames)
    if (recording)
    {
        __sync_synchronize();
        g_recAudioSettled = UINT32_MAX;     // (no part starts after this: all the audio can be written)
    }
    flashbackAudioPause();
    flashbackDrainWrites();     // the writer must be done with the file and slots
    if (recording)
    {
        // (The writer looks at g_recAudioSettled after saying it's taking a
        // step, and it was set before this looks: no step starts now.)
        __sync_synchronize();
        while (g_recGrowing)
            svcSleepThread(1 * 1000 * 1000LL);
        flashbackRecEnd();
    }
    else
        IFile_Close(&g_ring);
    flashbackFreeMem(g_memSize);
    g_mem = NULL;
    g_active = false;
    g_count = 0;
}

// Stores a screen's frame at 'dst', in 'room' bytes at most: as what changed
// since 'ref', the frame before it (if 'ref' isn't NULL, and that comes out
// smaller than the frame; its first 'sameUpTo' pixels are known to be the
// same), or else, if 'whole', whole: compressed, or if 'raw' (or it wouldn't
// get smaller) as it is, upright. With 'huff' it's compressed into
// g_packedOffset first, and packed tighter with Huffman codes from there.
// Returns its size, or 0 if there's no room for it, and in *flags how it's
// stored (as the top screen's FLASHBACK_FRAME_ bits).
static u32 flashbackPackScreen(FlashbackHuffman *huff, const u16 *frame, const u16 *ref, u32 sameUpTo, u32 w, u32 h,
                               u8 *dst, u32 room, bool raw, bool whole, u32 *flags)
{
    u32 rawBytes = w * h * 2;
    *flags = 0;
    if (room < 16)
        return 0;

    if (!raw)
    {
        u8 *ops = huff != NULL ? g_mem + g_packedOffset : dst;
        u32 cap = huff != NULL || room > rawBytes ? rawBytes : room;
        u32 opsLen = ref != NULL ? flashbackCompressDelta(frame, ref, w * h, ops, cap, sameUpTo)
                                 : flashbackCompress(frame, w, h, ops, cap);
        if (opsLen != 0 && opsLen < rawBytes && opsLen <= room)
        {
            u32 len = huff != NULL ? flashbackHuffman(huff, ops, opsLen, dst) : opsLen;
            if (huff != NULL && len != 0)
                *flags = FLASHBACK_FRAME_TOP_CODES;
            else if (huff != NULL)
            {
                memcpy(dst, ops, opsLen);   // (no smaller with codes)
                len = opsLen;
            }
            if (ref != NULL)
                *flags |= FLASHBACK_FRAME_TOP_DELTA;
            return len;
        }
        if (ref != NULL)    // (what changed takes more than the frame does, or than there's room for: whole, then)
            return whole ? flashbackPackScreen(huff, frame, NULL, 0, w, h, dst, room, false, true, flags) : 0;
    }

    if (room < rawBytes)
        return 0;
    flashbackColumnsToRows(frame, w, h, (u16 *)dst);
    return rawBytes;
}

// The PC tests' way in: what became of each frame packed (see tests/flashback).
#ifndef FLASHBACK_PACKED_HOOK
#define FLASHBACK_PACKED_HOOK(priLen, secLen, ownLen, secKept, secTried) ((void)(secKept), (void)(secTried))
#endif

// Hands a slot's worth at 'off' in staging to the writer, for ring slot
// 'slot': the top screen's frame (topLen bytes; 0: none), and after it the
// bottom screen's (botLen bytes; 0: none). (With a recording, for its part
// 'part'.)
static void flashbackStageSlot(u32 off, u32 slot, u32 topLen, u32 botLen, u32 flags, u32 audioFrame, u32 part)
{
    u32 len = botLen != 0 ? ((topLen + 3) & ~3u) + botLen : topLen;
    g_repeat[slot] = 0;
    g_missed[slot] = 0;
    if (g_slotOffset != NULL)
        g_slotOffset[slot] = UINT32_MAX;    // (not written yet: see flashbackWritePartTail)
    g_slotLen[slot] = topLen;
    g_slotBotLen[slot] = botLen;
    g_slotFlags[slot] = (u8)flags;
    g_slotAudioFrame[slot] = audioFrame;
    u32 e = g_stageProduced % FLASHBACK_STAGE_ENTRIES;
    g_stageOff[e] = off;
    g_stageRingIdx[e] = slot;
    g_stageLen[e] = len;
    g_stagePart[e] = part;
    g_stageHead = off + ((len + FLASHBACK_STAGE_ALIGN - 1) & ~(FLASHBACK_STAGE_ALIGN - 1));
    __sync_synchronize();   // frame, place, ring slot and size must be visible before the frame is handed over
    g_stageProduced++;
}

// Packs the oldest captured frame (packer thread): what's new on each screen
// goes into staging, after the newest staged frame, for the writer to put in
// the ring's next slot. Returns false if staging has no room for it yet (the
// SD card is behind): try again a little later.
//
// Each screen is first compared with the frame a reader has (the first
// screen's: the one before, which the capture buffer before this one still
// holds; the second screen's: the last of its frames that was stored, see
// g_secRefBuf):
// - The same: nothing is stored for it. If that goes for both screens, there's
//   no slot either: the newest one is shown for one more grid slot (g_repeat),
//   and nothing is compressed or written. A still screen costs a compare.
// - Much the same (FLASHBACK_DELTA_MIN_SAME): stored as what changed
//   (flashbackCompressDelta).
// - Otherwise whole, as every frame used to be.
// Every FLASHBACK_KEY_SLOTS slots, both screens are stored whole whatever they
// show, so that a clip can start there.
//
// Both screens' frames go in the same slot (the top screen's, then the bottom
// screen's), so the ring is hardly bigger for the second screen, and the SD
// card gets one write. A slot has room for the top screen's frame as it is,
// and frames mostly compress to under half, so there's usually room, the more
// so when the second screen mostly stays put and takes next to nothing. The
// first screen's frames come first, though (see FlashbackPriority):
// - A frame of the second screen's that there isn't room for isn't stored: a
//   clip shows the one before it for longer. The next one is compared with
//   that one, the one a reader still has, so it can still be stored as what
//   changed.
// - It isn't even compressed where it's unlikely to fit (g_secWholeNeed,
//   g_secDeltaNeed).
// - Nor while packing is falling behind (flashbackFallingBehind: the processor
//   or the SD card is): then it would take time or room on the card that the
//   first screen's frames need. On an Old 3DS, in Mario Kart 7, that's where
//   the frames dropped with both screens recorded were, while it dropped none
//   with the top screen alone.
// - Its whole frame, when one is due, is always stored: in a slot of its own
//   if there's no room for it (FLASHBACK_FRAME_UNSHOWN, the slot before the
//   one with the first screen's frame). So however little room the first
//   screen leaves, the second screen has a new picture every
//   FLASHBACK_KEY_SLOTS slots at least, and a clip never starts without one.
//
// With a recording, a frame that starts a part (see "Recordings") is stored
// with both screens whole, as at the ring's start: so that each part reads as
// a clip of its own, from its first slot.
static bool flashbackPackFrame(void)
{
    __sync_synchronize();   // (the captured frame and its details, as the capture thread left them)
    u32 c = g_capConsumed, b = c % g_capBufs;
    const u16 *pri = (const u16 *)(g_mem + g_frameOffset + b * g_capStride);
    const u16 *priBefore = (const u16 *)(g_mem + g_frameOffset + ((c - 1) % g_capBufs) * g_capStride);
    bool refs = g_capBufs > 1;      // (with one buffer, the frame before is gone)
    // (The second screen's frame, if one was captured with this one, and the last one stored.)
    u32 secBuf = g_secBytes != 0 ? g_capSecBuf[b] : FLASHBACK_NO_BUFFER, secRefBuf = g_secRefBuf;
    bool haveSec = secBuf != FLASHBACK_NO_BUFFER;
    const u16 *sec = haveSec ? (const u16 *)(g_mem + g_secOffset + secBuf * g_secStride) : NULL;
    const u16 *secBefore = secRefBuf != FLASHBACK_NO_BUFFER ? (const u16 *)(g_mem + g_secOffset + secRefBuf * g_secStride) : NULL;
    u32 last = (g_head + g_ringSlots - 1) % g_ringSlots;
    bool recording = g_mode == FLASHBACK_MODE_RECORDING;
    u32 part = recording ? g_capPart[b] : 0;
    bool partStart = part != g_packPart;

    // Whole frames are due with every FLASHBACK_KEY_SLOTS-th slot (and the
    // ring's first, and a recording's part's): the first screen's in it, the
    // second screen's with its next frame. (That one may take this slot for
    // itself: the first screen's frame is then in the one after, and whole if
    // that's a FLASHBACK_KEY_SLOTS-th.)
    bool key = g_count == 0 || partStart || g_head % FLASHBACK_KEY_SLOTS == 0 ||
               (haveSec && g_secKeyDue && (g_head + 1) % g_ringSlots % FLASHBACK_KEY_SLOTS == 0);
    if (key)
        g_secKeyDue = true;
    bool secWhole = haveSec && g_secKeyDue;

    if (!g_cmpDone)
    {
        u64 t0 = svcGetSystemTick();
        g_cmpPriUpTo = g_cmpSecUpTo = 0;
        g_cmpPri = refs && g_priRef ? flashbackSameShare(pri, priBefore, g_priBytes, &g_cmpPriUpTo) : 0;
        g_cmpSec = haveSec && !secWhole && secBefore != NULL ? flashbackSameShare(sec, secBefore, g_secBytes, &g_cmpSecUpTo) : 0;
        g_cmpTicks = svcGetSystemTick() - t0;
        g_cmpDone = true;
    }

    bool priSame = !key && g_cmpPri == FLASHBACK_SAME_ALL;
    bool secSame = haveSec && !secWhole && g_cmpSec == FLASHBACK_SAME_ALL;
    // (The newest slot can be shown once more: there is one, and its count isn't at its limit.)
    bool canRepeat = g_count != 0 && (u32)g_repeat[last] + g_capMissedBefore[b] < 0xFFFF;
    // (The first screen's frame is stored even if it's the same, when the
    // newest slot can't be shown again: what changed is a few bytes then.)
    bool storePri = !priSame || !canRepeat;

    // Each screen's frame as stored (0: nothing), how (as the top screen's
    // FLASHBACK_FRAME_ bits), and the second screen's whole frame where it
    // takes a slot for itself.
    u32 priLen = 0, secLen = 0, ownLen = 0, priHow = 0, secHow = 0, off = 0;
    bool secTried = false;      // (the second screen's frame was compressed, stored or not)
    u32 need = (g_slotStride + FLASHBACK_STAGE_ALIGN - 1) & ~(FLASHBACK_STAGE_ALIGN - 1);    // a slot's worth of staging
    u64 packTicks = 0;
    if (storePri || (haveSec && !secSame))
    {
        // Whole frames that wouldn't get smaller are stored as they are
        // (upright). So is the first screen's frame when packing is falling
        // behind (the next frame is already captured and waiting) and the SD
        // card has time to spare (at most half as many frames waiting as the
        // base staging holds uncompressed, which leaves the rest for its
        // pauses): that trades the processor's time for the card's. With the
        // capture queue one frame from full (the next capture would be
        // dropped), up to 3/4 as many may wait. (Counted from the base, at
        // most: staging beyond it is for the card's slow spells, not for
        // this.) The second screen's frame isn't stored then, unless its whole
        // frame is due: there's neither the time nor, mostly, the room.
        //
        // On a New 3DS, a compressed frame is packed tighter with Huffman codes
        // (a fifth less for the card to write: see flashbackHuffman),
        // compressed first into g_packedOffset for that, unless packing is
        // falling behind while the card isn't (at most 3/4 as many frames
        // waiting as the base staging holds): then the processor's time is
        // worth more. An Old 3DS's processor has no time for them: in Ocarina
        // of Time 3D, with the codes, eight times as many frames dropped (3885
        // in 30 minutes, against 456), while its SD card kept up without them.
        u32 consumed = g_stageConsumed, staged = g_stageProduced - consumed;
        u32 queued = g_capProduced - c;
        u32 rawRoom = g_stageSlots < FLASHBACK_STAGE_SLOTS_BASE ? g_stageSlots : FLASHBACK_STAGE_SLOTS_BASE;
        bool storeRaw = queued >= 2 && (staged <= rawRoom / 2 ||
                                        (queued >= flashbackCaptureQueue() && staged <= rawRoom * 3 / 4));
        bool huffman = isN3DS && !storeRaw && (queued < 2 || staged > rawRoom * 3 / 4);
        // (Each screen has codes of its own: the top screen's, then the bottom screen's.)
        FlashbackHuffman *priHuff = huffman ? &g_huff[g_priBottom ? 1 : 0] : NULL;
        FlashbackHuffman *secHuff = huffman ? &g_huff[g_priBottom ? 0 : 1] : NULL;
        // (The second screen's frame may be stored: it changed, and its whole
        // frame is due or packing isn't falling behind. That it is, when the
        // first screen's frame is stored as it is.)
        bool secTry = haveSec && !secSame && (secWhole || !flashbackFallingBehind(queued, staged, consumed));

        // Room for a slot's worth: after the newest staged frame, or at the
        // start of staging if not before its end (the oldest frame, perhaps
        // being written, starts where the free space ends). For two slots'
        // worth where the second is needed to put the frames together: for the
        // second screen's whole frame, which may stay there as a slot of its
        // own, or (the bottom screen first) for the first screen's frame, which
        // goes behind the second screen's in the slot, and so is compressed
        // apart until that one's size is known.
        bool two = storePri && (g_priBottom ? secTry : secWhole);
        u32 want = two ? 2 * need : need;

        // (A recording's ring slots of parts not finished yet aren't used
        // again (see flashbackRecFinish). They never are: there are enough
        // for a part, and as many more as can be staged.)
        if (recording && g_count != 0 &&
            (g_head + g_ringSlots - g_recPartSlot[g_recDone % FLASHBACK_REC_PARTS_HELD]) % g_ringSlots + 2 >= g_ringSlots)
            return false;

        off = staged == 0 ? 0 : g_stageHead;        // (nothing waiting: start over at the start)
        if (staged != 0)
        {
            u32 tail = g_stageOff[consumed % FLASHBACK_STAGE_ENTRIES];
            if (staged + 2 > FLASHBACK_STAGE_ENTRIES)
                return false;
            if (off > tail && off + want > g_stageBytes)
                off = 0;                            // (on round to the start)
            if (off <= tail && off + want > tail)   // (off == tail with frames waiting: staging is full)
                return false;
        }
        u8 *stage = g_mem + off, *spare = stage + need;

        u64 t1 = svcGetSystemTick();
        u32 capTicks1 = g_capTicksTotal;
        u32 how, len;

        // The first screen's frame: at the slot's start if it's the top
        // screen's, or if it's all the slot will hold.
        u8 *priAt = g_priBottom && two ? spare : stage;
        if (storePri)
        {
            bool delta = !key && !storeRaw && g_cmpPri >= FLASHBACK_DELTA_MIN_SAME;
            priLen = flashbackPackScreen(priHuff, pri, delta ? priBefore : NULL, g_cmpPriUpTo, g_priW, g_priH,
                                         priAt, g_slotStride, storeRaw, true, &priHow);
            if (priLen == g_priBytes)
                g_winRawFrames++;
        }

        // The second screen's frame, in what's left of the slot: after the
        // first screen's (the top screen first), or before it, at the slot's
        // start (the bottom screen first: then it's what's left with the first
        // screen's frame moved up behind it).
        u32 at = g_priBottom ? 0 : (priLen + 3) & ~3u;
        u32 room = g_priBottom ? (g_slotStride - priLen) & ~3u : g_slotStride - at;
        if (secWhole)
        {
            // Its whole frame is due: compressed where it has a slot's worth
            // to itself (it always fits one). If it fits beside the first
            // screen's frame too, the two go in one slot; if not, it's a slot
            // of its own. (With nothing of the first screen's, it's the
            // slot's frame.)
            u8 *own = two && !g_priBottom ? spare : stage;
            len = flashbackPackScreen(secHuff, sec, NULL, 0, g_secW, g_secH, own, g_slotStride, false, true, &how);
            secTried = true;
            if (len != 0)
                g_secWholeNeed = len + len / 8;
            secHow = how;
            if (!two || len <= room)
            {
                if (two && !g_priBottom)
                    memcpy(stage + at, own, len);
                secLen = len;
            }
            else
                ownLen = len;
        }
        else if (secTry)
        {
            // As what changed, or whole, whichever it's like and is likely to
            // fit; neither if neither is.
            bool delta = secBefore != NULL && g_cmpSec >= FLASHBACK_DELTA_MIN_SAME && room >= g_secDeltaNeed;
            bool whole = room >= g_secWholeNeed;
            if (delta || whole)
            {
                secLen = flashbackPackScreen(secHuff, sec, delta ? secBefore : NULL, g_cmpSecUpTo, g_secW, g_secH,
                                             stage + at, room, false, whole, &how);
                secTried = true;
                if (secLen != 0)
                {
                    secHow = how;
                    if (!(how & FLASHBACK_FRAME_TOP_DELTA))
                        g_secWholeNeed = secLen + secLen / 8;
                }
                else
                {
                    // (It didn't fit: not tried again in no more room than this.)
                    u32 more = room + room / 8 + 1;
                    if (delta)
                        g_secDeltaNeed = more;
                    if (whole)
                        g_secWholeNeed = more;
                }
            }
        }

        // (The bottom screen first: its frame up behind the top screen's, or
        // to the slot's start with none, unless the top screen's whole frame
        // keeps the slot for itself. Then, between the two frames: zeros.)
        if (g_priBottom && two && ownLen == 0)
            memcpy(stage + ((secLen + 3) & ~3u), spare, priLen);
        u32 firstLen = g_priBottom ? secLen : priLen;
        if (ownLen == 0 && priLen != 0 && secLen != 0)
            memset(stage + firstLen, 0, ((firstLen + 3) & ~3u) - firstLen);

        // (Captures interrupt the packer when they share the system core:
        // their time is the capture's, not this.)
        u64 t2 = svcGetSystemTick();
        u32 capTicks = g_packOnGameCore ? 0 : g_capTicksTotal - capTicks1;
        packTicks = t2 - t1 > capTicks ? (t2 - t1) - capTicks : 0;
    }

    bool secStored = secLen != 0 || ownLen != 0;
    bool secKept = haveSec && (secSame || secStored);       // a reader has the second screen's frame
    g_winCaptureTicks += g_capTicks[b];
    g_winCompressTicks += g_cmpTicks + packTicks;
    g_winPackedBytes += priLen + secLen + ownLen;
    g_winFrames++;

    // Grid slots missed just before this frame: copies of the one before it.
    // (With a recording, of the part before, when this frame starts the next.)
    flashbackFillMissed(g_capMissedBefore[b]);
    if (partStart)
        g_recPartSlot[part % FLASHBACK_REC_PARTS_HELD] = g_head;    // (before the writer sees its frames)

    // In a slot, the top screen's frame comes first, whichever screen does.
    u32 topLen = g_priBottom ? secLen : priLen, botLen = g_priBottom ? priLen : secLen;
    u32 flags = g_priBottom ? secHow | priHow << 2 : priHow | secHow << 2;
    if (priLen == 0 && secLen == 0)
        g_repeat[last]++;   // nothing new to store: the newest slot, once more
    else if (ownLen == 0)
    {
        flashbackStageSlot(off, g_head, topLen, botLen, flags, g_capAudioFrame[b], part);
        g_head = (g_head + 1) % g_ringSlots;
        g_count = g_count + 1 < g_ringSlots ? g_count + 1 : g_ringSlots;
    }
    else
    {
        // The second screen's whole frame in a slot of its own: the slot
        // before this frame's in the ring, so a reader has it by then. In
        // staging (handed over in the order it's used) it's in the second
        // slot's worth if it's the bottom screen's, and the first if it's the
        // top screen's.
        u32 next = (g_head + 1) % g_ringSlots;
        if (g_priBottom)
        {
            flashbackStageSlot(off, g_head, ownLen, 0, secHow | FLASHBACK_FRAME_UNSHOWN, g_capAudioFrame[b], part);
            flashbackStageSlot(off + need, next, 0, priLen, priHow << 2, g_capAudioFrame[b], part);
        }
        else
        {
            flashbackStageSlot(off, next, priLen, 0, priHow, g_capAudioFrame[b], part);
            flashbackStageSlot(off + need, g_head, 0, ownLen, secHow << 2 | FLASHBACK_FRAME_UNSHOWN, g_capAudioFrame[b], part);
        }
        g_head = (g_head + 2) % g_ringSlots;
        g_count = g_count + 2 < g_ringSlots ? g_count + 2 : g_ringSlots;
    }

    FLASHBACK_PACKED_HOOK(priLen, secLen, ownLen, secKept, secTried);

    // What a reader has now is this frame, which the next one is compared with.
    // The second screen's too if it was stored: its buffer is the one kept
    // from now on, and the one kept so far is free. Otherwise (the same, not
    // stored, or none captured) a reader keeps the one it has, and so does the
    // buffer that one is in.
    g_priRef = refs;
    if (secStored)
    {
        g_secRefBuf = refs ? (u8)secBuf : FLASHBACK_NO_BUFFER;
        g_secDeltaNeed = 0;
        if (secWhole)
            g_secKeyDue = false;
    }
    g_cmpDone = false;
    g_packPart = part;
    __sync_synchronize();   // (the buffer kept, before the capture thread sees this frame's as free: flashbackCaptureFrame)
    g_capConsumed++;        // the capture buffer before this one is free again

    if (priLen != 0 || secLen != 0)
    {
        if (g_writerRunning)
            LightEvent_Signal(&g_writeEvent);
        else
            flashbackWritePending();
    }
    return true;
}

// Captures a frame into the next free capture buffer and queues it for the
// packer (capture thread). Returns false if no frame was captured this grid
// slot (the capture failed, or every buffer still waits to be packed).
//
// With a recording, once its part has lasted its length (FLASHBACK_PART_SECONDS
// of grid slots), the next part starts with this frame (see "Recordings"): with
// both screens captured for it (g_recSecondDue), or failing that for a second,
// without. (If the part before that hasn't been finished yet, the next waits.)
static bool flashbackCaptureNext(void)
{
    // (Without the packer thread, whatever the card has room for now.)
    if (!g_packRunning)
        while (g_capProduced != g_capConsumed && flashbackPackFrame())
            ;

    u32 consumed = g_capConsumed;
    if (g_capProduced - consumed >= flashbackCaptureQueue())
        return false;

    u32 b = g_capProduced % g_capBufs;
    u16 *frame = (u16 *)(g_mem + g_frameOffset + b * g_capStride);

    // The second screen's frame goes into one of its buffers that holds
    // neither a frame waiting to be packed nor the one the packer keeps
    // (g_secRefBuf). That's read after g_capConsumed: the packer sets it
    // before it lets a frame go, so the one it's seen keeping here is kept
    // from before the frames seen waiting (which hold any it keeps after).
    u32 secBuf = FLASHBACK_NO_BUFFER;
    if (g_secBytes != 0)
    {
        __sync_synchronize();
        u32 kept = g_secRefBuf, used = kept != FLASHBACK_NO_BUFFER ? 1u << kept : 0;
        for (u32 i = consumed; i != g_capProduced; i++)
            if (g_capSecBuf[i % g_capBufs] != FLASHBACK_NO_BUFFER)
                used |= 1u << g_capSecBuf[i % g_capBufs];
        for (secBuf = 0; secBuf < g_capBufs && (used >> secBuf & 1) != 0; secBuf++)
            ;
        if (secBuf == g_capBufs)
            secBuf = FLASHBACK_NO_BUFFER;   // (never: fewer frames wait than there are buffers)
    }
    u16 *second = secBuf != FLASHBACK_NO_BUFFER ? (u16 *)(g_mem + g_secOffset + secBuf * g_secStride) : NULL;
    bool secondOk = false;

    u32 part = 0;
    bool partDue = false;
    if (g_mode == FLASHBACK_MODE_RECORDING)
    {
        part = g_recParts - 1;
        partDue = flashbackInputSlots() - g_recPartGrid[part % FLASHBACK_REC_PARTS_HELD] >= g_frames &&
                  g_recParts - g_recDone < 2;
    }
    g_recSecondDue = partDue && second != NULL;

    // Where the audio is as the frame is captured (after waiting out a buffer
    // swap that would land mid-read, if one's due: see flashbackCaptureWait).
    flashbackCaptureWait();
    u32 audioFrame = g_audioProduced;

    u64 t0 = svcGetSystemTick();
    if (!flashbackCapture(frame, second, &secondOk))
        return false;
    if (partDue && (second == NULL || secondOk || ++g_recPartTries >= g_fps))
    {
        part++;
        g_recPartAudio[part % FLASHBACK_REC_PARTS_HELD] = audioFrame;
        g_recPartGrid[part % FLASHBACK_REC_PARTS_HELD] = flashbackInputSlots();
        g_recPartTries = 0;
        __sync_synchronize();   // (where it starts, before it's said to have)
        g_recParts = part + 1;
    }
    g_capPart[b] = part;
    g_capSecBuf[b] = secondOk ? (u8)secBuf : FLASHBACK_NO_BUFFER;
    g_capTicks[b] = svcGetSystemTick() - t0 - g_capWaited;      // (the time it took the processor)
    g_capTicksTotal += (u32)g_capTicks[b];
    g_capAudioFrame[b] = audioFrame;
    g_capMissedBefore[b] = g_pendingMissed;
    g_pendingMissed = 0;
    __sync_synchronize();   // the frame and its details before it's queued
    g_capProduced++;

    if (g_packRunning)
        LightEvent_Signal(&g_packEvent);
    else
        while (g_capProduced != g_capConsumed && flashbackPackFrame())
            ;
    return true;
}

bool flashbackCaptureFrame(void)
{
    bool captured = flashbackCaptureNext();
    // (A recording: the audio up to now can be written, the parts it goes in
    // known. Any part to come starts with a frame captured later.)
    if (g_mode == FLASHBACK_MODE_RECORDING)
    {
        __sync_synchronize();
        g_recAudioSettled = g_audioProduced;
    }
    return captured;
}

// The packer thread: packs captured frames as they come.
void flashbackPackThreadMain(void)
{
    while (!preTerminationRequested)
    {
        LightEvent_WaitTimeout(&g_packEvent, 100 * 1000 * 1000LL);
        while (g_capProduced != g_capConsumed)
            if (!flashbackPackFrame())
                svcSleepThread(1 * 1000 * 1000LL);     // no room in staging yet: the card is behind
    }
}

// Fills 'missed' frame times with copies of the most recent frame.
static void flashbackFillMissed(u32 missed)
{
    if (g_count == 0 || missed == 0)
        return;

    u32 last = (g_head + g_ringSlots - 1) % g_ringSlots;
    u32 repeat = g_repeat[last] + missed, was = g_missed[last] + missed;
    g_repeat[last] = repeat > 0xFFFF ? 0xFFFF : (u16)repeat;
    g_missed[last] = was > 0xFFFF ? 0xFFFF : (u16)was;
    g_recMissed += missed;
}
