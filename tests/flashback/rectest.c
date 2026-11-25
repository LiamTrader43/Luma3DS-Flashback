/* Deterministic test of Flashback's recordings (FLASHBACK_MODE_RECORDING), with
   the recorder's own code (recorder_extracted.c, made by extract.py): parts
   started one after another with no pause, frames written one after another
   into files that grow as they go, each part finished as a clip while the
   next goes on, the audio around where a part starts written to both, and the
   SD card running full or writes failing (then the recording stops, as the
   recorder's thread stops it). The first part's file is made as big as a
   part can get; the files after it are made ahead and grow a step at a time,
   ahead of their frames while the writer has nothing to write (as its thread
   asks, at random here), or as a frame needs room.

   The screens change, the second screen isn't always captured, captures are
   missed, the writer falls behind and the packer lags, as in the fuzz test
   (fuzz.c, whose fakes of the screens, HID and audio this borrows). Every part
   a recording leaves on the fake SD card (stubs_fs.h) is then read the way a
   reader reads a clip, and must hold, frame by frame, what was captured: the
   first screen's picture at every grid slot, the second screen's pictures in
   the order captured and only from its own part, each frame's missed captures,
   its audio position, its inputs, and its audio ring every audio frame from its
   first frame up to the next part's. One after another, the parts must cover
   the whole recording, with no gap and nothing twice; when it stopped early,
   what's there is still read right. */
#include "stubs_fuzz.h"
#define FLASHBACK_STAGE_ALIGN 512
#define FLASHBACK_PART_SECONDS 2        /* short parts: a run has several */
#define FLASHBACK_REC_STEP 8192         /* files that grow every few frames (and a full card left with less than a part's index) */
static u32 g_recAhead;                  /* room made ahead: a step's, or a few steps' (so that steps are often too late too) */
#define FLASHBACK_REC_AHEAD g_recAhead
#include "recorder_extracted.c"
#include "asm_standin.h"

bool testDecodeFrame(const uint8_t *src, uint32_t len, uint16_t *dst, uint32_t w, uint32_t h, bool delta, bool coded);

#ifndef REC_RUNS
#define REC_RUNS 300
#endif
#define TINY_W 32
#define TINY_H 32
#define TINY_BOT_W 24
#define TINY_BOT_H 32
#define MAX_GRID (1 << 16)          /* grid slots a run can have */
#define MAX_PARTS 512

static long errors, runs, parts, partsLost, partsShort, entriesRead, framesRead, audioFramesChecked, inputsChecked;
static long secLateParts, fullStops, failStops, recordings, grows, overshoot, overshootMax, deltas, coded, raws, unshown;
static long twoOpen, aheadSteps, lateSteps, madeAhead, notMadeAhead, firstWhole, firstNotWhole;
#define FAIL(...) do { errors++; if (errors < 30) printf("  ERROR (run %ld): ", runs), printf(__VA_ARGS__); } while (0)

/* ---- the screens (as in fuzz.c) */

static u64 hashOf(const u16 *px, u32 n)
{
    u64 h = 1469598103934665603ull;
    for (u32 i = 0; i < n; i++)
        h = (h ^ px[i]) * 1099511628211ull;
    return h | 1;
}

static u16 g_scrTop[TINY_W * TINY_H], g_scrBot[TINY_BOT_W * TINY_BOT_H];
static int g_topStillPct, g_botStillPct;

static void changeScreen(u16 *scr, u32 w, u32 h)
{
    u32 n = w * h;
    switch (rand() % 9)
    {
    case 0: case 1: case 2:
        for (int k = 1 + rand() % 6; k > 0; k--)
            scr[rand() % n] = (u16)rand();
        break;
    case 3: case 4:
    {
        u32 bw = 1 + rand() % w, bh = 1 + rand() % h, x0 = rand() % (w - bw + 1), y0 = rand() % (h - bh + 1);
        u16 color = (u16)rand();
        for (u32 y = y0; y < y0 + bh; y++)
            for (u32 x = x0; x < x0 + bw; x++)
                scr[y * w + x] = rand() % 2 ? color : (u16)rand();
        break;
    }
    case 5:
        memmove(scr, scr + w, (n - w) * 2);
        break;
    case 6:
        for (u32 i = 0; i < n; i++) scr[i] = (u16)rand();
        break;
    case 7:
        for (u32 i = 0; i < n; i++) scr[i] = (u16)(i % 2 ? 0x1234 : 0x4321);
        scr[rand() % n] = (u16)rand();
        break;
    default:
    {
        u16 color = (u16)rand();
        for (u32 i = 0; i < n; i++) scr[i] = color;
        break;
    }
    }
}

static void toColumns(const u16 *up, u32 w, u32 h, u16 *cols)
{
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++)
            cols[x * h + (h - 1 - y)] = up[y * w + x];
}

/* What was captured at each grid slot of the recording (by its number since
   it started): the top and bottom screens' pictures (0: not captured), and
   where the audio was. */
static u64 *g_gTop, *g_gBot;
static u32 *g_gAudio;
static void appendAudio(bool silent);
static int g_inWrite;       /* the producers are running in the middle of a write (writeHook) */

