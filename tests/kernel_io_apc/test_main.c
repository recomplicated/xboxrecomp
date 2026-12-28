/*
 * File I/O APCs: where they run, and what they leave on the guest stack.
 *
 * The console decides by the routine (docs/technical/file-calls.md): the
 * kernel's NtUserIoApcDispatcher, which ReadFileEx passes, waits for the
 * thread's next alertable user-mode wait, which it ends with STATUS_USER_APC;
 * any other routine runs as soon as the read completes and ends no wait.
 *
 * Both paths are driven the way a title drives them: through the thunk
 * table, with a buffer standing in for guest memory, as tests/kernel_bridge
 * does. The APC routine is a C function this test hands back from
 * recomp_lookup for a made-up guest VA.
 *
 * Checked:
 *   - at once: a routine of the title's own runs during NtReadFile, and esp comes back exactly
 *     past NtReadFile's arguments. deliver_one_apc used to add 12 after a
 *     stdcall routine had popped its own 16 bytes.
 *   - dispatcher: nothing has run when NtReadFile returns, nor after a plain
 *     or a kernel-mode wait, nor after a wait on the file, which is signalled;
 *     an alertable user-mode wait runs every one queued, those the routines
 *     queue too, in one order with NtQueueApcThread's; esp is exact.
 *   - NtQueueApcThread, against the console's answers (conformance/
 *     kernel_threads, io.apc_*): a routine runs in the thread's alertable
 *     user-mode wait or sleep, in the order queued, with its three arguments,
 *     and the wait returns STATUS_USER_APC; no other wait runs it; one queued
 *     from another thread ends a wait already begun.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

#define APC_VA       0x00005000u   /* "guest" address of the APC routine */
#define APC_CONTEXT  0x0000C0DEu

static uint8_t *mem;
static int apc_runs;
static uint32_t apc_seen_context;
static uint32_t apc_seen[4][3];         /* the first runs' arguments */
static int apc_chain;
static uint32_t chain_handle;

static void read_dispatched(uint32_t handle);

/* VOID NTAPI ApcRoutine(PVOID ApcContext, PIO_STATUS_BLOCK, ULONG):
 * stdcall, so it pops its return address and three arguments. */
static void test_apc(void)
{
    apc_seen_context = *(uint32_t *)(mem + g_esp + 4);
    if (apc_runs < 4)
        memcpy(apc_seen[apc_runs], mem + g_esp + 4, sizeof apc_seen[0]);
    apc_runs++;
    if (apc_chain > 0) {                /* the routine issues the next read */
        uint32_t esp = g_esp;

        apc_chain--;
        read_dispatched(chain_handle);
        g_esp = esp;
    }
    g_esp += 16;
}

recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va)
{
    return xbox_va == APC_VA ? test_apc : NULL;
}
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int failures;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

/* Guest layout. */
enum {
    THUNK_VA = 0x10000,   /* NtOpenFile, NtReadFile, NtWaitForSingleObjectEx, NtCreateFile,
                           * NtQueueApcThread, KeDelayExecutionThread, NtCreateEvent,
                           * NtDuplicateObject, NtUserIoApcDispatcher */
    STACK_VA = 0x20000,
    NAME_VA  = 0x30000,   /* path characters */
    ANSI_VA  = 0x30100,   /* ANSI_STRING */
    OA_VA    = 0x30200,   /* OBJECT_ATTRIBUTES */
    IOSB_VA  = 0x30300,
    HANDLE_VA = 0x30400,
    BUF_VA   = 0x31000,
    TIMEOUT_VA = 0x32000,
    OFFSET_VA  = 0x32100,
};

static void call(int slot, const uint32_t *args, int n)
{
    uint32_t *sp = (uint32_t *)(mem + STACK_VA);
    int i;

    sp[0] = 0xBEEF0000u | (uint32_t)slot;   /* guest return address */
    for (i = 0; i < n; i++)
        sp[1 + i] = args[i];
    g_esp = STACK_VA;
    g_eax = 0xDEADBEEFu;
    recomp_lookup_kernel(*(uint32_t *)(mem + THUNK_VA + 4 * slot))();
}

