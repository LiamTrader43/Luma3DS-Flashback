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

// Flashback: saving clips (see flashback_internal.h).

#include <3ds.h>
#include <string.h>
#include "flashback_internal.h"
#include "fmt.h"
#include "utils.h"

// ---------------------------------------------------------------------------
// Export
// ---------------------------------------------------------------------------

// A slot with the top screen's frame whole: a reader can make out the top
// screen from there on...
static inline bool flashbackSlotHasTopWhole(u32 idx)
{
    return g_slotLen[idx] != 0 && !(g_slotFlags[idx] & FLASHBACK_FRAME_TOP_DELTA);
}

// ...and likewise for the bottom screen's.
static inline bool flashbackSlotHasBottomWhole(u32 idx)
{
    return g_slotBotLen[idx] != 0 && !(g_slotFlags[idx] & FLASHBACK_FRAME_BOTTOM_DELTA);
}

// How many grid slots a slot is shown for: its own and its repeats, or none
// (it's only read: the second screen's whole frame in a slot of its own).
static inline u32 flashbackSlotShownFor(u32 idx)
{
    return g_slotFlags[idx] & FLASHBACK_FRAME_UNSHOWN ? 0 : 1 + g_repeat[idx];
}

// Of a slot's 'copies' (how many grid slots it's shown for in a clip), the ones
// that were missed captures: all the slot's, short of its own frame.
static inline u32 flashbackMissedOf(u32 idx, u32 copies)
{
    return copies == 0 ? 0 : g_missed[idx] < copies ? g_missed[idx] : copies - 1;
}

FlashbackClipPlan flashbackPlanClip(void)
{
    FlashbackClipPlan plan = { 0, 0, 0, 0, 0 };
    u32 frameTimes = 0;

    // Walk back from the newest slot until the slots (with their repeats)
    // cover the clip length; the oldest one may be partly cut. (It's one
    // that's shown, then: one that isn't only ends up oldest when the ring has
    // no more.)
    while (plan.slots < g_count && frameTimes < g_frames)
    {
        u32 idx = (g_head + g_ringSlots - 1 - plan.slots) % g_ringSlots;
        frameTimes += flashbackSlotShownFor(idx);
        plan.slots++;
    }

    plan.trimFirst = frameTimes > g_frames ? frameTimes - g_frames : 0;
    plan.frames = frameTimes - plan.trimFirst;

    // Then back to the slot a reader has to start from: the oldest one's frames
    // may be what changed since the ones before, and so on back to whole ones.
    // So back to the nearest slot with the top screen's frame whole, or the
    // nearest with the bottom screen's, whichever is further: both are stored
    // whole every FLASHBACK_KEY_SLOTS slots, give or take the few the second
    // screen's can come late (the ring has more slots than a clip has frames
    // for these). With none of a screen's that near (the second screen wasn't
    // captured for a while), it has no picture until its next whole frame.
    // (While a screen changes altogether at every frame, every slot has it
    // whole.)
    u32 topKey = UINT32_MAX, botKey = g_botBytes != 0 ? UINT32_MAX : 0;
    for (u32 lead = 0; plan.slots != 0 && lead < FLASHBACK_LEAD_MAX && plan.slots + lead <= g_count &&
                       (topKey == UINT32_MAX || botKey == UINT32_MAX); lead++)
    {
        u32 idx = (g_head + g_ringSlots - plan.slots - lead) % g_ringSlots;
        if (topKey == UINT32_MAX && flashbackSlotHasTopWhole(idx))
            topKey = lead;
        if (botKey == UINT32_MAX && flashbackSlotHasBottomWhole(idx))
            botKey = lead;
    }
    if (topKey != UINT32_MAX)
        plan.lead = topKey;
    if (botKey != UINT32_MAX && botKey > plan.lead)
        plan.lead = botKey;

    for (u32 i = 0; i < plan.slots; i++)
    {
        u32 idx = (g_head + g_ringSlots - plan.slots + i) % g_ringSlots;
        plan.missed += flashbackMissedOf(idx, flashbackSlotShownFor(idx) - (i == 0 ? plan.trimFirst : 0));
    }
    return plan;
}