static bool flashbackCapture(u16 *first, u16 *second, bool *secondOk)
{
    if (rand() % 100 >= g_topStillPct)
        changeScreen(g_scrTop, TINY_W, TINY_H);
    if (g_botBytes != 0 && rand() % 100 >= g_botStillPct)
        changeScreen(g_scrBot, TINY_BOT_W, TINY_BOT_H);
    const u16 *priScr = g_priBottom ? g_scrBot : g_scrTop, *secScr = g_priBottom ? g_scrTop : g_scrBot;
    toColumns(priScr, g_priW, g_priH, first);
    u32 g = flashbackInputSlots();
    if (g >= MAX_GRID) { printf("too many grid slots\n"); exit(3); }
    g_gAudio[g] = g_audioProduced;
    u64 pri = hashOf(priScr, g_priW * g_priH), sec = 0;
    if (second != NULL)
    {
        /* (often not captured, for a while at times; when it's due, now and
           then still not: torn) */
        static int skipping;
        bool due = g_secKeyDue || g_recSecondDue;
        if (skipping == 0 && rand() % 12 == 0) skipping = rand() % 30 == 0 ? 25 + rand() % 20 : 1 + rand() % 6;
        *secondOk = due ? rand() % 5 != 0 : skipping == 0;
        if (skipping > 0) skipping--;
        if (*secondOk)
        {
            toColumns(secScr, g_secW, g_secH, second);
            sec = hashOf(secScr, g_secW * g_secH);
        }
    }
    g_gTop[g] = g_priBottom ? sec : pri;
    g_gBot[g] = g_priBottom ? pri : sec;
    /* (The audio thread and the writer go on while a frame is captured: a
       chunk can be finished, and written, after where the audio was for this
       frame, before its part is said to start.) */
    if (rand() % 3 == 0)
    {
        for (int n = rand() % 12; n > 0; n--)
            appendAudio(false);
        if (rand() % 2 && !g_inWrite)   /* (unless this capture is itself in the middle of one of the writer's writes) */
            flashbackWritePending();
    }
    return true;
}

/* ---- audio (as in fuzz.c): each frame tagged with its number, or silence */

static u32 g_epoch;
static u32 *g_audioModel;   /* tag of each audio frame appended since g_kBase; 0 = silence */
static u32 g_kBase;
static u32 tagFor(u32 k) { return (g_epoch << 22) | (k & 0x3FFFFF) | 0x80000000u; }

static void appendAudio(bool silent)
{
    if (!g_audio) return;
    u32 k = g_audioProduced, block[160];
    for (int i = 0; i < 160; i++) block[i] = tagFor(k);
    if (flashbackAppendAudio(silent ? NULL : block))
        g_audioModel[k - g_kBase] = silent ? 0 : tagFor(k);
}

/* ---- inputs (as in fuzz.c): a fake of HID's memory, and each grid slot's record */

static u32 g_padTotal, g_padSeen, g_touchTotal, g_touchSeen;
static FlashbackInput g_mInputNow, g_mInputNewest, *g_gInput;
static u32 g_mInputCount;

static u32 heldOf(u32 r)     { u32 h = r * 2654435761u; return r ? (h >> 9 & 0xFFF) | (h & 0xF0000000) : 0; }
static u32 circleOf(u32 r)   { return r ? (r & 0xFFFF) | (r * 3 & 0xFFFF) << 16 : 0; }
static bool touchedOf(u32 t) { return t && t / 4 % 3 == 0; }
static u32 posOf(u32 t)      { return t ? t % 320 | (t * 7 % 240) << 16 : 0; }
static void put64(u32 *w, u64 v) { w[0] = (u32)v; w[1] = (u32)(v >> 32); }
static u64 get64(const u32 *w)   { return w[0] | (u64)w[1] << 32; }

static void sectionTook(u32 *section, u32 index)
{
    if (index == 0)
    {
        put64(section + 2, get64(section));
        put64(section, g_fakeTicks);
    }
    section[4] = index;
}

#define HID_TICKS (SYSCLOCK_ARM11 / 250)
static void hidReading(void)
{
    g_fakeTicks += HID_TICKS;
    u32 r = ++g_padTotal, i = r % 8;
    g_fakeHid[10 + i * 4] = heldOf(r);
    g_fakeHid[10 + i * 4 + 3] = circleOf(r);
    sectionTook(g_fakeHid, i);
    if (rand() % 2)
    {
        u32 t = ++g_touchTotal, j = t % 8;
        g_fakeHid[50 + j * 2] = posOf(t);
        g_fakeHid[51 + j * 2] = touchedOf(t);
        sectionTook(g_fakeHid + 42, j);
    }
}

static void modelLook(bool discard)
{
    u32 held = 0, pos = 0;
    bool touched = false;
    for (u32 r = g_padTotal > g_padSeen + 8 ? g_padTotal - 7 : g_padSeen + 1; r <= g_padTotal; r++)
        held |= heldOf(r);
    for (u32 t = g_touchTotal > g_touchSeen + 8 ? g_touchTotal - 7 : g_touchSeen + 1; t <= g_touchTotal; t++)
        if (touchedOf(t)) { touched = true; pos = posOf(t); }
    g_padSeen = g_padTotal;
    g_touchSeen = g_touchTotal;
    bool on = touchedOf(g_touchTotal);
    FlashbackInput newest = { heldOf(g_padTotal) | (on ? KEY_TOUCH : 0),
                              (s16)circleOf(g_padTotal), (s16)(circleOf(g_padTotal) >> 16),
                              on ? (u16)posOf(g_touchTotal) : 0, on ? (u16)(posOf(g_touchTotal) >> 16) : 0, 0, 0 };
    g_mInputNewest = newest;
    if (discard)
        g_mInputNow = newest;
    else
    {
        g_mInputNow.buttons |= held | (touched ? KEY_TOUCH : 0);
        g_mInputNow.circleX = newest.circleX;
        g_mInputNow.circleY = newest.circleY;
        if (touched) { g_mInputNow.touchX = (u16)pos; g_mInputNow.touchY = (u16)(pos >> 16); }
    }
}

