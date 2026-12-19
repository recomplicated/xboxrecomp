/*
 * Data patches (kernel_file_patch.c): a mod's bytes laid over the title's reads
 * of a game file, the file on disk untouched.
 *
 * One file of 256 bytes, byte i = i, with patches from several mods: two that
 * apply and five that must be refused (wrong original bytes, past the end,
 * overlapping another mod, no such file, not on the disc). Reads at an offset,
 * at the handle's position, across one patch's edge, across two patches and at
 * the end of the file see the patched bytes; another file, a reused handle
 * value and the file on disk do not.
 */
#include "kernel.h"

#include <stdio.h>
#include <string.h>
#include <windows.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

#define SIZE 256

static int failures;
static uint8_t base[SIZE], patched[SIZE];

static void check(int ok, const char *what)
{
    printf("  %-60s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static HANDLE open_file(const char *path)
{
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_IO_STATUS_BLOCK ios;
    HANDLE h = NULL;

    name.Length = (USHORT)strlen(path);
    name.MaximumLength = (USHORT)(name.Length + 1);
    name.Buffer = (PCHAR)path;
    oa.RootDirectory = NULL;
    oa.ObjectName = &name;
    oa.Attributes = 0x40;
    if (xbox_NtCreateFile(&h, 0x80100080u /* GENERIC_READ|SYNC|READ_ATTR */, &oa, &ios,
                          NULL, 0, 1 /* share read */, XBOX_FILE_OPEN,
                          0x60 /* synchronous, not a directory */) != 0)
        return NULL;
    return h;
}

/* Bytes read; at is -1 for the handle's own position. */
static ULONG read_at(HANDLE h, LONGLONG at, void *buf, ULONG n)
{
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER offset;
    memset(&ios, 0, sizeof ios);
    offset.QuadPart = at;
    xbox_NtReadFile(h, NULL, NULL, NULL, &ios, buf, n, at == -1 ? NULL : &offset);
    return (ULONG)ios.Information;
}

static int write_host(const char *path, const void *data, DWORD n)
{
    DWORD wrote = 0;
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    WriteFile(f, data, n, &wrote, NULL);
    CloseHandle(f);
    return wrote == n;
}

static int add(const char *mod, const char *path, uint64_t offset, const char *was, const char *now,
               uint32_t n)
{
    return xbox_file_patch_add(mod, path, offset, was, now, n);
}

int main(void)
{
    char tmp[MAX_PATH], root[MAX_PATH + 64], dir[MAX_PATH + 96], t[MAX_PATH + 128],
         u[MAX_PATH + 128];
    uint8_t buf[SIZE + 16];
    unsigned n = 0;
    HANDLE h, h2, h3, dup;
    ULONG got;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    GetTempPathA(MAX_PATH, tmp);
    do snprintf(root, sizeof root, "%sfilepatch-%lu-%u", tmp,
                (unsigned long)GetCurrentProcessId(), n);
    while (!CreateDirectoryA(root, NULL) && ++n < 1000);
    if (n == 1000) return 2;
    snprintf(dir, sizeof dir, "%s\\Data", root);
    CreateDirectoryA(dir, NULL);
    snprintf(t, sizeof t, "%s\\t.bin", dir);
    snprintf(u, sizeof u, "%s\\u.bin", dir);
    for (i = 0; i < SIZE; i++)
        base[i] = (uint8_t)i;
    if (!write_host(t, base, SIZE) || !write_host(u, base, SIZE)) return 2;
    xbox_path_init(root, root);

    memcpy(patched, base, SIZE);
    memcpy(patched + 16, "\xA0\xA1\xA2\xA3", 4);
    memcpy(patched + 100, "\xB0\xB1", 2);
    memcpy(patched + 252, "\xC0\xC1\xC2\xC3", 4);

    printf("adding patches\n");
    check(add("a", "D:\\Data\\t.bin", 16, "\x10\x11\x12\x13", "\xA0\xA1\xA2\xA3", 4)
          && add("a", "D:\\Data\\t.bin", 100, "\x64\x65", "\xB0\xB1", 2),
          "a: two patches");
    check(add("b", "d:\\data\\T.BIN", 252, "\xFC\xFD\xFE\xFF", "\xC0\xC1\xC2\xC3", 4),
          "b: the same file, spelt another way");
    check(add("bad", "D:\\Data\\t.bin", 40, "\x00\x00", "\xEE\xEE", 2)
          && add("bad", "D:\\Data\\t.bin", 60, "\x3C", "\xEE", 1),
          "bad: one wrong original, one right");
    check(add("past", "D:\\Data\\t.bin", 254, "\xFE\xFF\x00\x00", "\x01\x02\x03\x04", 4),
          "past: reaches past the end");
    check(add("overlap", "D:\\Data\\t.bin", 18, "\x12", "\x99", 1), "overlap: inside a's bytes");
    check(add("missing", "D:\\Data\\none.bin", 0, "\x00", "\x01", 1), "missing: no such file");
    check(!add("hdd", "Z:\\x.bin", 0, "\x00", "\x01", 1), "hdd: cache partition refused at once");
    check(!add("empty", "D:\\Data\\t.bin", 0, "", "", 0), "empty: no bytes refused at once");
    check(xbox_file_patch_state("a") == -1, "a: not checked before the first open");

    printf("the check at the first open\n");
    h = open_file("D:\\Data\\t.bin");
    check(h != NULL, "open t.bin");
    if (!h) return 1;
    check(xbox_file_patch_state("a") == 1 && xbox_file_patch_state("b") == 1, "a and b applied");
    check(xbox_file_patch_state("bad") == 0, "bad refused");
    check(xbox_file_patch_state("past") == 0, "past refused");
    check(xbox_file_patch_state("overlap") == 0, "overlap refused");
    check(xbox_file_patch_state("missing") == 0, "missing refused");
    check(xbox_file_patch_state("hdd") == 0 && xbox_file_patch_state("empty") == 0,
          "hdd and empty refused");
    check(xbox_file_patch_state("nobody") == -1, "an unknown mod");
    check(!add("late", "D:\\Data\\t.bin", 0, "\x00", "\x01", 1)
          && xbox_file_patch_state("late") == 0, "late: added after the check, refused");

    printf("reads\n");
    memset(buf, 0, sizeof buf);
    got = read_at(h, 0, buf, SIZE);
    check(got == SIZE && !memcmp(buf, patched, SIZE), "whole file at offset 0");
    got = read_at(h, 17, buf, 2);
    check(got == 2 && buf[0] == 0xA1 && buf[1] == 0xA2, "inside one patch");
    got = read_at(h, 14, buf, 4);
    check(got == 4 && !memcmp(buf, patched + 14, 4), "across a patch's start");
    got = read_at(h, 10, buf, 100);
    check(got == 100 && !memcmp(buf, patched + 10, 100), "across two patches");
    got = read_at(h, 250, buf, 16);
    check(got == 6 && !memcmp(buf, patched + 250, 6), "at the end of the file");

    h2 = open_file("D:\\DATA\\t.bin");
    check(h2 != NULL, "a second handle, another spelling");
    if (h2) {
        got = read_at(h2, -1, buf, 14);
        check(got == 14 && !memcmp(buf, base, 14), "at the position: before a patch");
        got = read_at(h2, -1, buf, 8);
        check(got == 8 && !memcmp(buf, patched + 14, 8), "at the position: over a's first");
        got = read_at(h2, -2, buf, 4);   /* FILE_USE_FILE_POINTER_POSITION */
        check(got == 4 && !memcmp(buf, patched + 22, 4), "the file pointer position, -2");
        dup = NULL;
        DuplicateHandle(GetCurrentProcess(), h2, GetCurrentProcess(), &dup, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
        xbox_file_patch_duplicated(h2, dup, 0);
        got = dup ? read_at(dup, 16, buf, 4) : 0;
        check(got == 4 && !memcmp(buf, patched + 16, 4), "a duplicated handle");
        if (dup) xbox_NtClose(dup);
        xbox_NtClose(h2);
    }

    h3 = open_file("D:\\Data\\u.bin");
    got = h3 ? read_at(h3, 0, buf, SIZE) : 0;
    check(got == SIZE && !memcmp(buf, base, SIZE), "another file unpatched");
    if (h3) xbox_NtClose(h3);

    /* A marked handle closed behind the file layer's back: its value, given
     * to another file, must not read patched. */
    {
        HANDLE stale = open_file("D:\\Data\\t.bin"), other = NULL;
        HANDLE held[64];
        int k, count = 0;
        if (stale) CloseHandle(stale);
        for (k = 0; k < 64 && stale; k++) {
            other = open_file("D:\\Data\\u.bin");
            if (!other || other == stale) break;
            held[count++] = other;
        }
        if (other && other == stale) {
            got = read_at(other, 0, buf, SIZE);
            check(got == SIZE && !memcmp(buf, base, SIZE), "a reused handle value unpatched");
            xbox_NtClose(other);
        } else {
            printf("  %-60s %s\n", "a reused handle value unpatched", "not reused, skipped");
            if (other && count < 64) xbox_NtClose(other);
        }
        for (k = 0; k < count; k++)
            xbox_NtClose(held[k]);
    }

    xbox_NtClose(h);

    printf("the disk\n");
    {
        HANDLE f = CreateFileA(t, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        DWORD r = 0;
        if (f != INVALID_HANDLE_VALUE) {
            ReadFile(f, buf, SIZE, &r, NULL);
            CloseHandle(f);
        }
        check(r == SIZE && !memcmp(buf, base, SIZE), "t.bin on disk unchanged");
    }

    DeleteFileA(t);
    DeleteFileA(u);
    RemoveDirectoryA(dir);
    RemoveDirectoryA(root);
    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