static uint32_t open_file(void)
{
    const char *path = "\\Device\\CdRom0\\apc.bin";
    uint32_t args[6] = { HANDLE_VA, 0x80100000u /* GENERIC_READ|SYNCHRONIZE */,
                         OA_VA, IOSB_VA, 1 /* FILE_SHARE_READ */,
                         0x20 /* FILE_SYNCHRONOUS_IO_NONALERT */ };

    strcpy((char *)mem + NAME_VA, path);
    *(uint16_t *)(mem + ANSI_VA)     = (uint16_t)strlen(path);
    *(uint16_t *)(mem + ANSI_VA + 2) = (uint16_t)strlen(path) + 1;
    *(uint32_t *)(mem + ANSI_VA + 4) = NAME_VA;
    *(uint32_t *)(mem + OA_VA)     = 0;         /* RootDirectory */
    *(uint32_t *)(mem + OA_VA + 4) = ANSI_VA;   /* ObjectName */
    *(uint32_t *)(mem + OA_VA + 8) = 0x40;      /* OBJ_CASE_INSENSITIVE */
    call(0, args, 6);
    return g_eax == 0 ? *(uint32_t *)(mem + HANDLE_VA) : 0;
}

static void read_with_apc(uint32_t handle)
{
    /* From offset 0 each time: a read at the end of the file fails at once
     * and queues no APC, as on the console. */
    uint32_t args[8] = { handle, 0, APC_VA, APC_CONTEXT, IOSB_VA,
                         BUF_VA, 4, OFFSET_VA };
    memset(mem + OFFSET_VA, 0, 8);
    call(1, args, 8);
}

/* As ReadFileEx: the dispatcher, with the title's routine as its context. On
 * a stack below call()'s, since a routine may make it. */
static void read_dispatched(uint32_t handle)
{
    uint32_t *sp = (uint32_t *)(mem + STACK_VA - 0x1000);

    memset(mem + OFFSET_VA, 0, 8);
    sp[0] = 0xBEEF0001u;
    sp[1] = handle; sp[2] = 0;
    sp[3] = *(uint32_t *)(mem + THUNK_VA + 4 * 8);
    sp[4] = APC_VA; sp[5] = IOSB_VA; sp[6] = BUF_VA; sp[7] = 4; sp[8] = OFFSET_VA;
    g_esp = STACK_VA - 0x1000;
    g_eax = 0xDEADBEEFu;
    recomp_lookup_kernel(*(uint32_t *)(mem + THUNK_VA + 4))();
}

static void queue_apc(uint32_t thread, uint32_t context)
{
    uint32_t args[5] = { thread, APC_VA, context, context + 1, context + 2 };
    call(4, args, 5);
}

/* An event nobody sets. */
static uint32_t make_event(void)
{
    uint32_t args[4] = { HANDLE_VA, 0, 0 /* notification */, 0 };
    call(6, args, 4);
    return g_eax == 0 ? *(uint32_t *)(mem + HANDLE_VA) : 0;
}

/* 0 without a timeout: one that is alertable ends when an APC comes. */
static void wait_event(uint32_t event, uint32_t mode, uint32_t alertable, int timeout)
{
    uint32_t args[4] = { event, mode, alertable, timeout ? TIMEOUT_VA : 0 };
    memset(mem + TIMEOUT_VA, 0, 8);
    call(2, args, 4);
}

#ifdef _WIN32
static uint32_t s_thread;               /* the main thread's guest handle */

static DWORD WINAPI queue_later(LPVOID arg)
{
    uint32_t args[5] = { s_thread, APC_VA, 0x300, 0, 0 };
    uint32_t *sp = (uint32_t *)(mem + STACK_VA + 0x1000);   /* its own stack */

    (void)arg;
    Sleep(100);
    sp[0] = 0xBEEF0004u;
    memcpy(sp + 1, args, sizeof args);
    g_esp = STACK_VA + 0x1000;
    recomp_lookup_kernel(*(uint32_t *)(mem + THUNK_VA + 4 * 4))();
    return 0;
}
#endif