static void modelSample(u32 slots)
{
    if (slots == 0) return;
    modelLook(false);
    for (u32 i = 0; i < slots; i++)
    {
        g_gInput[g_mInputCount++] = g_mInputNow;
        g_mInputNow = g_mInputNewest;
    }
}

/* ---- the recording */

/* Where each part started (from the captures): its grid slot and audio frame. */
static u32 g_mPartGrid[MAX_PARTS], g_mPartAudio[MAX_PARTS], g_mParts;
static bool g_mPartSec[MAX_PARTS];  /* (the second screen was captured with its first frame) */

/* One grid slot, as flashbackThreadMain records it. */
static void recordVideo(void)
{
    for (int n = rand() % 20 == 0 ? 9 + rand() % 12 : rand() % 4; n > 0; n--)
    {
        hidReading();
        if (rand() % 6 == 0) { flashbackInputPoll(); modelLook(false); }
    }
    u32 g = flashbackInputSlots(), parts = g_recParts;
    g_gTop[g] = g_gBot[g] = 0;
    if (!flashbackCaptureFrame())
        g_pendingMissed++;
    if (g_recParts != parts)
    {
        /* a part started with this frame: once the one before had lasted its length, and with two at most not finished */
        u32 p = g_mParts++;
        if (g_recParts != parts + 1 || p != parts || p >= MAX_PARTS) { FAIL("parts started: %u, then %u\n", parts, g_recParts); exit(3); }
        g_mPartGrid[p] = g;
        g_mPartAudio[p] = g_gAudio[g];
        g_mPartSec[p] = g_secBytes == 0 || (g_priBottom ? g_gTop[g] : g_gBot[g]) != 0;
        if (g_gTop[g] == 0 && g_gBot[g] == 0) FAIL("part %u started at grid slot %u, with no capture\n", p, g);
        if (g - g_mPartGrid[p - 1] < g_frames) FAIL("part %u started %u grid slots after the one before\n", p, g - g_mPartGrid[p - 1]);
        if (g_recPartGrid[p % FLASHBACK_REC_PARTS_HELD] != g || g_recPartAudio[p % FLASHBACK_REC_PARTS_HELD] != g_gAudio[g])
            FAIL("part %u's start: grid slot %u, audio %u\n", p, g_recPartGrid[p % FLASHBACK_REC_PARTS_HELD], g_recPartAudio[p % FLASHBACK_REC_PARTS_HELD]);
        if (g_recNextFor == p + 1) madeAhead++;
        else notMadeAhead++;
        if (g - g_mPartGrid[p - 1] > g_frames)
        {
            overshoot++;
            if ((long)(g - g_mPartGrid[p - 1] - g_frames) > overshootMax) overshootMax = g - g_mPartGrid[p - 1] - g_frames;
        }
    }
    flashbackInputSample(1);
    modelSample(1);
    if (rand() % 40 == 0)
    {
        u32 n = 1 + rand() % 3;
        for (u32 i = 0; i < n; i++)
            g_gTop[g + 1 + i] = g_gBot[g + 1 + i] = 0;
        if (rand() % 2) hidReading();
        g_pendingMissed += n;
        flashbackInputSample(n);
        modelSample(n);
    }
    if (g_recOpened - g_recDone >= 2) twoOpen++;
}

static int g_inProducer, g_budget, g_reentrantPct, g_packPct;

static void producerTick(void)
{
    g_inProducer = 1;
    if (g_packRunning && g_capProduced != g_capConsumed && rand() % 100 < g_packPct)
        flashbackPackFrame();
    if (rand() % 10 < 6) appendAudio(rand() % 8 == 0);
    else recordVideo();
    g_inProducer = 0;
}

static void writeHook(IFile *f)
{
    (void)f;
    if (g_inProducer) return;
    g_inWrite = 1;
    for (int n = 0; n < 6 && g_budget > 0 && rand() % 100 < g_reentrantPct; n++, g_budget--)
        producerTick();
    g_inWrite = 0;
}

/* No file of the recording bigger than a part can need. */
static void checkSizes(void)
{
    u64 full = flashbackRecFullSize();
    for (int i = 0; i < FAKE_FILES; i++)
        if (g_fakeFiles[i].used && g_fakeFiles[i].open && g_fakeFiles[i].size > full &&
            strncmp(g_fakeFiles[i].path, g_recName, strlen(g_recName)) == 0)
            FAIL("%s is %llu bytes, more than a part can need (%llu)\n", g_fakeFiles[i].path,
                 (unsigned long long)g_fakeFiles[i].size, (unsigned long long)full);
}

/* Every open part's file has room for its inputs and index after its frames. */
static void checkRoomKept(void)
{
    for (u32 p = g_recDone; p < g_recOpened && !g_writeFailed; p++)
    {
        FlashbackRecPart *q = &g_recPart[p % 2];
        if (q->size < (u64)q->pos + g_recTailMax)
            FAIL("part %u's file is %llu bytes, its frames end at %u: no room for its index (%u)\n", p,
                 (unsigned long long)q->size, q->pos, g_recTailMax);
    }
}

/* As the writer's thread does while it has nothing to write: steps of room
   ahead, the frames that came meanwhile written after each. Only with nothing
   staged. */
