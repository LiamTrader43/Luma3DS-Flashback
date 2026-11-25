/* A fake SD card's files, for a recording's parts (flashback_record.c makes
   them, grows them, finishes them and deletes them): named files in memory,
   which grow when written past their end, as on the 3DS, while the card has
   room (g_fakeFree). A file the test sets up itself, the ring, has handle 0
   and its own memory (IFile.data). Included by the tests' stubs. */
#pragma once

#define FLASHBACK_DIR       "/luma/flashback"
#define FLASHBACK_RING_FILE FLASHBACK_DIR "/ring.bin"

typedef struct { u8 *data; u64 pos; u64 size; u32 handle; } IFile;
typedef u64 FS_Archive;
typedef struct { int type; const char *path; } FS_Path;
enum { ARCHIVE_SDMC = 9, PATH_EMPTY = 1, PATH_ASCII = 3, FS_OPEN_READ = 1, FS_OPEN_WRITE = 2, FS_OPEN_CREATE = 4 };

#define FAKE_FILES 256
typedef struct { char path[128]; u8 *data; u64 size, cap; bool used, open; } FakeFile;
static FakeFile g_fakeFiles[FAKE_FILES];
static u64 g_fakeFree = ~0ull;      /* bytes the card still has room for */
static long g_fakeOpens, g_fakeCloses, g_fakeSetSizes, g_fakeDeletes, g_fakeRefused;
static long g_fakeSetSizeGrows;     /* SetSize calls asking for more than the file has (room for frames) */

static FS_Path fsMakePath(int type, const char *path) { FS_Path p = { type, path }; return p; }
static Result FSUSER_OpenArchive(FS_Archive *a, int id, FS_Path p) { (void)id; (void)p; *a = 1; return 0; }
static Result FSUSER_CloseArchive(FS_Archive a) { (void)a; return 0; }
static void FSFILE_SetPriority(u32 handle, u32 priority) { (void)handle; (void)priority; }

static FakeFile *fakeFind(const char *path)
{
    for (int i = 0; i < FAKE_FILES; i++)
        if (g_fakeFiles[i].used && strcmp(g_fakeFiles[i].path, path) == 0)
            return &g_fakeFiles[i];
    return NULL;
}

/* A file's size changes (by SetSize, or a write past its end): what it grows
   by comes from the card's room. New bytes hold junk, as on a card. */
static Result fakeResize(FakeFile *f, u64 size)
{
    if (size > f->size && size - f->size > g_fakeFree)
    {
        g_fakeRefused++;
        return -1;
    }
    if (size > f->cap)
    {
        u64 cap = f->cap ? f->cap : 65536;
        while (cap < size) cap *= 2;
        f->data = realloc(f->data, cap);
        if (f->data == NULL) { printf("out of memory for a fake file\n"); exit(3); }
        f->cap = cap;
    }
    if (size > f->size)
    {
        memset(f->data + f->size, 0xA5, size - f->size);
        g_fakeFree -= size - f->size;
    }
    else
        g_fakeFree += f->size - size;
    f->size = size;
    return 0;
}

static Result FSUSER_DeleteFile(FS_Archive a, FS_Path p)
{
    (void)a;
    FakeFile *f = fakeFind(p.path);
    if (f == NULL) return -1;
    if (f->open) { printf("DELETING AN OPEN FILE %s\n", p.path); exit(3); }
    g_fakeFree += f->size;
    free(f->data);
    memset(f, 0, sizeof(*f));
    g_fakeDeletes++;
    return 0;
}

static Result IFile_OpenFromArchive(IFile *file, FS_Archive a, FS_Path p, u32 flags)
{
    (void)a;
    FakeFile *f = fakeFind(p.path);
    if (f == NULL && (flags & FS_OPEN_CREATE))
        for (int i = 0; i < FAKE_FILES && f == NULL; i++)
            if (!g_fakeFiles[i].used)
            {
                f = &g_fakeFiles[i];
                memset(f, 0, sizeof(*f));
                snprintf(f->path, sizeof(f->path), "%s", p.path);
                f->used = true;
            }
    if (f == NULL) return -1;
    if (f->open) { printf("OPENING A FILE THAT'S OPEN %s\n", p.path); exit(3); }
    f->open = true;
    memset(file, 0, sizeof(*file));
    file->handle = (u32)(f - g_fakeFiles) + 1;
    g_fakeOpens++;
    return 0;
}

static Result IFile_SetSize(IFile *file, u64 size)
{
    if (file->handle == 0) return -1;
    g_fakeSetSizes++;
    if (size > g_fakeFiles[file->handle - 1].size)
        g_fakeSetSizeGrows++;
    return fakeResize(&g_fakeFiles[file->handle - 1], size);
}

static Result IFile_Close(IFile *file)
{
    if (file->handle != 0)
    {
        if (!g_fakeFiles[file->handle - 1].open) { printf("CLOSING A FILE THAT ISN'T OPEN\n"); exit(3); }
        g_fakeFiles[file->handle - 1].open = false;
        g_fakeCloses++;
    }
    file->handle = 0;
    return 0;
}

/* Where a write of 'len' bytes at the file's position goes, the file grown to
   take it if need be (NULL: the card has no room for that). The ring (handle 0)
   never grows. */
static u8 *fakeWriteTarget(IFile *f, u32 len)
{
    if (f->handle == 0)
    {
        if (f->pos + len > f->size) { printf("WRITE PAST END %llu + %u > %llu\n", (unsigned long long)f->pos, len, (unsigned long long)f->size); exit(3); }
        return f->data;
    }
    FakeFile *ff = &g_fakeFiles[f->handle - 1];
    if (!ff->open) { printf("WRITING A CLOSED FILE\n"); exit(3); }
    if (f->pos + len > ff->size && fakeResize(ff, f->pos + len) != 0)
        return NULL;
    return ff->data;
}

/* The recorder names a recording after the time: a new one each time here. */
static u64 osGetTime(void) { return 0; }
static int dateTimeToString(char *out, u64 ms, bool filenameFormat)
{
    static int n;
    (void)ms; (void)filenameFormat;
    n++;
    return sprintf(out, "2026-11-23_%02d-%02d-%02d.%03d", n / 3600000 % 24, n / 60000 % 60, n / 1000 % 60, n % 1000);
}