// The ring slot of the plan's i-th slot (the lead slots first), and how many
// grid slots it's shown for (0 for a lead slot, and for one that's never
// shown: they're only read).
static inline u32 flashbackPlanSlot(const FlashbackClipPlan *plan, u32 i, u32 *copies)
{
    u32 idx = (g_head + g_ringSlots - plan->slots - plan->lead + i) % g_ringSlots;
    *copies = i < plan->lead ? 0 : flashbackSlotShownFor(idx) - (i == plan->lead ? plan->trimFirst : 0);
    return idx;
}

// The oldest audio frame the ring still holds: all but the oldest chunk, which
// a partly written chunk (see flashbackWriteAudio) may have overwritten.
static u32 flashbackAudioOldest(void)
{
    u32 held = g_audioCapFrames - FLASHBACK_AUDIO_CHUNK_FRAMES;
    return g_audioFlushed > held ? g_audioFlushed - held : 0;
}

// Saved audio positions (in samples) count from this audio frame on: a whole
// number of rings back, so sample i is still at (i % capacity) in the ring,
// and one ring before the oldest frame held, so a frame whose audio is older
// than that still gets a position (where the audio reads as silence). Counted
// from the ring's start, they'd pass 2^32 after ~36 hours of recording.
static u32 flashbackAudioBase(void)
{
    u32 oldest = flashbackAudioOldest();
    return oldest >= g_audioCapFrames ? (oldest / g_audioCapFrames - 1) * g_audioCapFrames : 0;
}

// The saved audio position of audio frame 'frame' (counted since the ring started).
static u32 flashbackAudioSampleOf(u32 frame)
{
    u32 base = flashbackAudioBase();
    return frame > base ? (frame - base) * FLASHBACK_AUDIO_FRAME_SAMPLES : 0;
}