static void writerIdle(void)
{
    for (int n = 1 + rand() % 4; n > 0; n--)
    {
        bool empty = g_stageProduced == g_stageConsumed;
        long steps = g_fakeSetSizeGrows;
        FlashbackRecPart *cur = g_recOpened > g_recDone ? &g_recPart[(g_recOpened - 1) % 2] : NULL;
        u64 before = cur != NULL ? cur->size : 0, fullSize = flashbackRecFullSize();
        u64 curWant = cur != NULL ? (u64)cur->pos + g_recTailMax + FLASHBACK_REC_AHEAD : 0;
        bool curDue = cur != NULL && empty && !g_recNoRoom && !g_writeFailed && cur->size < (curWant < fullSize ? curWant : fullSize);
        if (!flashbackRecGrowAhead())
        {
            if (curDue) FAIL("no step ahead, with nothing to write and the part being written short of room\n");
            break;
        }
        if (curDue && cur->size == before && !g_recNoRoom) FAIL("a step ahead for another file, with the part being written short of room\n");
        if (!empty) FAIL("a step of room ahead with frames waiting to be written\n");
        aheadSteps += g_fakeSetSizeGrows - steps;
        checkSizes();
        /* (no more than FLASHBACK_REC_AHEAD past the frames; the next part's
           file, past its audio ring and its index's room) */
        u64 full = flashbackRecFullSize(), want = cur != NULL ? (u64)cur->pos + g_recTailMax + FLASHBACK_REC_AHEAD : 0;
        if (cur != NULL && cur->size > before && cur->size > (want < full ? want : full))
            FAIL("a step ahead made a part's file %llu bytes, %llu past its frames\n", (unsigned long long)cur->size,
                 (unsigned long long)(cur->size - cur->pos));
        want = flashbackRecBase() + FLASHBACK_REC_AHEAD;
        if (g_recNextFor != 0 && g_recNext.size > (want < full ? want : full))
            FAIL("the next part's file made ahead is %llu bytes\n", (unsigned long long)g_recNext.size);
        flashbackWritePending();
    }
}

/* As flashbackStop ends a recording. */
static void stopRecording(void)
{
    g_budget = 0;
    bool w = g_writerRunning, p = g_packRunning;
    g_writerRunning = false;
    g_packRunning = false;
    while (g_stageProduced != g_stageConsumed)
        flashbackWritePending();
    flashbackDrainCaptures();
    g_recAudioSettled = UINT32_MAX;
    flashbackAudioPause();
    flashbackDrainWrites();
    flashbackRecEnd();
    g_writerRunning = w;
    g_packRunning = p;
    g_active = false;
}

/* ---- reading the parts back */

static u32 rd32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }

/* The latest grid slot from 'from' on, up to 'g', where 'screen' was captured
   showing 'hash' (UINT32_MAX: none). */
static u32 capturedAt(const u64 *screen, u32 from, u32 g, u64 hash)
{
    for (u32 k = g + 1; k-- > from; )
        if (screen[k] == hash)
            return k;
    return UINT32_MAX;
}

/* Reads part 'p' as a reader would, and checks it against what was captured.
   'complete': the recording ran to its end. Returns its frames (0: no file). */