static void queued_to_a_thread(void)
{
    const uint32_t self = 0xFFFFFFFEu;  /* NtCurrentThread() */
    uint32_t event = make_event(), args[3];
    char detail[160];

    check(event != 0, "queued: NtCreateEvent", NULL);
    apc_runs = 0;
    queue_apc(self, 0x100);
    check(g_eax == 0 && apc_runs == 0, "queued: NtQueueApcThread returns, nothing has run", NULL);
    queue_apc(self, 0x200);
    wait_event(event, 1, 0, 1);
    check(g_eax == 0x102u && apc_runs == 0, "queued: a plain wait does not run it", NULL);
    wait_event(event, 0, 1, 1);
    check(g_eax == 0x102u && apc_runs == 0, "queued: an alertable kernel-mode wait does not", NULL);
    wait_event(event, 1, 1, 1);
    snprintf(detail, sizeof detail, "status 0x%08X, runs %d", g_eax, apc_runs);
    check(g_eax == 0xC0u && apc_runs == 2, "queued: an alertable wait runs both, STATUS_USER_APC", detail);
    check(apc_seen[0][0] == 0x100 && apc_seen[0][1] == 0x101 && apc_seen[0][2] == 0x102
          && apc_seen[1][0] == 0x200, "queued: in order, with their three arguments", NULL);
    check(g_esp == STACK_VA + 4 + 16, "queued: esp is exactly past the wait's arguments", NULL);
    wait_event(event, 1, 1, 1);
    check(g_eax == 0x102u && apc_runs == 2, "queued: the next wait has none left", NULL);

    apc_runs = 0;
    queue_apc(self, 0x100);
    args[0] = 1; args[1] = 1; args[2] = TIMEOUT_VA;         /* SleepEx(0, TRUE) */
    memset(mem + TIMEOUT_VA, 0, 8);
    call(5, args, 3);
    snprintf(detail, sizeof detail, "status 0x%08X, runs %d", g_eax, apc_runs);
    check(g_eax == 0xC0u && apc_runs == 1, "queued: an alertable sleep of zero runs it", detail);

    queue_apc(0x48FFFFFFu, 0x100);
    check(g_eax != 0, "queued: a handle that is no thread's fails", NULL);

#ifdef _WIN32       /* the POSIX shim looks for APCs only before it blocks */
    {
        HANDLE t;

        args[0] = self; args[1] = HANDLE_VA; args[2] = 0;   /* no options */
        call(7, args, 3);
        s_thread = *(uint32_t *)(mem + HANDLE_VA);
        check(g_eax == 0 && s_thread, "queued: NtDuplicateObject of the thread's own handle", NULL);
        apc_runs = 0;
        t = CreateThread(NULL, 0, queue_later, NULL, 0, NULL);
        wait_event(event, 1, 1, 0);
        snprintf(detail, sizeof detail, "status 0x%08X, runs %d", g_eax, apc_runs);
        check(g_eax == 0xC0u && apc_runs == 1 && apc_seen_context == 0x300,
              "queued: another thread's ends a wait without a timeout", detail);
        WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
    }
#endif
}