// Clip file format (<clip>.flb): the ring file itself, renamed, with an index
// and a trailer appended. Saving this way copies no frame or audio data, so it
// takes a few seconds however long the clip is; Flashback Studio
// (https://github.com/LiamTrader43/Flashback-Studio) plays it on Windows and
// the 3DS, and on Windows exports it as a video. Keep
// those readers in step with any change here.
//
// What follows is the layout from before clips had FLASHBACK_CLIP_SCREENS in
// their version, which every clip saved now has: see "With
// FLASHBACK_CLIP_SCREENS" below for what that changes (the index entries, and
// what a slot holds). The rest still stands.
//
// Version 1, recorded without audio:
//   [ring slots]    slot i at offset i * slotStride: a compressed frame (packed
//                   with Huffman codes if it starts with 0xFF), or the raw
//                   frame if its size is slotBytes (see the top of
//                   flashback_compress.c)
//   [inputs]        FlashbackClipInputs, then frameCount x FlashbackInput: the
//                   inputs during each of the clip's frames, copies included
//                   (see flashback_input.c). Where they start is the trailer's
//                   inputOffset (0 in clips from before inputs were recorded).
//                   Readers that don't know them skip them: they find the index
//                   from the trailer.
//   [index]         entryCount x { u32 slot, u32 size, u32 copies }: the clip's
//                   frames oldest first, each slot shown 'copies' times
//   [trailer]       FlashbackClipTrailer, the last 48 bytes of the file
//
// Version 3, recorded with audio:
//   [audio ring]    audio.capacity stereo PCM16 samples: sample i (counting from
//                   when the ring started) at audio.offset + (i % capacity) * 4
//   [ring slots]    as in version 1, after the audio ring (from a 64 KB boundary)
//   [inputs]        as in version 1
//   [index]         entryCount x { u32 offset, u32 size, u32 copies, u32 audioPos }:
//                   as in version 1, but with each frame's offset in the file,
//                   and the audio sample at which it's first shown (each copy
//                   comes sampleRate / fps samples after the one before)
//   [audio info]    FlashbackClipAudioInfo (32 bytes), including which samples
//                   the ring holds (first .. end - 1)
//   [trailer]       FlashbackClipTrailer, as in version 1
//
// (Version 2 is a clip without audio, compacted by Flashback Studio.)
// All values little-endian. Frames are RGB565, top row first.
//
// FLASHBACK_CLIP_HUFFMAN in the version: frames may be packed with Huffman
// codes (see flashbackHuffman). Readers from before that turn such a clip down
// as made by a newer Flashback, rather than showing it wrong.
//
// With FLASHBACK_CLIP_SCREENS in the version (likewise):
//   - An index entry is { u32 offset, u32 topSize, u32 bottomSize, u32 copies,
//     u32 audioPos, u32 flags }, with or without audio (audioPos 0 without):
//     what's new at one moment. The top screen's frame is at 'offset',
//     topSize bytes (0: it's as it was), and the bottom screen's on the next
//     multiple of 4 after it, bottomSize bytes (0: as it was, or the clip has
//     no bottom screen). The entry is shown for 'copies' frames; the low bits
//     of 'flags' say how the frames are stored (FLASHBACK_FRAME_*: as what
//     changed since the frame before on that screen, and packed with Huffman
//     codes, which a frame's first byte no longer tells), and its high 16 how
//     many of the copies were missed captures (the rest of the extra ones:
//     nothing had changed).
//   - An entry can have 0 copies: it's only read, for what it leaves on the
//     screens, which the entries after it may be stored as changes to. The
//     first entries are such (the ones before the first one shown, from the
//     nearest with each screen's frame whole), and so is the second screen's
//     whole frame (the bottom screen's, or the top screen's when the bottom
//     one comes first: see FlashbackPriority) where it has a slot of its own:
//     the entry before the one with the other screen's frame of the same
//     moment. A screen without a whole frame yet has no picture.
//   - The trailer's last word is the bottom screen's frames' width | height
//     << 16 (0: none); its width and height are the top screen's.
//   - The ring has more slots than the clip has frames (flashbackRingSlots).
//
// A recording's files ("parts": see "Recordings" in flashback_record.c) are
// clips of this kind too, but for where their frames are: one after another
// (each from a 512-byte boundary), not each in a slot of its own. Their index
// says where, as any clip's does. A part's first entry has both screens' frames
// whole (or the first two, the second screen's in a slot of its own), and its
// audio ring holds its audio from its first frame on. The parts of one
// recording are <name>_part01.flb, _part02.flb and so on, each going on from
// where the one before ends.

#define FLASHBACK_CLIP_MAGIC            0x4B424C46  // "FLBK"
#define FLASHBACK_CLIP_VERSION          1
#define FLASHBACK_CLIP_VERSION_AUDIO    3
#define FLASHBACK_CLIP_HUFFMAN          0x100
#define FLASHBACK_CLIP_SCREENS          0x200
#define FLASHBACK_CLIP_ENTRY_SIZE       24

typedef struct FlashbackClipTrailer {
    u32 magic;
    u32 version;
    u32 width, height, fps;
    u32 slotStride;     // bytes between ring slots
    u32 slotBytes;      // size of an uncompressed frame
    u32 entryCount;     // index entries
    u32 frameCount;     // frames in the clip, copies included
    u32 indexOffset;    // where the index starts
    u32 inputOffset;    // where the inputs start (0: none)
    u32 bottomSize;     // the bottom screen's frames: width | height << 16 (0: not recorded)
} FlashbackClipTrailer;
_Static_assert(sizeof(FlashbackClipTrailer) == 48, "the clip trailer is 48 bytes");

#define FLASHBACK_CLIP_INPUT_MAGIC      0x49424C46  // "FLBI"
#define FLASHBACK_CLIP_INPUT_VERSION    1

typedef struct FlashbackClipInputs {
    u32 magic;
    u32 version;
    u32 count;          // records that follow: one per frame of the clip (frameCount)
    u32 recordSize;     // sizeof(FlashbackInput)
} FlashbackClipInputs;
_Static_assert(sizeof(FlashbackClipInputs) == 16, "the clip inputs' header is 16 bytes");