static u32 checkPart(u32 p, u32 gridEnd, u32 audioEnd, bool complete)
{
    char path[96];
    flashbackRecPath(path, p);
    FakeFile *f = fakeFind(path);
    if (f == NULL)
    {
        if (complete) FAIL("part %u (%s) is missing\n", p, path);
        partsLost++;
        return 0;
    }
    parts++;
    if (f->open) FAIL("part %u was left open\n", p);
    const u8 *d = f->data;
    u64 size = f->size;
    if (size < 48 + 32) { FAIL("part %u: %llu bytes\n", p, (unsigned long long)size); return 0; }
    const u8 *t = d + size - 48;
    u32 version = rd32(t + 4), entryCount = rd32(t + 28), frameCount = rd32(t + 32), indexOffset = rd32(t + 36);
    u32 inputOffset = rd32(t + 40);
    u32 audioInfo = g_audio ? 32 : 0;
    if (rd32(t) != 0x4B424C46 || version != ((g_audio ? 3u : 1u) | 0x300) || rd32(t + 8) != g_w || rd32(t + 12) != g_h ||
        rd32(t + 16) != g_fps || rd32(t + 20) != g_slotStride || rd32(t + 24) != g_slotBytes || rd32(t + 44) != (g_botW | g_botH << 16))
        FAIL("part %u: trailer\n", p);
    if ((u64)indexOffset + entryCount * 24ull + audioInfo + 48 != size) { FAIL("part %u: index at %u, %u entries, %llu bytes\n", p, indexOffset, entryCount, (unsigned long long)size); return 0; }
    if (inputOffset == 0) FAIL("part %u has no inputs\n", p);
    else if (rd32(d + inputOffset) != 0x49424C46 || rd32(d + inputOffset + 4) != 1 || rd32(d + inputOffset + 8) != frameCount ||
             rd32(d + inputOffset + 12) != 16 || inputOffset + 16 + frameCount * 16 != indexOffset)
        FAIL("part %u: inputs header\n", p);
    u32 dataEnd = inputOffset != 0 ? inputOffset : indexOffset;

    /* audio info */
    u32 cap = 0, first = 0, end = 0;
    if (g_audio)
    {
        const u8 *a = d + indexOffset + entryCount * 24;
        cap = rd32(a + 12);
        first = rd32(a + 16);
        end = rd32(a + 20);
        if (rd32(a) != FLASHBACK_AUDIO_RATE_MHZ || rd32(a + 4) != (2 | 16 << 16) || rd32(a + 8) != 0 || cap != g_audioCapFrames * 160)
            FAIL("part %u: audio info\n", p);
        if (first % 160 || end % 160 || end < first || end - first > cap) FAIL("part %u: audio %u to %u, ring %u\n", p, first, end, cap);
        if ((u64)g_audioCapFrames * FLASHBACK_AUDIO_FRAME_BYTES > g_videoOffset) FAIL("part %u: the audio ring is past the frames' start\n", p);
    }

    /* the entries, read in order: each screen's picture from its first whole frame */
    static u16 top[TINY_W * TINY_H], bot[TINY_BOT_W * TINY_BOT_H];
    bool topKnown = false, botKnown = false, shownYet = false;
    u32 g = g_mPartGrid[p], frames = 0, lastSecAt = g_mPartGrid[p];
    s64 audioBase = 0;
    bool haveBase = false;
    u32 lastOffset = 0, lastEnd = g_videoOffset;
    for (u32 i = 0; i < entryCount; i++)
    {
        const u8 *e = d + indexOffset + i * 24;
        u32 offset = rd32(e), tl = rd32(e + 4), bl = rd32(e + 8), copies = rd32(e + 12), pos = rd32(e + 16), fl = rd32(e + 20);
        u32 missed = fl >> 16;
        fl &= 0xFFFF;
        entriesRead++;
        /* (one after another in the file, from 512-byte boundaries, apart but for the pair whose order is swapped) */
        u32 len = ((tl + 3) & ~3u) + bl;
        if (bl == 0) len = tl;
        if (offset % 512 || offset < g_videoOffset || (u64)offset + len > dataEnd || len == 0 || tl > g_slotBytes || bl > g_botBytes ||
            (fl & ~15u))
            FAIL("part %u entry %u: offset %u, %u + %u bytes, flags %x (frames end at %u)\n", p, i, offset, tl, bl, fl, dataEnd);
        if (offset < lastEnd && offset + ((len + 511) & ~511u) > lastOffset && i != 0 && offset != lastOffset - ((len + 511) & ~511u))
            FAIL("part %u entry %u at %u overlaps the one before (%u to %u)\n", p, i, offset, lastOffset, lastEnd);
        lastOffset = offset;
        lastEnd = offset + ((len + 511) & ~511u);
        for (int s = 0; s < 2; s++)
        {
            u32 n = s ? bl : tl, rawBytes = s ? g_botBytes : g_slotBytes, w = s ? g_botW : g_w, h = s ? g_botH : g_h;
            const u8 *at = d + offset + (s ? (tl + 3) & ~3u : 0);
            bool delta = fl >> (2 * s) & 1, isCoded = fl >> (2 * s) & 2, *known = s ? &botKnown : &topKnown;
            u16 *px = s ? bot : top;
            if (n == 0) continue;
            bool ok = true;
            if (n == rawBytes)
            {
                memcpy(px, at, n);
                *known = true;
                raws++;
            }
            else if (!delta)
            {
                ok = testDecodeFrame(at, n, px, w, h, false, isCoded);
                *known = true;
            }
            else if (*known)
                ok = testDecodeFrame(at, n, px, w, h, true, isCoded);
            else
                FAIL("part %u entry %u: the %s screen's frame is what changed, with none before it in the part\n", p, i, s ? "bottom" : "top");
            if (!ok) FAIL("part %u entry %u: the %s screen's frame doesn't decode\n", p, i, s ? "bottom" : "top");
            deltas += delta;
            coded += isCoded;
        }
        if (copies == 0)
        {
            unshown++;
            if (missed != 0 || pos != 0) FAIL("part %u entry %u: shown for no time, %u missed, audio %u\n", p, i, missed, pos);
            continue;
        }

        /* shown for 'copies' grid slots from g: the frame captured at g, then
           grid slots where nothing had changed on the first screen, or that
           had no capture */
        if (g + copies > gridEnd) { FAIL("part %u entry %u: %u copies from grid slot %u, past %u\n", p, i, copies, g, gridEnd); return 0; }
        const u64 *priAt = g_priBottom ? g_gBot : g_gTop, *secAt = g_priBottom ? g_gTop : g_gBot;
        u64 pri = g_priBottom ? hashOf(bot, g_botW * g_botH) : hashOf(top, g_w * g_h);
        bool priKnown = g_priBottom ? botKnown : topKnown, secKnown = g_priBottom ? topKnown : botKnown;
        if (priAt[g] == 0) FAIL("part %u entry %u: shown from grid slot %u, which had no capture\n", p, i, g);
        if (!priKnown) FAIL("part %u entry %u: shown with no picture of the first screen\n", p, i);
        else if (pri != priAt[g]) FAIL("part %u entry %u: the first screen at grid slot %u is wrong\n", p, i, g);
        u32 wasMissed = 0;
        for (u32 k = g + 1; k < g + copies; k++)
        {
            if (priAt[k] == 0) wasMissed++;
            else if (priAt[k] != pri) FAIL("part %u entry %u: grid slot %u's capture changed the first screen, but it's a copy\n", p, i, k);
        }
        if (missed != wasMissed) FAIL("part %u entry %u: %u missed, want %u\n", p, i, missed, wasMissed);
        if (!shownYet)
        {
            shownYet = true;
            if (g != g_mPartGrid[p]) FAIL("part %u starts at grid slot %u, not %u\n", p, g, g_mPartGrid[p]);
            if (g_secBytes != 0 && !secKnown)
            {
                if (g_mPartSec[p]) FAIL("part %u starts without the second screen, captured with its first frame\n", p);
                secLateParts++;
            }
        }
        if (g_secBytes != 0 && secKnown)
        {
            /* the second screen: a picture captured in this part, no earlier than the one before */
            u64 sec = g_priBottom ? hashOf(top, g_w * g_h) : hashOf(bot, g_botW * g_botH);
            u32 at = capturedAt(secAt, g_mPartGrid[p], g, sec);
            if (at == UINT32_MAX || at < lastSecAt) FAIL("part %u entry %u: the second screen at grid slot %u shows a picture not captured in the part before it\n", p, i, g);
            else lastSecAt = at;
        }
        /* its audio position: where the audio was at its capture, counted from the part's audio ring's base */
        if (g_audio)
        {
            s64 base = (s64)g_gAudio[g] - pos / 160;
            if (!haveBase)
            {
                audioBase = base;
                haveBase = true;
                if (base < 0 || base % g_audioCapFrames != 0) FAIL("part %u: audio counted from %lld\n", p, (long long)base);
            }
            if (pos % 160 || base != audioBase) FAIL("part %u entry %u: audio position %u for audio frame %u\n", p, i, pos, g_gAudio[g]);
            /* (inside its audio, or at its end, where nothing came after it; cut short, past it) */
            if (pos < first || (complete && pos > end))
                FAIL("part %u entry %u: audio position %u outside %u to %u\n", p, i, pos, first, end);
        }
        g += copies;
        frames += copies;
    }
    if (frames != frameCount) FAIL("part %u: %u frames shown, %u in its trailer\n", p, frames, frameCount);
    if (!shownYet) FAIL("part %u shows nothing\n", p);
    framesRead += frames;

    /* its inputs: the records of its grid slots */
    if (inputOffset != 0)
        for (u32 k = 0; k < frameCount; k++)
        {
            if (memcmp(d + inputOffset + 16 + k * 16, &g_gInput[g_mPartGrid[p] + k], 16) != 0)
            {
                FAIL("part %u: the inputs of its frame %u (grid slot %u)\n", p, k, g_mPartGrid[p] + k);
                break;
            }
            inputsChecked++;
        }

    /* its audio: every frame from its first frame's on, up to the next part's
       (or the recording's end), in its ring, as appended */
    if (g_audio && haveBase)
    {
        u32 lo = g_mPartAudio[p], hi = audioEnd;
        if (!complete)
        {
            /* (stopped early: what it has, at least up to its last frame) */
            if (end / 160 + audioBase < hi) hi = (u32)(end / 160 + audioBase);
        }
        if (first / 160 + audioBase > lo) FAIL("part %u: its audio starts at %lld, its first frame's at %u\n", p, (long long)(first / 160 + audioBase), lo);
        if (complete && end / 160 + audioBase < hi) FAIL("part %u: its audio ends at %lld, the next part's starts at %u\n", p, (long long)(end / 160 + audioBase), hi);
        for (u32 k = lo; k < hi; k++)
        {
            const u32 *px = (const u32 *)(d + (u64)(k % g_audioCapFrames) * FLASHBACK_AUDIO_FRAME_BYTES);
            u32 want = g_audioModel[k - g_kBase];
            for (int i = 0; i < 160; i++)
                if (px[i] != want) { FAIL("part %u: audio frame %u: %08x, want %08x\n", p, k, px[i], want); k = hi; break; }
            audioFramesChecked++;
        }
    }
    return frames;
}