/* The console's answers: ogxbox-kernel-lab v13, apc.*.disp.* */
static void through_the_dispatcher(uint32_t file)
{
    const uint32_t self = 0xFFFFFFFEu;
    uint32_t event = make_event();
    char detail[160];
    int i;

    apc_runs = 0;
    read_dispatched(file);
    check(g_eax == 0 && apc_runs == 0, "dispatcher: nothing has run when NtReadFile returns", NULL);
    check(g_esp == STACK_VA - 0x1000 + 4 + 32,
          "dispatcher: esp is exactly past NtReadFile's arguments", NULL);
    wait_event(event, 1, 0, 1);
    check(g_eax == 0x102u && apc_runs == 0, "dispatcher: a plain wait does not run it", NULL);
    wait_event(event, 0, 1, 1);
    check(g_eax == 0x102u && apc_runs == 0, "dispatcher: an alertable kernel-mode wait does not", NULL);
    wait_event(file, 1, 1, 1);
    snprintf(detail, sizeof detail, "status 0x%08X, runs %d", g_eax, apc_runs);
    check(g_eax == 0 && apc_runs == 0, "dispatcher: the file is signalled, which wins", detail);
    wait_event(event, 1, 1, 1);
    snprintf(detail, sizeof detail, "status 0x%08X, runs %d", g_eax, apc_runs);
    check(g_eax == 0xC0u && apc_runs == 1, "dispatcher: an alertable wait runs it, STATUS_USER_APC", detail);
    check(apc_seen[0][0] == 0 && apc_seen[0][1] == 4 && apc_seen[0][2] == IOSB_VA,
          "dispatcher: with the status, the bytes and the OVERLAPPED", NULL);
    check(g_esp == STACK_VA + 4 + 16, "dispatcher: esp is exactly past the wait's arguments", NULL);

    apc_runs = 0;
    for (i = 0; i < 24; i++)
        read_dispatched(file);
    check(apc_runs == 0, "dispatcher: 24 reads, nothing has run", NULL);
    wait_event(event, 1, 1, 1);
    snprintf(detail, sizeof detail, "status 0x%08X, runs %d", g_eax, apc_runs);
    check(g_eax == 0xC0u && apc_runs == 24, "dispatcher: one wait runs all 24", detail);

    apc_runs = 0;
    apc_chain = 2;
    chain_handle = file;
    read_dispatched(file);
    wait_event(event, 1, 1, 1);
    snprintf(detail, sizeof detail, "status 0x%08X, runs %d", g_eax, apc_runs);
    check(g_eax == 0xC0u && apc_runs == 3, "dispatcher: and the reads its routines issue", detail);
    wait_event(event, 1, 1, 1);
    check(g_eax == 0x102u && apc_runs == 3, "dispatcher: the next wait has none left", NULL);

    apc_runs = 0;
    queue_apc(self, 0x100);
    read_dispatched(file);
    queue_apc(self, 0x200);
    wait_event(event, 1, 1, 1);
    check(g_eax == 0xC0u && apc_runs == 3 && apc_seen[0][0] == 0x100
          && apc_seen[1][2] == IOSB_VA && apc_seen[2][0] == 0x200,
          "dispatcher: one queue with NtQueueApcThread's, in order", NULL);
}