typedef struct FlashbackClipAudioInfo {
    u32 sampleRate;     // in millihertz
    u16 channels;       // 2
    u16 bitsPerSample;  // 16
    u32 offset;         // where the audio ring starts
    u32 capacity;       // samples the ring has room for: sample i is at offset + (i % capacity) * 4
    u32 first;          // the oldest sample held
    u32 end;            // one past the newest sample held
    u32 missed;         // audio frames (of 160 samples) filled with silence because the recorder missed them...
    u32 full;           // ...of which because its buffer was full (the SD card was busy)
} FlashbackClipAudioInfo;
_Static_assert(sizeof(FlashbackClipAudioInfo) == 32, "the clip audio info is 32 bytes");

// Builds the clip's inputs (a record for every frame, copies included) into
// 'buf'; returns their size.
static u32 flashbackBuildClipInputs(const FlashbackClipPlan *plan, u8 *buf)
{
    FlashbackClipInputs *h = (FlashbackClipInputs *)buf;
    h->magic = FLASHBACK_CLIP_INPUT_MAGIC;
    h->version = FLASHBACK_CLIP_INPUT_VERSION;
    h->count = plan->frames;
    h->recordSize = sizeof(FlashbackInput);
    flashbackInputLatest(plan->frames, (FlashbackInput *)(h + 1));
    return sizeof(*h) + plan->frames * sizeof(FlashbackInput);
}

// Builds the clip's index, audio info (with audio) and trailer into 'buf';
// returns their size.
static u32 flashbackBuildClipIndex(const FlashbackClipPlan *plan, u32 indexOffset, u32 inputOffset, u8 *buf)
{
    u32 *entry = (u32 *)buf;
    for (u32 i = 0; i < plan->lead + plan->slots; i++)
    {
        u32 copies;
        u32 idx = flashbackPlanSlot(plan, i, &copies);
        *entry++ = g_videoOffset + idx * g_slotStride;
        *entry++ = g_slotLen[idx];
        *entry++ = g_slotBotLen[idx];
        *entry++ = copies;
        // (The oldest entry shown may start a few copies in: see flashbackPlanClip.)
        *entry++ = !g_audio || copies == 0 ? 0 : flashbackAudioSampleOf(g_slotAudioFrame[idx]) +
                                                 flashbackAudioSamplesFor(i == plan->lead ? plan->trimFirst : 0);
        *entry++ = (g_slotFlags[idx] & FLASHBACK_FRAME_STORED) | flashbackMissedOf(idx, copies) << 16;
    }

    if (g_audio)
    {
        FlashbackClipAudioInfo *a = (FlashbackClipAudioInfo *)entry;
        memset(a, 0, sizeof(*a));
        a->sampleRate = FLASHBACK_AUDIO_RATE_MHZ;
        a->channels = 2;
        a->bitsPerSample = 16;
        a->offset = 0;
        a->capacity = g_audioCapFrames * FLASHBACK_AUDIO_FRAME_SAMPLES;
        a->end = flashbackAudioSampleOf(g_audioFlushed);
        a->first = flashbackAudioSampleOf(flashbackAudioOldest());
        a->missed = g_audioMissed;
        a->full = g_audioFull;
        entry = (u32 *)(a + 1);
    }

    FlashbackClipTrailer *t = (FlashbackClipTrailer *)entry;
    memset(t, 0, sizeof(*t));
    t->magic = FLASHBACK_CLIP_MAGIC;
    t->version = (g_audio ? FLASHBACK_CLIP_VERSION_AUDIO : FLASHBACK_CLIP_VERSION) | FLASHBACK_CLIP_HUFFMAN |
                 FLASHBACK_CLIP_SCREENS;
    t->width = g_w;
    t->height = g_h;
    t->fps = g_fps;
    t->slotStride = g_slotStride;
    t->slotBytes = g_slotBytes;
    t->entryCount = plan->lead + plan->slots;
    t->frameCount = plan->frames;
    t->indexOffset = indexOffset;
    t->inputOffset = inputOffset;
    t->bottomSize = g_botW | g_botH << 16;
    return (u32)((u8 *)(t + 1) - buf);
}