/* Near a full card, the room a frame needs comes from the next part's file
   made ahead, which is given up for it: the first part's file made with a
   step's room, both files given their room ahead, then the card full, and a
   frame past the first part's room. */
static void testRoomFromNext(void)
{
    flashbackApplyFormat(FLASHBACK_RES_HALF, FLASHBACK_SCREENS_TOP, FLASHBACK_PRIORITY_TOP, 0, 30, true, FLASHBACK_MODE_RECORDING);
    g_w = TINY_W; g_h = TINY_H; g_slotBytes = TINY_W * TINY_H * 2; g_slotStride = 2048;
    g_botW = g_botH = g_botBytes = 0;
    g_stageSlots = FLASHBACK_STAGE_SLOTS_MIN;
    g_capBufs = 2;
    g_audioStageFrames = FLASHBACK_AUDIO_STAGE_FRAMES_MIN;
    flashbackLayout();
    u8 *mem = calloc(1, g_memSize);
    flashbackUseMem(mem);
    g_recAhead = 3 * 8192;
    u64 base = (u64)g_videoOffset + ((flashbackPartTailMax() + 511) & ~511u);
    g_fakeFree = 2 * (base + FLASHBACK_REC_AHEAD);      /* (less than the first part's file whole) */
    if (flashbackRecStart(1) != 0) { FAIL("room from the next part: the recording didn't start\n"); free(mem); return; }
    g_active = true;
    g_writeFailed = false;
    g_stageProduced = g_stageConsumed = 0;
    for (int n = 0; n < 1000 && flashbackRecGrowAhead(); n++)
        ;
    FlashbackRecPart *p = &g_recPart[0];
    char next[96];
    flashbackRecPath(next, 1);
    if (p->size != base + FLASHBACK_REC_AHEAD || g_recNextFor != 2 || g_recNext.size != base + FLASHBACK_REC_AHEAD || g_fakeFree != 0)
        FAIL("room from the next part: the files are %llu and %llu bytes (made ahead for part %u), %llu bytes left\n",
             (unsigned long long)p->size, (unsigned long long)g_recNext.size, g_recNextFor, (unsigned long long)g_fakeFree);
    else
    {
        p->pos += FLASHBACK_REC_AHEAD;      /* (its frames, up to its index's room) */
        if (!flashbackRecRoom(p, 512)) FAIL("room from the next part: none for a frame\n");
        else if (g_recNextFor != 0 || fakeFind(next) != NULL || p->size < (u64)p->pos + 512 + g_recTailMax)
            FAIL("room from the next part: the file made ahead is still there, or the room isn't\n");
    }
    IFile_Close(&p->file);
    if (g_recNextFor != 0) IFile_Close(&g_recNext.file);
    for (int i = 0; i < FAKE_FILES; i++)
        if (g_fakeFiles[i].used)
            FSUSER_DeleteFile(1, fsMakePath(PATH_ASCII, g_fakeFiles[i].path));
    g_active = false;
    g_fakeFree = ~0ull;
    free(mem);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    srand(777);
    g_audioModel = calloc(4u << 20, 4);
    g_gTop = calloc(MAX_GRID + 8, 8);
    g_gBot = calloc(MAX_GRID + 8, 8);
    g_gAudio = calloc(MAX_GRID + 8, 4);
    g_gInput = calloc(MAX_GRID + 8, sizeof(FlashbackInput));
    g_audioRunning = false;
    testRoomFromNext();

    for (int run = 0; run < REC_RUNS; run++)
    {
        runs++;
        g_epoch++;
        bool both = rand() % 4 != 0;
        isN3DS = rand() % 4 != 0;
        u32 priority = rand() % FLASHBACK_PRIORITY_COUNT, fpsIdx = rand() % 3;
        flashbackApplyFormat(rand() % 2, both ? FLASHBACK_SCREENS_BOTH : FLASHBACK_SCREENS_TOP, priority, fpsIdx, 30, true,
                             FLASHBACK_MODE_RECORDING);
        if (g_frames != FLASHBACK_PART_SECONDS * g_fps) FAIL("a part is %u frames\n", g_frames);
        g_w = TINY_W; g_h = TINY_H;
        g_slotBytes = TINY_W * TINY_H * 2; g_slotStride = rand() % 4 == 0 ? 4096 : 2048;
        g_botW = both ? TINY_BOT_W : 0; g_botH = both ? TINY_BOT_H : 0; g_botBytes = g_botW * g_botH * 2;
        g_stageSlots = FLASHBACK_STAGE_SLOTS_MIN << (rand() % 6);
        g_capBufs = 1u << (rand() % 3);
        g_audioStageFrames = rand() % 2 ? FLASHBACK_AUDIO_STAGE_FRAMES : FLASHBACK_AUDIO_STAGE_FRAMES_MIN;
        flashbackLayout();
        static const int still[] = { 0, 20, 60, 90, 98, 100 };
        g_topStillPct = still[rand() % 5];
        g_botStillPct = still[1 + rand() % 5];
        u8 *mem = calloc(1, g_memSize);
        flashbackUseMem(mem);
        if (g_slotOffset == NULL) FAIL("no room for where the slots are\n");

        /* now and then a card that runs out of room, or writes that fail */
        bool full = run % 6 == 5, failing = run % 11 == 10;
        /* (full: room for a few parts' audio rings, or for the first part's, its index and a few frames: they run out of it) */
        u64 base = (u64)g_videoOffset + ((flashbackPartTailMax() + 511) & ~511u), partRoom = base + FLASHBACK_REC_STEP;
        u64 wholeRoom = base + (u64)(g_ringSlots - 1) * g_slotStride;
        static const u32 aheads[] = { 8192, 3 * 8192, 8 * 8192 };
        g_recAhead = aheads[rand() % 3];
        int fullKind = rand() % 4;
        g_fakeFree = !full ? 1ull << 60 :
                     /* (the room running out as a part's file is made, with the first part's file whole or not) */
                     fullKind < 2 ? (fullKind ? wholeRoom : 0) + (u64)(1 + rand() % 3) * partRoom + (u64)(rand() % 40) * 1024 + (u64)(rand() % 8192) :
                     /* (or part way through the second part, with the third's made ahead taking the rest) */
                     wholeRoom + base + FLASHBACK_REC_AHEAD + (u64)(rand() % (4 * FLASHBACK_REC_AHEAD));
        g_failPct = failing ? 1 : 0;

        /* as flashbackStart: the ring file there from before is deleted, and the first part made */
        IFile ring;
        if (IFile_OpenFromArchive(&ring, 1, fsMakePath(PATH_ASCII, FLASHBACK_RING_FILE), FS_OPEN_CREATE | FS_OPEN_WRITE) == 0)
        {
            IFile_SetSize(&ring, 4096);
            IFile_Close(&ring);
        }
        if (flashbackRecStart(1) != 0)
        {
            FAIL("the recording didn't start\n");
            free(mem);
            continue;
        }
        if (fakeFind(FLASHBACK_RING_FILE) != NULL) FAIL("the ring file is still there\n");
        {
            char path0[96];
            flashbackRecPath(path0, 0);
            FakeFile *f0 = fakeFind(path0);
            if (flashbackRecFullSize() != wholeRoom) FAIL("a part can need %llu bytes, not %llu\n",
                                                          (unsigned long long)flashbackRecFullSize(), (unsigned long long)wholeRoom);
            if (f0 == NULL) FAIL("no first part's file\n");
            else if (f0->size == wholeRoom) firstWhole++;
            else
            {
                firstNotWhole++;
                if (g_fakeFree + f0->size >= wholeRoom) FAIL("the first part's file is %llu bytes, with room for all %llu\n",
                                                             (unsigned long long)f0->size, (unsigned long long)wholeRoom);
            }
        }
        flashbackNewRing();
        flashbackAudioReset();
        /* (half the time, audio frames counted from far along) */
        g_kBase = rand() % 2 ? (u32)(rand() % 100000) * FLASHBACK_AUDIO_CHUNK_FRAMES : 0;
        g_audioProduced = g_audioConsumed = g_audioFlushed = g_kBase;
        flashbackInputReset();
        g_mInputCount = 0;
        modelLook(true);
        g_writeFailed = false;
        g_active = true;
        g_pendingMissed = 0;
        g_mParts = 1;
        g_mPartGrid[0] = 0;         /* (its audio, and whether its first frame had the second screen: once it's recorded) */
        recordings++;
        g_reentrantPct = rand() % 90;
        g_writerRunning = true;
        g_packRunning = rand() % 3 == 0;
        g_packPct = 15 + rand() % 50;
        long setSizes0 = g_fakeSetSizes;
        /* (steps of room a frame waited for: the files grown while recording,
           but for the steps ahead, taken in writerIdle) */
        long grows0 = g_fakeSetSizeGrows, ahead0 = aheadSteps;

        /* a few parts' worth */
        int steps = (int)(g_frames * (2 + rand() % 8)) * 3;
        for (int s = 0; s < steps && !g_writeFailed && flashbackInputSlots() + 50 < MAX_GRID; s++)
        {
            g_budget = 12;
            int r = rand() % 1000;
            if (r < 450) producerTick();
            else if (r < 470) { for (int k = 0; k < 40; k++) producerTick(); }
            else if (r < 820) flashbackWritePending();
            else if (r < 960) { flashbackWritePending(); writerIdle(); }
            else writerIdle();      /* (asked with frames waiting: no step then) */
            checkRoomKept();
        }
        if (g_writeFailed && g_recFull) fullStops++;
        else if (g_writeFailed) failStops++;
        if (g_recFull && g_recNextFor != 0) FAIL("the card ran full while the next part's file made ahead kept its room\n");
        bool complete = !g_writeFailed;
        stopRecording();
        if (complete && g_writeFailed) complete = false;    /* (it failed while it stopped) */
        g_mPartSec[0] = g_secBytes == 0 || (g_priBottom ? g_gTop[0] : g_gBot[0]) != 0;
        g_mPartAudio[0] = g_gAudio[0];     /* (the first part starts with the first frame, captured at grid slot 0) */
        grows += g_fakeSetSizes - setSizes0;
        lateSteps += (g_fakeSetSizeGrows - grows0) - (aheadSteps - ahead0);

        /* read every part back */
        u32 gridEnd = flashbackInputSlots(), total = 0;
        for (u32 p = 0; p < g_mParts; p++)
        {
            u32 next = p + 1 < g_mParts ? g_mPartGrid[p + 1] : gridEnd;
            u32 audioEnd = p + 1 < g_mParts ? g_mPartAudio[p + 1] : g_audioProduced;
            u32 frames = checkPart(p, gridEnd, audioEnd, complete);
            if (frames != 0 && frames != next - g_mPartGrid[p])
            {
                if (complete) FAIL("part %u has %u frames, from grid slot %u to the next part's %u\n", p, frames, g_mPartGrid[p], next);
                else partsShort++;
            }
            total += frames;
        }
        if (complete && total != gridEnd) FAIL("the parts have %u frames, the recording %u grid slots\n", total, gridEnd);
        /* (a full card still leaves every part finished: each keeps room for its inputs and index) */
        if (!failing && g_recLost != 0) FAIL("%u parts couldn't be finished, with no write failing\n", g_recLost);
        if (complete && (g_lastSaveResult != (s32)total || g_lastSaveParts != g_mParts))
            FAIL("the recording's result: %d frames in %u parts\n", (int)g_lastSaveResult, g_lastSaveParts);

        /* nothing left open, and nothing but its parts left */
        for (int i = 0; i < FAKE_FILES; i++)
            if (g_fakeFiles[i].used)
            {
                if (g_fakeFiles[i].open) FAIL("%s was left open\n", g_fakeFiles[i].path);
                if (strncmp(g_fakeFiles[i].path, g_recName, strlen(g_recName)) != 0) FAIL("%s left on the card\n", g_fakeFiles[i].path);
                else
                {
                    unsigned long n = strtoul(g_fakeFiles[i].path + strlen(g_recName) + strlen("_part"), NULL, 10);
                    if (n == 0 || n > g_mParts) FAIL("%s left on the card: a part that never started\n", g_fakeFiles[i].path);
                }
                FSUSER_DeleteFile(1, fsMakePath(PATH_ASCII, g_fakeFiles[i].path));
            }
        free(mem);
    }

    printf("%ld runs, %ld recordings (%ld stopped by a full card, %ld by failed writes)\n", runs, recordings, fullStops, failStops);
    printf("parts read %ld (%ld missing after a stop, %ld cut short), entries %ld (%ld shown for no time), frames %ld\n",
           parts, partsLost, partsShort, entriesRead, unshown, framesRead);
    printf("frames as what changed %ld, packed with codes %ld, as they are %ld; parts starting without the second screen %ld\n",
           deltas, coded, raws, secLateParts);
    printf("parts started late (waiting for a capture) %ld, by %ld grid slots at most; times two parts were open %ld\n",
           overshoot, overshootMax, twoOpen);
    printf("audio frames checked %ld, input records checked %ld, file size changes %ld\n", audioFramesChecked, inputsChecked, grows);
    printf("first parts' files made whole %ld (not: the card nearly full %ld); steps of room ahead %ld, late %ld; "
           "parts whose files were made ahead %ld (not %ld)\n", firstWhole, firstNotWhole, aheadSteps, lateSteps, madeAhead, notMadeAhead);
    printf("SD writes %ld\n", g_writes);
    if (parts == 0 || unshown == 0 || deltas == 0 || coded == 0 || raws == 0 || fullStops == 0 || failStops == 0 || twoOpen == 0 ||
        secLateParts == 0 || overshoot == 0 || parts < 3 * recordings / 2 || firstWhole == 0 || firstNotWhole == 0 ||
        aheadSteps == 0 || lateSteps == 0 || madeAhead == 0 || notMadeAhead == 0)
    {
        printf("  ERROR: not every case came up\n");
        errors++;
    }
    printf("%s (%ld errors)\n", errors ? "FAILED" : "all good", errors);
    return errors != 0;
}