int main(void)
{
    char dir[MAX_PATH], file[MAX_PATH], detail[160];
    FILE *f;
    uint32_t h;

    setvbuf(stdout, NULL, _IONBF, 0);
    _putenv("RECOMP_ASYNC_IO=1");           /* as the games run; read once */

    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT,
                       PAGE_READWRITE);
    if (!mem) {
        printf("guest memory stand-in not allocated\n");
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;

    /* A host directory standing in for the disc, holding one file. */
    GetTempPathA(sizeof dir, dir);
    strcat(dir, "xr_io_apc");
    CreateDirectoryA(dir, NULL);
    /* A forward slash, which Win32 takes as readily as a backslash. fopen is
     * the C library, not the shim, so nothing normalises a separator for it:
     * with a backslash the file landed beside the directory as
     * "xr_io_apc\\apc.bin" rather than in it, and the open under test then
     * correctly found nothing. One spelling for every caller here. */
    snprintf(file, sizeof file, "%s/apc.bin", dir);
    f = fopen(file, "wb");
    if (!f) {
        printf("cannot create %s\n", file);
        return 1;
    }
    fwrite("APC!", 1, 4, f);
    fclose(f);

    *(uint32_t *)(mem + THUNK_VA)     = 0x80000000u | 202u;  /* NtOpenFile */
    *(uint32_t *)(mem + THUNK_VA + 4) = 0x80000000u | 219u;  /* NtReadFile */
    *(uint32_t *)(mem + THUNK_VA + 8) = 0x80000000u | 234u;  /* NtWaitForSingleObjectEx */
    *(uint32_t *)(mem + THUNK_VA + 12) = 0x80000000u | 190u; /* NtCreateFile */
    *(uint32_t *)(mem + THUNK_VA + 16) = 0x80000000u | 206u; /* NtQueueApcThread */
    *(uint32_t *)(mem + THUNK_VA + 20) = 0x80000000u | 99u;  /* KeDelayExecutionThread */
    *(uint32_t *)(mem + THUNK_VA + 24) = 0x80000000u | 189u; /* NtCreateEvent */
    *(uint32_t *)(mem + THUNK_VA + 28) = 0x80000000u | 197u; /* NtDuplicateObject */
    *(uint32_t *)(mem + THUNK_VA + 32) = 0x80000000u | 232u; /* NtUserIoApcDispatcher */
    xbox_kernel_set_thunk_address(THUNK_VA, 9);
    xbox_kernel_init();
    xbox_path_init(dir, dir);
    xbox_kernel_bridge_init();

    h = open_file();
    snprintf(detail, sizeof detail, "status 0x%08X", g_eax);
    check(h != 0, "NtOpenFile opens the stand-in disc file", detail);
    if (!h)
        goto done;

    /* The title's own routine: at once. */
    read_with_apc(h);
    check(g_eax == 0 && memcmp(mem + BUF_VA, "APC!", 4) == 0,
          "at once: NtReadFile reads the file", NULL);
    check(apc_runs == 1 && apc_seen_context == APC_CONTEXT,
          "at once: the APC runs during NtReadFile, with its context", NULL);
    snprintf(detail, sizeof detail, "esp 0x%08X, expected 0x%08X",
             g_esp, STACK_VA + 4 + 32);
    check(g_esp == STACK_VA + 4 + 32,
          "at once: esp is exactly past NtReadFile's arguments", detail);

    through_the_dispatcher(h);

    /* At the end of the file: fails at once, no APC, status block as it was. */
    apc_runs = 0;
    memset(mem + IOSB_VA, 0xCC, 8);
    {
        uint32_t args[8] = { h, 0, APC_VA, APC_CONTEXT, IOSB_VA, BUF_VA, 4, OFFSET_VA };
        memset(mem + OFFSET_VA, 0, 8);
        *(uint32_t *)(mem + OFFSET_VA) = 4;
        call(1, args, 8);
    }
    snprintf(detail, sizeof detail, "status 0x%08X, runs %d, iosb 0x%08X", g_eax,
             apc_runs, *(uint32_t *)(mem + IOSB_VA));
    check(g_eax == 0xC0000011u && apc_runs == 0 && *(uint32_t *)(mem + IOSB_VA) == 0xCCCCCCCCu,
          "end of file: END_OF_FILE at once, no APC, status block untouched", detail);

    /* An asynchronous handle (NtCreateFile without FILE_SYNCHRONOUS_IO_*). */
    {
        uint32_t cargs[9] = { HANDLE_VA, 0x80100000u, OA_VA, IOSB_VA, 0, 0,
                              1 /* FILE_SHARE_READ */, 1 /* FILE_OPEN */,
                              0x40 /* FILE_NON_DIRECTORY_FILE */ };
        uint32_t rargs[8] = { 0, 0, APC_VA, APC_CONTEXT, IOSB_VA, BUF_VA, 4, 0 };
        call(3, cargs, 9);
        rargs[0] = g_eax == 0 ? *(uint32_t *)(mem + HANDLE_VA) : 0;
        check(rargs[0] != 0, "async: NtCreateFile opens the file", NULL);

        apc_runs = 0;
        memset(mem + IOSB_VA, 0xCC, 8);
        call(1, rargs, 8);
        snprintf(detail, sizeof detail, "status 0x%08X, runs %d, iosb 0x%08X", g_eax,
                 apc_runs, *(uint32_t *)(mem + IOSB_VA));
        check(g_eax == 0xC000000Du && apc_runs == 0
              && *(uint32_t *)(mem + IOSB_VA) == 0xCCCCCCCCu,
              "async: no offset fails at once with INVALID_PARAMETER", detail);

        rargs[7] = OFFSET_VA;
        memset(mem + OFFSET_VA, 0, 8);
        call(1, rargs, 8);
        snprintf(detail, sizeof detail, "status 0x%08X, runs %d", g_eax, apc_runs);
        check(g_eax == 0x103u && apc_runs == 1 && memcmp(mem + BUF_VA, "APC!", 4) == 0,
              "async: a read at an offset pends and completes", detail);
    }

    queued_to_a_thread();

done:
    DeleteFileA(file);
    RemoveDirectoryA(dir);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