// The most room a clip of 'frames' frames' inputs and index can take. They're
// built at the start of the recorder's memory, which flashbackLayout keeps
// that much of free while saving.
u32 flashbackClipTailMax(u32 frames)
{
    // (An index entry for every slot of the ring, at most.)
    return sizeof(FlashbackClipInputs) + frames * sizeof(FlashbackInput) +
           flashbackRingSlots(frames, g_botBytes != 0) * FLASHBACK_CLIP_ENTRY_SIZE +
           sizeof(FlashbackClipAudioInfo) + sizeof(FlashbackClipTrailer);
}

// ---------------------------------------------------------------------------
// A recording's parts
// ---------------------------------------------------------------------------

// The most room a recording's part's inputs and index can take: it lasts its
// length, and a second more at most (see flashbackCaptureNext).
u32 flashbackPartTailMax(void)
{
    return flashbackClipTailMax(g_frames + g_fps);
}

// A part's inputs and index are written out through FLASHBACK_REC_TAIL_BUF of
// memory, a bufferful at a time.
typedef struct FlashbackTailOut {
    IFile *file;
    u8 *buf;
    u32 used;
    bool ok;
} FlashbackTailOut;

static void flashbackTailFlush(FlashbackTailOut *o)
{
    u64 total;
    if (o->used != 0 && o->ok)
        o->ok = R_SUCCEEDED(IFile_Write(o->file, &total, o->buf, o->used, 0)) && total == o->used;
    o->used = 0;
}

// Where the next 'len' bytes go (after what's in the buffer is written out, if
// they don't fit).
static u8 *flashbackTailRoom(FlashbackTailOut *o, u32 len)
{
    if (o->used + len > FLASHBACK_REC_TAIL_BUF)
        flashbackTailFlush(o);
    u8 *at = o->buf + o->used;
    o->used += len;
    return at;
}

