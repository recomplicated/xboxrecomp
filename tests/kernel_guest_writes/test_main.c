/*
 * A title's file reads into memory whose writes are being noted
 * (guest_writes.h): the pages are made read-only again and again while the
 * system writes to them. Every read has to come back whole.
 */
#include "kernel.h"
#include "guest_writes.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

#define FILE_BYTES (3u * 1024 * 1024 + 123)     /* the last page is a part of one */
#define ROOM       (4u * 1024 * 1024)
#define READS      150

static uint32_t s_va;
static volatile LONG s_stop, s_marks;

static DWORD WINAPI marker(LPVOID arg)
{
    (void)arg;
    while (!s_stop) {
        guest_writes_mark(s_va, ROOM);
        InterlockedIncrement(&s_marks);
    }
    return 0;
}

static uint8_t byte_at(uint32_t i) { return (uint8_t)(i * 2654435761u >> 23); }

/* How many of the reads were not whole. */
static int reads(HANDLE h, uint8_t *to, uint32_t bytes, int with_offset)
{
    int i, bad = 0;

    for (i = 0; i < READS; i++) {
        uint32_t from = with_offset ? (uint32_t)i * 4099 : 0, want, k;
        XBOX_IO_STATUS_BLOCK ios;
        LARGE_INTEGER at;
        NTSTATUS st;

        if (!with_offset) {                     /* one after the other, to the end */
            from = (uint32_t)i % 4 * bytes;
            if (!from) {
                XBOX_FILE_POSITION_INFORMATION pos;
                pos.CurrentByteOffset.QuadPart = 0;
                xbox_NtSetInformationFile(h, &ios, &pos, sizeof pos, XboxFilePositionInformation);
            }
        }
        want = FILE_BYTES - from < bytes ? FILE_BYTES - from : bytes;
        at.QuadPart = from;
        memset(&ios, 0, sizeof ios);
        st = xbox_NtReadFile(h, NULL, NULL, NULL, &ios, to, bytes, with_offset ? &at : NULL);
        for (k = 0; k < want && to[k] == byte_at(from + k); k++)
            ;
        if (st != 0 || ios.Information != want || k != want) {
            if (!bad++)
                printf("  read %d at %u: status 0x%08X, %u of %u bytes, %u right\n", i, from,
                       (unsigned)st, (unsigned)ios.Information, want, k);
        }
    }
    return bad;
}

int main(int argc, char **argv)
{
    static uint8_t xbe[8 * 1024 * 1024];
    char tmp[MAX_PATH - 40], root[MAX_PATH], path[MAX_PATH + 16];
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_IO_STATUS_BLOCK ios;
    HANDLE h = NULL, t;
    uint8_t *to;
    uint32_t i;
    size_t n;
    int a, b, failed;
    FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!f)
        return 2;
    n = fread(xbe, 1, sizeof xbe, f);
    fclose(f);
    if (!xbox_MemoryLayoutInit(xbe, n))
        return 2;
    GetTempPathA(sizeof tmp, tmp);
    i = 0;                      /* Wine reuses process ids */
    do snprintf(root, sizeof root, "%sguestwrites-%lu-%u", tmp,
                (unsigned long)GetCurrentProcessId(), i);
    while (!CreateDirectoryA(root, NULL) && ++i < 1000);
    xbox_path_init(root, root);
    snprintf(path, sizeof path, "%s/data.bin", root);
    if (!(f = fopen(path, "wb")))
        return 2;
    for (i = 0; i < FILE_BYTES; i++)
        putc(byte_at(i), f);
    fclose(f);

    name.Buffer = (PCHAR)"D:\\data.bin";
    name.Length = (USHORT)strlen(name.Buffer);
    name.MaximumLength = (USHORT)(name.Length + 1);
    oa.RootDirectory = NULL;
    oa.ObjectName = &name;
    oa.Attributes = 0x40;
    if (xbox_NtCreateFile(&h, 0x80100000u, &oa, &ios, NULL, 0, 1, XBOX_FILE_OPEN, 0x60) != 0)
        return 2;
    s_va = xbox_ContiguousAlloc(ROOM, 4096);
    if (!s_va || !guest_writes_start())
        return 2;
    to = (uint8_t *)((uintptr_t)s_va + xbox_GetMemoryOffset());
    t = CreateThread(NULL, 0, marker, NULL, 0, NULL);
    while (s_marks < 10)
        Sleep(1);

    a = reads(h, to, ROOM, 1);
    printf("%d of %d reads at an offset were not whole\n", a, READS);
    b = reads(h, to, FILE_BYTES / 4 + 1, 0);
    printf("%d of %d reads one after the other were not whole\n", b, READS);
    failed = a || b;

    s_stop = 1;
    WaitForSingleObject(t, INFINITE);
    guest_writes_stop();
    xbox_NtClose(h);
    remove(path);
    RemoveDirectoryA(root);
    puts(failed ? "FAILED" : "OK");
    return failed;
}
