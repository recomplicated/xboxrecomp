/*
 * kernel_file_patch.c - data patches: bytes of the game's files changed as the
 * title reads them, for player mods. Nothing on disk changes.
 *
 * A game hands its enabled patches over before the title starts
 * (xbox_file_patch_add). At the first file the title opens, every patch is
 * checked against the file on disk: a mod whose original bytes differ (another
 * disc version, a damaged file), that reaches past the end, or that overlaps
 * another mod's bytes is refused whole and logged, and the game runs without
 * it. From then on an open of a patched file marks its handle, and each read
 * of it has the patched bytes laid over what the host read.
 *
 * Files are matched by identity (volume and file index, or device and inode),
 * so any spelling of the path, or a drive link, finds the same file. Only the
 * game tree (D: and the paths it shares) takes patches: a file a title copies
 * to its cache partition would keep the patched bytes after the mod is off.
 */
#include "kernel.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/stat.h>
#endif

#define PATCH_MAX_BYTES 4096u        /* one patch; a mod is a few values */

typedef struct {
    int mod, file;
    uint64_t offset;
    uint32_t length;
    uint8_t *original, *replacement;
} Patch;

typedef struct {
    char *xbox_path;
    int found;                       /* identity known */
    uint64_t volume, index;
} PatchFile;

typedef struct {
    char *name;
    int state;                       /* -1 not checked, 0 refused, 1 applied */
} Mod;

typedef struct {
    HANDLE h;
    int file;
} Marked;

static Patch *s_patches;
static PatchFile *s_files;
static Mod *s_mods;
static Marked *s_marked;
static int s_patch_count, s_file_count, s_mod_count, s_marked_count, s_marked_cap;
static int s_checked;
static volatile LONG s_active;       /* patches to check or apply */
static volatile LONG s_marked_any;   /* handles marked */

#if defined(_WIN32)
static SRWLOCK s_lock = SRWLOCK_INIT;
#define LOCK_EXCLUSIVE()   AcquireSRWLockExclusive(&s_lock)
#define UNLOCK_EXCLUSIVE() ReleaseSRWLockExclusive(&s_lock)
#define LOCK_SHARED()      AcquireSRWLockShared(&s_lock)
#define UNLOCK_SHARED()    ReleaseSRWLockShared(&s_lock)
#else
static pthread_rwlock_t s_lock = PTHREAD_RWLOCK_INITIALIZER;
#define LOCK_EXCLUSIVE()   pthread_rwlock_wrlock(&s_lock)
#define UNLOCK_EXCLUSIVE() pthread_rwlock_unlock(&s_lock)
#define LOCK_SHARED()      pthread_rwlock_rdlock(&s_lock)
#define UNLOCK_SHARED()    pthread_rwlock_unlock(&s_lock)
#endif

static void *grow(void *array, int count, size_t size)
{
    /* Room for one more; the lists are short. */
    return realloc(array, (size_t)(count + 1) * size);
}

static char *copy_text(const char *s)
{
    size_t n = strlen(s) + 1;
    char *c = (char *)malloc(n);
    if (c)
        memcpy(c, s, n);
    return c;
}

static int mod_index(const char *name, int add)
{
    int i;
    Mod *m;

    for (i = 0; i < s_mod_count; i++)
        if (!strcmp(s_mods[i].name, name))
            return i;
    if (!add || !(m = (Mod *)grow(s_mods, s_mod_count, sizeof *m)))
        return -1;
    s_mods = m;
    if (!(s_mods[s_mod_count].name = copy_text(name)))
        return -1;
    s_mods[s_mod_count].state = -1;
    return s_mod_count++;
}

static int file_index(const char *xbox_path)
{
    int i;
    PatchFile *f;

    for (i = 0; i < s_file_count; i++)
        if (!_stricmp(s_files[i].xbox_path, xbox_path))
            return i;
    if (!(f = (PatchFile *)grow(s_files, s_file_count, sizeof *f)))
        return -1;
    s_files = f;
    memset(&s_files[s_file_count], 0, sizeof *f);
    if (!(s_files[s_file_count].xbox_path = copy_text(xbox_path)))
        return -1;
    return s_file_count++;
}