// Makes a recording's part, its frames written to 'file', a clip (writer
// thread): writes its inputs, index, audio info and trailer after the frames,
// in the clip format above, as a save does. Its index has where each slot's
// frames are in the file (g_slotOffset), and every slot is shown: a part
// starts with both screens' frames whole (flashbackPackFrame). After a failed
// write (the SD card full), it ends with the last slot written before it. The
// file grew ahead of the frames (see flashbackRecRoom): it's cut back to them
// first. Returns the part's frames (copies included), or 0 if writing failed,
// or it has none.
u32 flashbackWritePartTail(IFile *file, const FlashbackPartTail *t)
{
    u32 frames = 0, end = t->firstSlot;
    for (; end != t->endSlot && g_slotOffset[end] != UINT32_MAX; end = (end + 1) % g_ringSlots)
        frames += flashbackSlotShownFor(end);
    if (frames == 0)
        return 0;

    // Positions in its audio ring count from a whole number of rings before
    // its first audio frame (as in a clip: see flashbackAudioBase). (A part
    // that started as recording stopped can have none: its audio is then
    // where its first frame is, and ends there.)
    u32 audioFirst = t->audioFirst, audioEnd = t->audioEnd;
    if (audioEnd == 0)
        audioFirst = audioEnd = g_slotAudioFrame[t->firstSlot];
    u32 base = g_audio ? audioFirst / g_audioCapFrames * g_audioCapFrames : 0;

    // Its inputs: a record for each of its frames, from the grid slot it
    // started at, if they're all still there (they always are: see
    // FLASHBACK_REC_INPUT_EXTRA_SECONDS).
    u32 now = flashbackInputSlots();
    bool inputs = now - t->gridFirst >= frames && now - t->gridFirst < g_inputFrames;
    u32 inputSize = inputs ? sizeof(FlashbackClipInputs) + frames * sizeof(FlashbackInput) : 0;

    FlashbackTailOut o = { file, g_mem + g_recTailOffset, 0, R_SUCCEEDED(IFile_SetSize(file, t->dataEnd)) };
    file->pos = t->dataEnd;
    if (inputs)
    {
        FlashbackClipInputs *h = (FlashbackClipInputs *)flashbackTailRoom(&o, sizeof(*h));
        h->magic = FLASHBACK_CLIP_INPUT_MAGIC;
        h->version = FLASHBACK_CLIP_INPUT_VERSION;
        h->count = frames;
        h->recordSize = sizeof(FlashbackInput);
        for (u32 done = 0; done < frames; )
        {
            u32 n = (FLASHBACK_REC_TAIL_BUF - o.used) / sizeof(FlashbackInput);
            if (n == 0)
            {
                flashbackTailFlush(&o);
                continue;
            }
            if (n > frames - done)
                n = frames - done;
            FlashbackInput *dst = (FlashbackInput *)flashbackTailRoom(&o, n * sizeof(FlashbackInput));
            if (!flashbackInputCopy(t->gridFirst + done, n, dst))
                memset(dst, 0, n * sizeof(*dst));
            done += n;
        }
    }

    u32 entries = 0;
    for (u32 s = t->firstSlot; s != end; s = (s + 1) % g_ringSlots, entries++)
    {
        u32 *entry = (u32 *)flashbackTailRoom(&o, FLASHBACK_CLIP_ENTRY_SIZE);
        u32 copies = flashbackSlotShownFor(s), audioFrame = g_slotAudioFrame[s];
        entry[0] = g_slotOffset[s];
        entry[1] = g_slotLen[s];
        entry[2] = g_slotBotLen[s];
        entry[3] = copies;
        entry[4] = !g_audio || copies == 0 || audioFrame < base ? 0 : (audioFrame - base) * FLASHBACK_AUDIO_FRAME_SAMPLES;
        entry[5] = (g_slotFlags[s] & FLASHBACK_FRAME_STORED) | flashbackMissedOf(s, copies) << 16;
    }

    if (g_audio)
    {
        FlashbackClipAudioInfo *a = (FlashbackClipAudioInfo *)flashbackTailRoom(&o, sizeof(*a));
        memset(a, 0, sizeof(*a));
        a->sampleRate = FLASHBACK_AUDIO_RATE_MHZ;
        a->channels = 2;
        a->bitsPerSample = 16;
        a->offset = 0;
        a->capacity = g_audioCapFrames * FLASHBACK_AUDIO_FRAME_SAMPLES;
        a->first = (audioFirst - base) * FLASHBACK_AUDIO_FRAME_SAMPLES;
        a->end = (audioEnd - base) * FLASHBACK_AUDIO_FRAME_SAMPLES;
        a->missed = t->audioMissed;
        a->full = t->audioFull;
    }

    FlashbackClipTrailer *tr = (FlashbackClipTrailer *)flashbackTailRoom(&o, sizeof(*tr));
    memset(tr, 0, sizeof(*tr));
    tr->magic = FLASHBACK_CLIP_MAGIC;
    tr->version = (g_audio ? FLASHBACK_CLIP_VERSION_AUDIO : FLASHBACK_CLIP_VERSION) | FLASHBACK_CLIP_HUFFMAN |
                  FLASHBACK_CLIP_SCREENS;
    tr->width = g_w;
    tr->height = g_h;
    tr->fps = g_fps;
    tr->slotStride = g_slotStride;
    tr->slotBytes = g_slotBytes;
    tr->entryCount = entries;
    tr->frameCount = frames;
    tr->indexOffset = t->dataEnd + inputSize;
    tr->inputOffset = inputs ? t->dataEnd : 0;
    tr->bottomSize = g_botW | g_botH << 16;
    flashbackTailFlush(&o);
    return o.ok ? frames : 0;
}