static void refuse(int mod, const char *xbox_path, uint64_t offset, const char *why)
{
    if (s_mods[mod].state == 0)
        return;                      /* said once per mod */
    s_mods[mod].state = 0;
    fprintf(stderr, "  [MODS] %s refused: %s at 0x%llX: %s\n", s_mods[mod].name,
            xbox_path, (unsigned long long)offset, why);
    fflush(stderr);
}

int xbox_file_patch_add(const char *mod, const char *xbox_path, uint64_t offset,
                        const void *original, const void *replacement, uint32_t length)
{
    Patch *p;
    int m, f, ok = 0;

    if (!mod || !*mod || !xbox_path)
        return 0;
    LOCK_EXCLUSIVE();
    m = mod_index(mod, 1);
    if (m < 0)
        goto out;
    if (s_checked) {
        refuse(m, xbox_path, offset, "added after the title opened its first file");
        goto out;
    }
    if (!original || !replacement || !length || length > PATCH_MAX_BYTES) {
        refuse(m, xbox_path, offset, "no bytes, or more than 4096");
        goto out;
    }
    if (xbox_path_tree(xbox_path) != XBOX_TREE_GAME) {
        refuse(m, xbox_path, offset, "not a file of the game's disc");
        goto out;
    }
    if ((f = file_index(xbox_path)) < 0 || !(p = (Patch *)grow(s_patches, s_patch_count, sizeof *p)))
        goto out;
    s_patches = p;
    p = &s_patches[s_patch_count];
    p->mod = m;
    p->file = f;
    p->offset = offset;
    p->length = length;
    p->original = (uint8_t *)malloc(length);
    p->replacement = (uint8_t *)malloc(length);
    if (!p->original || !p->replacement) {
        free(p->original);
        free(p->replacement);
        goto out;
    }
    memcpy(p->original, original, length);
    memcpy(p->replacement, replacement, length);
    s_patch_count++;
    InterlockedExchange(&s_active, 1);
    ok = 1;
out:
    UNLOCK_EXCLUSIVE();
    return ok;
}

int xbox_file_patch_state(const char *mod)
{
    int m, state = -1;

    if (!mod)
        return -1;
    LOCK_SHARED();
    m = mod_index(mod, 0);
    if (m >= 0)
        state = s_mods[m].state;
    UNLOCK_SHARED();
    return state;
}

/* ---- the host's view of a file ---- */

#if defined(_WIN32)
typedef HANDLE host_file;
#define NO_HOST_FILE INVALID_HANDLE_VALUE

static host_file host_open(const char *xbox_path)
{
    WCHAR path[MAX_PATH];
    if (!xbox_translate_path(xbox_path, path, MAX_PATH))
        return NO_HOST_FILE;
    return CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}

static void host_close(host_file h) { CloseHandle(h); }

static int host_identity(HANDLE h, uint64_t *volume, uint64_t *index)
{
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return 0;
    *volume = info.dwVolumeSerialNumber;
    *index = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
    return 1;
}

/* Bytes read at offset; fewer at the end of the file. */
static uint32_t host_read_at(host_file h, uint64_t offset, void *buf, uint32_t n)
{
    OVERLAPPED ov;
    DWORD got = 0;
    memset(&ov, 0, sizeof ov);
    ov.Offset = (DWORD)offset;
    ov.OffsetHigh = (DWORD)(offset >> 32);
    if (!ReadFile(h, buf, n, &got, &ov))
        return 0;
    return got;
}

static int64_t host_position(HANDLE h)
{
    LARGE_INTEGER zero, at;
    zero.QuadPart = 0;
    return SetFilePointerEx(h, zero, &at, FILE_CURRENT) ? at.QuadPart : -1;
}
#else
typedef int host_file;
#define NO_HOST_FILE (-1)

static host_file host_open(const char *xbox_path)
{
    char path[MAX_PATH];
    if (!xbox_translate_path(xbox_path, path, MAX_PATH))
        return NO_HOST_FILE;
    return open(path, O_RDONLY);
}

static void host_close(host_file fd) { close(fd); }

static int fd_identity(int fd, uint64_t *volume, uint64_t *index)
{
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode))
        return 0;
    *volume = (uint64_t)st.st_dev;
    *index = (uint64_t)st.st_ino;
    return 1;
}

static int host_identity(HANDLE h, uint64_t *volume, uint64_t *index)
{
    return fd_identity(w32_handle_fd(h), volume, index);
}

static uint32_t host_read_at(host_file fd, uint64_t offset, void *buf, uint32_t n)
{
    ssize_t got = pread(fd, buf, n, (off_t)offset);
    return got > 0 ? (uint32_t)got : 0;
}

static int64_t host_position(HANDLE h)
{
    int fd = w32_handle_fd(h);
    return fd < 0 ? -1 : (int64_t)lseek(fd, 0, SEEK_CUR);
}
#endif

/* ---- the check, once, at the title's first open ---- */

static void say_bytes(char *out, size_t n, const uint8_t *b, uint32_t len)
{
    uint32_t i, shown = len < 16 ? len : 16;
    size_t at = 0;
    out[0] = 0;
    for (i = 0; i < shown && at + 4 < n; i++)
        at += (size_t)snprintf(out + at, n - at, "%s%02X", i ? " " : "", b[i]);
    if (shown < len && at + 5 < n)
        snprintf(out + at, n - at, " ...");
}

static void check_file(int f)
{
    host_file h = host_open(s_files[f].xbox_path);
    int i;

#if defined(_WIN32)
    if (h != NO_HOST_FILE)
        s_files[f].found = host_identity(h, &s_files[f].volume, &s_files[f].index);
#else
    if (h != NO_HOST_FILE)
        s_files[f].found = fd_identity(h, &s_files[f].volume, &s_files[f].index);
#endif
    for (i = 0; i < s_patch_count; i++) {
        Patch *p = &s_patches[i];
        uint8_t found[PATCH_MAX_BYTES];
        char was[64], wanted[64], why[160];
        uint32_t got;

        if (p->file != f || s_mods[p->mod].state == 0)
            continue;
        if (!s_files[f].found) {
            refuse(p->mod, s_files[f].xbox_path, p->offset, "no such file");
            continue;
        }
        got = host_read_at(h, p->offset, found, p->length);
        if (got < p->length) {
            refuse(p->mod, s_files[f].xbox_path, p->offset, "past the end of the file");
            continue;
        }
        if (memcmp(found, p->original, p->length)) {
            say_bytes(was, sizeof was, found, p->length);
            say_bytes(wanted, sizeof wanted, p->original, p->length);
            snprintf(why, sizeof why, "found %s, not %s", was, wanted);
            refuse(p->mod, s_files[f].xbox_path, p->offset, why);
        }
    }
    if (h != NO_HOST_FILE)
        host_close(h);
}

static void check_all(void)
{
    int i, j;

    for (i = 0; i < s_file_count; i++)
        check_file(i);
    /* Two patches on the same bytes: the one added later loses its mod. A
     * mod refused already blocks nobody. */
    for (j = 0; j < s_patch_count; j++)
        for (i = 0; i < j; i++) {
            Patch *a = &s_patches[i], *b = &s_patches[j];
            if (a->file != b->file || !s_mods[a->mod].state || !s_mods[b->mod].state)
                continue;
            if (a->offset < b->offset + b->length && b->offset < a->offset + a->length)
                refuse(b->mod, s_files[b->file].xbox_path, b->offset,
                       a->mod == b->mod ? "two of its patches overlap"
                                        : "overlaps another mod's bytes");
        }
    InterlockedExchange(&s_active, 0);      /* until a mod is applied */
    for (i = 0; i < s_mod_count; i++) {
        uint32_t bytes = 0, places = 0;
        if (s_mods[i].state == 0)
            continue;
        s_mods[i].state = 1;
        InterlockedExchange(&s_active, 1);
        for (j = 0; j < s_patch_count; j++)
            if (s_patches[j].mod == i) {
                bytes += s_patches[j].length;
                places++;
            }
        fprintf(stderr, "  [MODS] %s: %u bytes in %u place%s\n", s_mods[i].name, bytes, places,
                places == 1 ? "" : "s");
    }
    fflush(stderr);
    s_checked = 1;
}