// Saves the clip by turning the ring file into it, then starts a fresh ring.
// Needs the writer to be idle (flashbackDrainWrites).
static s32 flashbackSaveClipFile(FS_Archive archive, const char *clip, const FlashbackClipPlan *plan)
{
    char path[128];
    u64 total;
    IFile file = {0};
    sprintf(path, "%s.flb", clip);

    // The ring always starts at slot 0, so until it has wrapped once the clip
    // only uses its first g_count slots: the rest can be trimmed off.
    u32 dataEnd = g_videoOffset + (g_count < g_ringSlots ? g_count : g_ringSlots) * g_slotStride;
    u8 *tail = g_mem;                   // staging and the capture buffers: not in use while saving (see flashbackLayout)
    u32 inputSize = flashbackBuildClipInputs(plan, tail);
    u32 tailSize = inputSize + flashbackBuildClipIndex(plan, dataEnd + inputSize, dataEnd, tail + inputSize);
    flashbackForgetFrames();            // (that's over the frame before, which the next frame would be compared with)

    IFile_Close(&g_ring);
    if (R_FAILED(FSUSER_RenameFile(archive, fsMakePath(PATH_ASCII, FLASHBACK_RING_FILE),
                                   archive, fsMakePath(PATH_ASCII, path))))
    {
        // Nothing moved: keep recording into the same ring, buffer intact.
        if (R_FAILED(flashbackOpenRing(archive)))
            g_ringLost = true;
        return -2;
    }

    s32 result = (s32)plan->frames;
    bool ok = R_SUCCEEDED(IFile_OpenFromArchive(&file, archive, fsMakePath(PATH_ASCII, path), FS_OPEN_WRITE));
    if (ok)
        FSFILE_SetPriority(file.handle, FLASHBACK_FS_PRIORITY);     // (behind the game's reads, as the ring)
    ok = ok && R_SUCCEEDED(IFile_SetSize(&file, dataEnd));
    if (ok)
    {
        file.pos = dataEnd;
        ok = R_SUCCEEDED(IFile_Write(&file, &total, tail, tailSize, 0)) && total == tailSize;
    }
    IFile_Close(&file);
    if (!ok)
    {
        // Without its index the clip can't be decoded: don't leave it behind.
        FSUSER_DeleteFile(archive, fsMakePath(PATH_ASCII, path));
        result = -3;
    }

    // The old buffer is now the clip: continue with an empty one.
    flashbackNewRing();
    flashbackAudioReset();
    flashbackInputReset();
    if (R_FAILED(flashbackOpenRing(archive)))
        g_ringLost = true;  // no space for a new ring: the capture thread stops recording
    return result;
}

// Returns the number of frames saved, or a negative value:
//   -1 nothing recorded, -2 couldn't create the clip file, -3 couldn't write the clip's index.
s32 flashbackSave(void)
{
    if (g_active)
        flashbackDrainCaptures();   // every captured frame packed, before the ring's state is used
    if (!g_active || g_count == 0)
        return -1;

    // Frames and audio still waiting to be written belong at the end of the
    // clip, and the writer must be done with the ring file before it becomes
    // the clip. (Audio capture resumes along with recording, once the save is done.)
    flashbackAudioPause();
    flashbackDrainWrites();

    FS_Archive archive;
    if (R_FAILED(FSUSER_OpenArchive(&archive, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""))))
        return -2;
    if (R_FAILED(flashbackCreateDirectory(archive, FLASHBACK_DIR)))
    {
        FSUSER_CloseArchive(archive);
        return -2;
    }

    char dateTimeStr[32];
    char clipName[48];
    char clip[80];
    dateTimeToString(dateTimeStr, osGetTime(), true);
    sprintf(clipName, "clip_%s", dateTimeStr);
    sprintf(clip, FLASHBACK_DIR "/%s", clipName);

    FlashbackClipPlan plan = flashbackPlanClip();
    s32 result = flashbackSaveClipFile(archive, clip, &plan);

    FSUSER_CloseArchive(archive);
    if (result > 0)
        sprintf(g_lastClip, "%s.flb", clip);
    return result;
}