/* ---- handles ---- */

static int marked_slot(HANDLE h)
{
    int i;
    for (i = 0; i < s_marked_count; i++)
        if (s_marked[i].h == h)
            return i;
    return -1;
}

static void unmark(HANDLE h)
{
    int i = marked_slot(h);
    if (i < 0)
        return;
    s_marked[i] = s_marked[--s_marked_count];
    InterlockedExchange(&s_marked_any, s_marked_count != 0);
}

static void mark(HANDLE h, int file)
{
    if (s_marked_count == s_marked_cap) {
        int cap = s_marked_cap ? 2 * s_marked_cap : 16;
        Marked *m = (Marked *)realloc(s_marked, (size_t)cap * sizeof *m);
        if (!m) {
            fprintf(stderr, "  [MODS] out of memory: %s read unpatched\n",
                    s_files[file].xbox_path);
            return;
        }
        s_marked = m;
        s_marked_cap = cap;
    }
    s_marked[s_marked_count].h = h;
    s_marked[s_marked_count].file = file;
    s_marked_count++;
    InterlockedExchange(&s_marked_any, 1);
}

/* A file with a patch of a mod that was not refused. */
static int file_in_use(int f)
{
    int i;
    for (i = 0; i < s_patch_count; i++)
        if (s_patches[i].file == f && s_mods[s_patches[i].mod].state == 1)
            return 1;
    return 0;
}

void xbox_file_patch_opened(HANDLE h)
{
    uint64_t volume, index;
    int f;

    if (!s_active && !s_marked_any)
        return;
    LOCK_EXCLUSIVE();
    /* A handle value comes back once closed; one closed without NtClose
     * (DuplicateHandle's close-source) may still be marked. */
    unmark(h);
    if (!s_checked)
        check_all();
    if (s_active && host_identity(h, &volume, &index))
        for (f = 0; f < s_file_count; f++)
            if (s_files[f].found && s_files[f].volume == volume && s_files[f].index == index) {
                if (file_in_use(f))
                    mark(h, f);
                break;
            }
    UNLOCK_EXCLUSIVE();
}

void xbox_file_patch_closed(HANDLE h)
{
    if (!s_marked_any)
        return;
    LOCK_EXCLUSIVE();
    unmark(h);
    UNLOCK_EXCLUSIVE();
}

void xbox_file_patch_duplicated(HANDLE from, HANDLE to, int from_closed)
{
    int i;

    if (!s_marked_any)
        return;
    LOCK_EXCLUSIVE();
    unmark(to);
    i = marked_slot(from);
    if (i >= 0) {
        int file = s_marked[i].file;
        if (from_closed)
            unmark(from);
        mark(to, file);
    }
    UNLOCK_EXCLUSIVE();
}

int xbox_file_patch_find(HANDLE h, const LARGE_INTEGER *offset, int64_t *position)
{
    int i, file = -1;

    if (!s_marked_any)
        return -1;
    LOCK_SHARED();
    i = marked_slot(h);
    if (i >= 0)
        file = s_marked[i].file;
    UNLOCK_SHARED();
    if (file < 0)
        return -1;
    /* Negative: FILE_USE_FILE_POINTER_POSITION, the handle's own position. */
    *position = offset && offset->QuadPart >= 0 ? offset->QuadPart : host_position(h);
    return *position < 0 ? -1 : file;
}

void xbox_file_patch_apply(int file, int64_t position, void *buffer, size_t n)
{
    uint64_t start = (uint64_t)position, end = start + n;
    int i;

    LOCK_SHARED();
    for (i = 0; i < s_patch_count; i++) {
        const Patch *p = &s_patches[i];
        uint64_t from, to;

        if (p->file != file || s_mods[p->mod].state != 1)
            continue;
        from = p->offset > start ? p->offset : start;
        to = p->offset + p->length < end ? p->offset + p->length : end;
        if (from < to)
            memcpy((uint8_t *)buffer + (from - start), p->replacement + (from - p->offset),
                   (size_t)(to - from));
    }
    UNLOCK_SHARED();
}
