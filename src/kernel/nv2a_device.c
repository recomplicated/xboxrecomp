/*
 * The NV2A's registers as the title sees them, and the GPU thread that
 * answers them: busy bits, vblank and PGRAPH interrupts, software-method
 * traps, flips. The thread also runs two bring-up probes (RECOMP_DSP_ACK,
 * RECOMP_POKE).
 */
#include "xbox_memory_layout.h"
#include "memory_layout_private.h"
#include "kernel.h"
#include "guest_guard.h"
#include "nv2a_perf.h"
#include "nv2a_late.h"
#include "nv2a_wait_stats.h"    /* RECOMP_GPU_WAIT_LOG */
#include "platform/host_log.h"
#include "platform/recomp_exit_hook.h"
#include "platform/host_time.h"   /* xbox_HostNowNs */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *g_nv2a_memory = NULL;
HANDLE g_nv2a_section;   /* set when the aperture is a section view */

/* Software-method traps have their page writes decoded (pgraph_write_veh),
 * unless RECOMP_PGRAPH_DECODE=0 asks for the single-step path. */
int pgraph_decode_wanted(void)
{
    const char *d = getenv("RECOMP_PGRAPH_DECODE");

    return !(d && *d == '0');
}

HANDLE g_nv2a_ack_thread = NULL;
volatile LONG g_nv2a_ack_stop = 0;

/*
 * NV2A busy-bit acknowledgement.
 *
 * D3D8 talks to the GPU through set-a-bit / wait-for-hardware-to-clear-it
 * handshakes. Against plain RAM the bit is set and nothing ever clears it, so
 * the title spins forever. Halo hangs in the push-buffer kick at 0x001EF930:
 *
 *     mov  [eax+0x100410], edx     ; set 0x10000
 *   L: test [eax+0x100410], 0x10000
 *     jne  L                       ; wait for the GPU
 *
 * Clearing those bits from a thread is not a hack around the handshake, it is
 * the handshake: on hardware the GPU clears them asynchronously, which is
 * exactly what this does. Work that would have been submitted is being done by
 * the D3D11 layer instead, so acknowledging immediately is honest.
 *
 * Only registers listed here are touched. Blanket-zeroing the aperture would
 * also wipe registers holding real state.
 *
 * ponytail: table-driven, extend as more handshakes turn up. A spin on a bit
 * that is not listed still hangs -- run the title and the watchdog sample will
 * name the register.
 */
static const struct { uint32_t offset; uint32_t busy_mask; } NV2A_ACK[] = {
    { 0x100410, 0x00010000u },  /* PFB flush kick, Halo 0x001EF930 */

    /* Interrupt status registers. These are write-1-to-clear on hardware, so
     * an ISR "clearing" one writes the pending bit back -- against plain RAM
     * that sets it instead, the interrupt stays pending forever, and the
     * service routine re-enters until the stack is gone. Halo dies exactly
     * that way: CMiniport::ServiceGrInterrupt writes 0x1000 to PGRAPH_INTR to
     * acknowledge, reads it back still pending, and recurses into a native
     * stack overflow.
     *
     * PGRAPH_INTR and PCRTC_INTR, and their lines in PMC_INTR_0, are kept
     * as the hardware keeps them where software-method traps are armed
     * (below), and are skipped here then. The rest are held at zero:
     * nothing raises them. */
    { 0x000100, 0xFFFFFFFFu },  /* PMC_INTR_0    */
    { 0x001100, 0xFFFFFFFFu },  /* PBUS_INTR_0   */
    { 0x002100, 0xFFFFFFFFu },  /* PFIFO_INTR_0  */
    { 0x400100, 0xFFFFFFFFu },  /* PGRAPH_INTR   */
    { 0x600100, 0xFFFFFFFFu },  /* PCRTC_INTR_0  */
};

/*
 * Bits that must always read as SET. The mirror image of the table above:
 * where an interrupt-pending bit is false because nothing raises interrupts,
 * a queue-empty bit is true because nothing is queued.
 *
 * Halo's CMiniport::TilingUpdateIdle spins until the PFIFO caches report
 * empty (0x001F5CD1). Zeroed RAM says "not empty" forever, so tile setup
 * during CDevice::InitializeFrameBuffers never completes.
 *
 * Note 0x003220 is deliberately absent -- that one exits on the bit being
 * CLEAR, which zeroed memory already gives.
 */
static const struct { uint32_t offset; uint32_t idle_mask; } NV2A_IDLE[] = {
    { 0x002400, 0x00000010u },  /* PFIFO_RUNOUT_STATUS  LOW_MARK (empty) */
    { 0x003214, 0x00000010u },  /* PFIFO_CACHE1_STATUS  LOW_MARK (empty) */
};

/*
 * Command words the DSP stub completes instantly. A bring-up probe, not a
 * model.
 *
 * The GP and EP DSPs in src/apu are stubs -- effects bypass, encode
 * passthrough -- and a stub that never completes is worse for a title than
 * one that completes at once, because the title cannot get past it at all.
 * DDS9 posts a command and waits for the DSP to clear it:
 *
 *     mov  [ebx], 3            ; ebx = scratch + 0x810
 *   L: cmp  dword [ebx], 0
 *     jne  L
 *
 * Unlike the AC'97 reset bit, this one re-reads every iteration, so clearing
 * it from here is a race this side wins rather than loses.
 *
 * Why an environment variable rather than a registration API: the word's
 * address is reached as *(*(*(this+8)+0x10)) + 0x810 from an object with no
 * global anchor, and the APU never sees that address directly -- it reaches
 * the block through the scatter-gather descriptors the title programmed. So
 * the honest fix is for the GP stub to follow those descriptors, which is DSP
 * work. This exists to answer, in one run and without that work, whether
 * completing the command is in fact all the title is waiting for.
 *
 * RECOMP_DSP_ACK=0x804A8810[,...] -- up to 8 words, zeroed whenever non-zero.
 */
#define XBOX_MAX_DSP_ACK 8
static uint32_t g_dsp_ack[XBOX_MAX_DSP_ACK];
static int g_dsp_ack_count = 0;

static void dsp_ack_init(void)
{
    const char *spec = getenv("RECOMP_DSP_ACK");
    char buf[128], *q, *end;

    if (!spec || !*spec)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (q = buf; *q && g_dsp_ack_count < XBOX_MAX_DSP_ACK; ) {
        unsigned long va = strtoul(q, &end, 0);
        if (end == q)
            break;
        g_dsp_ack[g_dsp_ack_count++] = (uint32_t)va;
        q = (*end == ',') ? end + 1 : end;
    }
    if (g_dsp_ack_count)
        fprintf(stderr, "  DSP ack: %d command word(s) will be completed"
                        " immediately\n", g_dsp_ack_count);
}

static int fence_readable(uint32_t va, uint32_t bytes);  /* defined below */

/* Hold a guest global at a value. A bring-up probe, like the DSP ack.
 *
 * There is exactly one reason this exists: to answer "is the title waiting on
 * this?" in one run, before spending a day making the thing that would set it
 * honestly. It is not a fix and must not be mistaken for one -- whatever it
 * holds, nothing in the guest is producing, so the state it fakes is
 * inconsistent with everything downstream of it by construction.
 *
 * RECOMP_POKE=0x30F234:1,0x30F238:1
 */
#define XBOX_MAX_POKE 8
static struct { uint32_t va, value; } g_poke[XBOX_MAX_POKE];
static int g_poke_count;

static void poke_init(void)
{
    const char *spec = getenv("RECOMP_POKE");
    char buf[192], *q, *end;

    if (!spec || !*spec)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (q = buf; *q && g_poke_count < XBOX_MAX_POKE; ) {
        unsigned long va = strtoul(q, &end, 0);
        unsigned long val = 0;
        if (end == q)
            break;
        if (*end == ':')
            val = strtoul(end + 1, &end, 0);
        g_poke[g_poke_count].va    = (uint32_t)va;
        g_poke[g_poke_count].value = (uint32_t)val;
        g_poke_count++;
        q = (*end == ',') ? end + 1 : end;
    }
    if (g_poke_count)
        fprintf(stderr, "  POKE: holding %d guest global(s) -- bring-up probe,"
                        " not a fix\n", g_poke_count);
}

static void poke_tick(void)
{
    int i;

    for (i = 0; i < g_poke_count; i++) {
        if (!fence_readable(g_poke[i].va, 4))
            continue;
        {
            volatile uint32_t *w = (volatile uint32_t *)
                ((uintptr_t)g_poke[i].va + g_memory_offset);
            if (*w != g_poke[i].value)
                *w = g_poke[i].value;
        }
    }
}

static void dsp_ack_tick(void)
{
    int i;

    for (i = 0; i < g_dsp_ack_count; i++) {
        /* fence_readable rather than a bare bounds test: these land in the
         * contiguous window, which a plain size check against the main map
         * rejects. */
        if (!fence_readable(g_dsp_ack[i], 4))
            continue;
        {
            volatile uint32_t *w = (volatile uint32_t *)
                ((uintptr_t)g_dsp_ack[i] + g_memory_offset);
            if (*w)
                *w = 0;
        }
    }
}

/*
 * Free-running counters in the MCPX aperture.
 *
 * Some hardware registers are clocks, not flags: software reads them and waits
 * until the value passes a target. Against zeroed RAM the value never moves and
 * the wait is forever. DirectSound's CMcpxCore::SetupVoiceProcessor spins on
 * the APU sample counter at 0xFE820010 exactly this way, which is where Halo
 * stopped once input initialisation started working.
 *
 * Ticking it is the honest model: on hardware this counter advances on its own
 * whether or not anything is listening.
 *
 * ponytail: the rate is "as fast as this thread loops", not 48 kHz. Nothing
 * paces audio off it yet. Derive it from a real clock if timing starts to
 * matter.
 */
static const uint32_t MCPX_COUNTERS[] = {
    0x020010,   /* APU GP sample counter, DirectSound SetupVoiceProcessor */
};

void *g_mcpx_regs = NULL;

/* A guest address is usable only once the window is mapped and it lands
 * inside it; the chain is followed fresh every poll because the title may not
 * have built it yet. */
static int fence_readable(uint32_t va, uint32_t bytes)
{
    /* Page zero is unmapped, so the bound is the first mapped page rather than
     * just "not null": the device pointer is zero until the title creates the
     * device, and this thread polls from before that. Rejecting only 0 let
     * dev + get_ptr_off through as 0x34 and faulted on the very first tick. */
    if (g_memory_base == NULL || va < XBOX_FS_BASE)
        return 0;
    /* The window counts: a GPU-written semaphore comes from
     * MmAllocateContiguousMemory, so a chain ending there is followed. */
    return xbox_GuestMapped(va, bytes);
}

/* RECOMP_NV2A_TRACE: DMA_PUT at each kick, PCRTC_START at each flip and the
 * displayed framebuffer's checksum. */
int g_nv2a_trace = 0;

/* The display framebuffer, as reported by AvSetDisplayMode. Checksummed once a
 * second so a run can answer the only question that matters before building a
 * presenter: is the guest putting pixels anywhere at all, and do they change
 * from frame to frame. */
static uint32_t s_fb_va, s_fb_pitch, s_fb_height = 480;

void xbox_SetDisplayFramebuffer(uint32_t fb_va, uint32_t pitch)
{
    s_fb_va = fb_va;
    s_fb_pitch = pitch;
}

/* Where the title last said its framebuffer is, for anything that wants to read
 * guest pixels directly. There was only a setter, so every such reader carried
 * its own hardcoded address instead -- and a title that moves its framebuffer
 * (which is most of them, once it owns one) left that constant pointing at
 * uninitialised memory. A dump taken there is not empty, it is noise, which
 * reads as "the title drew garbage" rather than "you read the wrong page".
 *
 * This is the resolved address, not the physical one AvSetDisplayMode states:
 * the caller resolves before storing, because a physical framebuffer address
 * read directly lands in the loaded image. Getting that wrong is the same bug
 * twice over -- once in the probe below, once in a caller of this. */
uint32_t xbox_GetDisplayFramebuffer(uint32_t *pitch)
{
    if (pitch)
        *pitch = s_fb_pitch;
    return s_fb_va;
}

static void framebuffer_probe_tick(void)
{
    static DWORD last_ms;
    static uint32_t last_sum;
    DWORD now = GetTickCount();
    uint32_t sum = 0, nonzero = 0, i, n;
    const uint32_t *p;

    if (!g_nv2a_trace || !s_fb_va || !s_fb_pitch)
        return;
    if (last_ms && (now - last_ms) < 1000)
        return;
    last_ms = now;
    /* RAM only: a framebuffer in the window would be hashed every second on
     * this thread, and the GPU renderer never writes it there anyway. */
    if ((size_t)s_fb_va + s_fb_pitch * s_fb_height > g_xbox_total_ram)
        return;
    p = (const uint32_t *)((uintptr_t)s_fb_va + g_memory_offset);
    n = (s_fb_pitch * s_fb_height) / 4;
    for (i = 0; i < n; i++) {
        sum = sum * 33u + p[i];
        if (p[i]) nonzero++;
    }
    xbox_HostLog("  [FB] 0x%08X sum=%08X nonzero=%u/%u %s\n",
                 s_fb_va, sum, nonzero, n,
                 sum != last_sum ? "CHANGED" : "same");
    last_sum = sum;
}

/* The PFB flush kick (NV2A_ACK above), which D3D's KickOff waits on. */
#define NV2A_ACK_PFB_FLUSH          0x100410u
/* The vblank's status bits, which the title's acknowledgement clears. */
#define NV2A_ACK_PMC_INTR_0         0x000100u
#define NV2A_ACK_PMC_INTR_PCRTC     (1u << 24)
#define NV2A_ACK_PCRTC_INTR_0       0x600100u
#define NV2A_ACK_PCRTC_INTR_VBLANK  (1u << 0)
/* The software-method trap's bits (below), which its acknowledgement owns. */
#define NV2A_ACK_PGRAPH_INTR        0x400100u
#define NV2A_ACK_PMC_INTR_PGRAPH    (1u << 12)
static volatile LONG g_pgraph_trap_on = -1;   /* -1 until the first raise */

/* Clear the request bits "hardware" would clear on its own.
 *
 * Also called by the pushbuffer walker between commands. This thread executes
 * the pushbuffer below, and under RECOMP_PB_EXEC one pass can take a whole
 * rendered frame; with the bits cleared only here, every XDK D3D kickoff --
 * which sets 0x100410 bit 16 and spins until it clears -- waited that long,
 * and a level load, thousands of kickoffs long, looked frozen. Clearing them
 * from inside the walk answers the kickoff within a few hundred commands,
 * without a thread of its own spinning on a host core. */
void xbox_Nv2aAckBusyBits(void)
{
    volatile uint32_t *regs = (volatile uint32_t *)g_nv2a_memory;

    if (!regs)
        return;
    for (size_t i = 0; i < sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]); i++) {
        volatile uint32_t *r =
            (volatile uint32_t *)((char *)regs + NV2A_ACK[i].offset);
        uint32_t mask = NV2A_ACK[i].busy_mask;
        /* Where software-method traps are armed, PGRAPH_INTR and PCRTC_INTR
         * are write-1-to-clear and only a trap or a vblank sets them: their
         * bits, and their lines in PMC_INTR_0, are the title's to
         * acknowledge. (A write here would fault on their read-only pages,
         * too.) */
        if (g_pgraph_trap_on > 0) {
            if (NV2A_ACK[i].offset == NV2A_ACK_PGRAPH_INTR
                    || NV2A_ACK[i].offset == NV2A_ACK_PCRTC_INTR_0)
                continue;
            if (NV2A_ACK[i].offset == NV2A_ACK_PMC_INTR_0)
                mask &= ~(NV2A_ACK_PMC_INTR_PGRAPH | NV2A_ACK_PMC_INTR_PCRTC);
        }
        /* Interlocked: the vblank and the guest change other
         * bits of the same word meanwhile. */
        if (*r & mask) {
            InterlockedAnd((volatile LONG *)r, (LONG)~mask);
            if (NV2A_ACK[i].offset == NV2A_ACK_PFB_FLUSH) {
                xbox_CpuDeviceEvent();
                ws_flush();
            } else if (ws_on()) {
                ws.ack[i]++;
            }
        }
    }
}

/* The PFB flush kick alone, one load when nothing is pending: the walker
 * answers it at every command, since D3D's KickOff spins on it and the whole
 * table every 256 commands left the title spinning for much of its frame. */
void xbox_Nv2aAckKickoff(void)
{
    volatile LONG *r;

    if (!g_nv2a_memory)
        return;
    r = (volatile LONG *)((char *)g_nv2a_memory + NV2A_ACK_PFB_FLUSH);
    if (*r & 0x00010000) {
        InterlockedAnd(r, ~(LONG)0x00010000);
        xbox_CpuDeviceEvent();
        ws_flush();
    }
}

/* The GPU thread asleep in a wait.
 *
 * Its waits look again without a pause, a host core for as long as the title
 * runs. In FLIP_STALL, where it waits whole milliseconds for the title's
 * vblank interrupt, it sleeps instead: the write that ends the wait is
 * decoded here and wakes it. D3D's KickOff still spins on the PFB flush
 * meanwhile, as often as thousands of times a second, so the spin's own
 * back edge (RECOMP_POLL_EDGE, which sees bit 1 of g_xbox_guest_cpu_ready)
 * clears the bit on the title's thread: on the console it clears within
 * microseconds at a stall too, and nothing is carried out for it. The
 * thread still looks every millisecond, for the guest's clocks and for a
 * spin no back edge answers. RECOMP_GPU_SLEEP=0: it looks without a pause,
 * as before. */
#define GPU_NAP_NS 1000000u
static volatile LONG s_gpu_asleep;
static XboxHostWaker *s_gpu_waker;
static volatile uint64_t s_gpu_woken_ns;        /* when it was last woken, for the log */

static int gpu_sleep_on(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_SLEEP");

        s_gpu_waker = xbox_HostWakerNew();
        on = s_gpu_waker && !(e && *e == '0');
        guest_guard_wake = xbox_Nv2aGpuWake;
    }
    return on;
}

/* Any thread, after it changed what the GPU thread waits for. */
void xbox_Nv2aGpuWake(void)
{
    /* The caller's write, then the look at the flag; gpu_nap() has the two
     * the other way round. Arm may reorder a store and a load after it. */
    MemoryBarrier();
    if (!InterlockedCompareExchange(&s_gpu_asleep, 0, 0))
        return;
    if (ws.on > 0)
        s_gpu_woken_ns = xbox_HostNowNs();
    xbox_HostWakerWake(s_gpu_waker);
}

/* The title's thread, at the back edge of a loop that polls `addr`: 1 when
 * that was the PFB flush and the GPU thread sleeps, the bit now clear. */
int xbox_Nv2aKickoffAsleep(uint32_t addr)
{
    volatile LONG *r;

    if (!s_gpu_asleep || addr != XBOX_NV2A_BASE + NV2A_ACK_PFB_FLUSH || !g_nv2a_memory)
        return 0;
    r = (volatile LONG *)((char *)g_nv2a_memory + NV2A_ACK_PFB_FLUSH);
    if (*r & 0x00010000)
        InterlockedAnd(r, ~(LONG)0x00010000);
    if (ws.on > 0)
        InterlockedIncrement(&ws_hook_flushes);
    return 1;
}

/* One sleep of the GPU thread, a millisecond at most, unless `still`
 * (asked once it is known to sleep) says its wait is over. */
static void gpu_nap(int (*still)(void))
{
    uint64_t t0 = ws.on > 0 ? xbox_HostNowNs() : 0;
    int woken = 0;

    InterlockedExchange(&s_gpu_asleep, 1);
    InterlockedOr((volatile LONG *)&g_xbox_guest_cpu_ready, 2);
    MemoryBarrier();                    /* as in xbox_Nv2aGpuWake */
    xbox_Nv2aAckKickoff();              /* set before the title could see that */
    if (still() && !g_guest_guard_waiting
            && !InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0))
        woken = xbox_HostWakerSleepNs(s_gpu_waker, GPU_NAP_NS);
    InterlockedAnd((volatile LONG *)&g_xbox_guest_cpu_ready, ~(LONG)2);
    InterlockedExchange(&s_gpu_asleep, 0);
    if (t0)
        ws_nap(t0, woken, s_gpu_woken_ns);
    s_gpu_woken_ns = 0;
}

/* What the GPU thread owes the title on every pass, whatever it is doing:
 * its main loop calls this, and so does a wait inside a walk (FLIP_STALL),
 * or the guest's tick count and every device poll answered here stop for as
 * long as the GPU waits. */
static void nv2a_thread_duties(void)
{
    volatile uint32_t *regs = (volatile uint32_t *)g_nv2a_memory;

    if (g_guest_guard_waiting) {
        if (ws_on())
            ws.guard++;
        guest_guard_poll();
    }
    xbox_Nv2aAckBusyBits();
    for (size_t i = 0; i < sizeof(NV2A_IDLE) / sizeof(NV2A_IDLE[0]); i++) {
        volatile uint32_t *r =
            (volatile uint32_t *)((char *)regs + NV2A_IDLE[i].offset);
        if ((*r & NV2A_IDLE[i].idle_mask) != NV2A_IDLE[i].idle_mask) {
            if (ws_on())
                ws.idle_bit[i]++;
            *r |= NV2A_IDLE[i].idle_mask;
        }
    }
    dsp_ack_tick();
    poke_tick();
    framebuffer_probe_tick();
    if (g_mcpx_regs && !g_apu_mmio_trapped) {
        for (size_t i = 0; i < sizeof(MCPX_COUNTERS) / sizeof(MCPX_COUNTERS[0]); i++) {
            volatile uint32_t *c =
                (volatile uint32_t *)((char *)g_mcpx_regs + MCPX_COUNTERS[i]);
            *c += 1;
        }
    }
    /* Advance KeTickCount. It was written once at init and left frozen,
     * which silently breaks every timeout that polls it: Halo's DHCP setup
     * waits on a tick deadline that never arrives and spins forever bringing
     * up XNet. A live clock is also just the truth -- KeTickCount ticks on
     * hardware whether or not anyone is asleep. In 1 ms steps, as the
     * console's clock interrupt adds them. KeInterruptTime and
     * KeSystemTime move with it, from the same clock reading. */
    xbox_KernelTimesPublish();
}

/* Device polls of the NV2A model, named for the poll report
 * (kernel_guest_cpu.c). The PFB flush bit is the one this model answers
 * more slowly than the console's GPU, which clears it within microseconds
 * (the kernel_threads title's io.kick_flush): here the GPU thread answers
 * it between commands. NULL: not a register on the list. */
const char *xbox_DevicePollName(uint32_t addr)
{
    if (addr == XBOX_NV2A_BASE + NV2A_ACK_PFB_FLUSH)
        return "NV2A PFB flush";
    if (addr == XBOX_NV2A_BASE + NV2A_USER_DMA_GET)
        return "NV2A DMA_GET";
    return NULL;
}

/* Whether a poll of `addr` (on the list) waits on this model now. */
int xbox_DevicePollSlowNow(uint32_t addr)
{
    return addr == XBOX_NV2A_BASE + NV2A_ACK_PFB_FLUSH;
}

/* One word of the NV2A register file (offset from the register base), or NULL
 * before it is mapped. The pushbuffer executor writes what the GPU would when
 * it executes a command: PGRAPH state a title reads back, and DMA_GET. */
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset)
{
    if (!g_nv2a_memory || offset + 4 > XBOX_NV2A_SIZE)
        return NULL;
    return (volatile uint32_t *)((char *)g_nv2a_memory + offset);
}

/* Software-method traps.
 *
 * D3D marks some pushbuffer points with a NO_OPERATION carrying a value. The
 * GPU stops there (measured on a console): it latches the method and value
 * into PGRAPH_TRAPPED_ADDR and TRAPPED_DATA_LOW, sets PGRAPH_INTR's error
 * bit and NSOURCE, and closes PGRAPH_FIFO itself. It goes on only when 1 is
 * written to PGRAPH_FIFO, which D3D's handler does last, after it has read
 * the registers and acknowledged by writing PGRAPH_INTR's bits back.
 * Acknowledging alone does not start it, and nothing times out. The
 * graphics interrupt is PGRAPH_INTR masked by PGRAPH_INTR_EN: a trap that
 * arrives with the enable off stops the GPU all the same and is delivered
 * when the enable returns. XDK 3925 flips this way: the handler queues the
 * flip and the vblank DPC shows it and counts it, and Present waits on that
 * count.
 *
 * PGRAPH_INTR is write-1-to-clear, and the aperture is plain memory, where
 * the handler's write-back leaves the bits set: its DPC re-reads them and runs
 * the same trap again. So the PGRAPH page is read-only and a write to it is
 * decoded (or single-steps, like the AC'97 page); a write to PGRAPH_INTR
 * clears the bits it wrote. Reads run at full speed. */
#define PGRAPH_PAGE            0x400000u
#define PGRAPH_INTR_OFF        0x100u
#define PGRAPH_NSOURCE_OFF     0x108u
#define PGRAPH_INTR_EN_OFF     0x140u
#define PGRAPH_FIFO_OFF        0x720u
#define PGRAPH_TRAPPED_ADDR    0x704u
#define PGRAPH_TRAPPED_DATA    0x708u
#define PGRAPH_INTR_ERROR      (1u << 20)
#define PGRAPH_NSOURCE_METHOD  (1u << 1)
#define PMC_INTR_PGRAPH        (1u << 12)
#define PCRTC_PAGE             0x600000u
#define PCRTC_INTR_OFF         0x100u
#define PCRTC_INTR_EN_OFF      0x140u
#define PCRTC_INTR_VBLANK      (1u << 0)
#define PMC_INTR_PCRTC         (1u << 24)

#if defined(_WIN32)
#include "platform/mmio_decode.h"
#include "nv2a_flip_counters.h"

/* A register page kept as the hardware keeps it: read-only to the title,
 * its interrupt status write-1-to-clear, and its line in PMC_INTR_0 up
 * while a status bit and its enable are both set. A title's write faults
 * and is decoded and done through `alias`, a writable second view of the
 * page (the aperture is a section when pgraph_decode_wanted()), in one
 * exception. Without the view, or for an instruction the decoder does not
 * know, the page is opened around the write, which single-steps. */
typedef struct RegPage {
    const char *name;
    uint32_t base;              /* in the register file */
    uint32_t intr, intr_en;     /* in the page */
    uint32_t line_bits;         /* the status bits that raise the line */
    uint32_t pmc_bit;           /* the line */
    void (*wrote)(uint32_t off, uint32_t size);   /* after a title's write */
    char *page;                 /* NULL: not kept */
    char *alias;
    volatile LONG undecoded;
} RegPage;

static void pgraph_increment_check(uint32_t off, uint32_t size);

static RegPage g_pg = { "PGRAPH", PGRAPH_PAGE, PGRAPH_INTR_OFF, PGRAPH_INTR_EN_OFF,
                        0xFFFFFFFFu, PMC_INTR_PGRAPH, pgraph_increment_check };
static RegPage g_pc = { "PCRTC", PCRTC_PAGE, PCRTC_INTR_OFF, PCRTC_INTR_EN_OFF,
                        PCRTC_INTR_VBLANK, PMC_INTR_PCRTC, NULL };
static RegPage *const g_reg_pages[] = { &g_pg, &g_pc };

/* One lock for both pages: a title's write and the GPU thread's or the
 * vblank's own. */
static CRITICAL_SECTION g_pgraph_cs;
/* The write this thread is stepping over, g_pgraph_cs held until the step:
 * its page, where it landed, and the status before it. */
static RECOMP_TLS RegPage *s_rp_stepping;
static RECOMP_TLS uint32_t s_rp_off, s_rp_before;

#define RP_REG(p, off) (*(volatile uint32_t *)((p)->page + (off)))
#define RP_W(p, off)   (*(volatile uint32_t *)(((p)->alias ? (p)->alias \
                                                           : (p)->page) + (off)))
#define PG_REG(off) RP_REG(&g_pg, off)
#define PG_W(off)   RP_W(&g_pg, off)

/* Open the page for this thread's own writes, and close it; the caller holds
 * g_pgraph_cs. Nothing to do with the writable view. */
static void regpage_open(RegPage *p)
{
    DWORD old;
    if (!p->alias)
        VirtualProtect(p->page, 0x1000, PAGE_READWRITE, &old);
}
static void regpage_close(RegPage *p)
{
    DWORD old;
    if (!p->alias)
        VirtualProtect(p->page, 0x1000, PAGE_READONLY, &old);
}

/* The page's line in PMC_INTR_0. Called with g_pgraph_cs held whenever the
 * status or its enable may have changed. */
static void regpage_line(RegPage *p)
{
    volatile LONG *pmc = (volatile LONG *)((char *)g_nv2a_memory + NV2A_ACK_PMC_INTR_0);

    if (RP_REG(p, p->intr) & RP_REG(p, p->intr_en) & p->line_bits)
        InterlockedOr(pmc, (LONG)p->pmc_bit);
    else
        InterlockedAnd(pmc, (LONG)~p->pmc_bit);
}

/* A title's write at [off, off + size) has landed; `before` is the status
 * it found. Write-1-to-clear: what the write left in the status is what it
 * wrote, and those bits clear. The page is open (or the view is there). */
static void regpage_wrote(RegPage *p, uint32_t off, uint32_t size, uint32_t before)
{
    if (off < p->intr + 4 && off + size > p->intr)
        RP_W(p, p->intr) = before & ~RP_REG(p, p->intr);
    if (p->wrote)
        p->wrote(off, size);
    regpage_line(p);
}

/* The decoder's accessors (mmio_emulate). Reads come from the page itself. */
static uint64_t regpage_rd(void *dev, uint32_t off, int size)
{
    uint64_t v = 0;

    memcpy(&v, ((RegPage *)dev)->page + off, (size_t)size);
    return v;
}

static void regpage_wr(void *dev, uint32_t off, uint64_t val, int size)
{
    RegPage *p = (RegPage *)dev;
    uint32_t before = RP_REG(p, p->intr);

    memcpy(p->alias + off, &val, (size_t)size);
    regpage_wrote(p, off, (uint32_t)size, before);
}

/* The flip indices (nv2a_flip_counters.h), kept in PGRAPH_SURFACE where the
 * title can read them. The title's write of PGRAPH_INCREMENT with READ_3D
 * set moves the read index on: its D3D's release of a FLIP_STALL, once its
 * vblank interrupt has completed the flip. The register reads back 0. */
#define PGRAPH_STATUS_OFF      0x700u
#define PGRAPH_SURFACE_OFF     0x710u
#define PGRAPH_INCREMENT_OFF   0x71Cu
#define PGRAPH_INCREMENT_3D    (1u << 1)

static void pgraph_increment_check(uint32_t off, uint32_t size)
{
    if (off < PGRAPH_INCREMENT_OFF + 4 && off + size > PGRAPH_INCREMENT_OFF
            && (PG_REG(PGRAPH_INCREMENT_OFF) & PGRAPH_INCREMENT_3D)) {
        PG_W(PGRAPH_SURFACE_OFF) =
            nv2a_flip_increment_read(PG_REG(PGRAPH_SURFACE_OFF));
        PG_W(PGRAPH_INCREMENT_OFF) = 0;
        nv2a_late_completed();
        xbox_Nv2aGpuWake();             /* a FLIP_STALL may end */
    }
}

/* A title's write to a kept page, at `off` in it. */
static LONG regpage_fault(RegPage *p, PEXCEPTION_POINTERS ep, uint32_t off)
{
    DWORD old;

    /* Decoded and done through the writable view, under the lock only for
     * the store. An instruction the decoder does not know (or one reaching
     * past the page) steps instead. */
    if (p->alias && off <= 0x1000 - 8) {
        int done;

        EnterCriticalSection(&g_pgraph_cs);
        done = mmio_emulate(ep->ContextRecord, off, p, regpage_rd, regpage_wr);
        LeaveCriticalSection(&g_pgraph_cs);
        if (done)
            return EXCEPTION_CONTINUE_EXECUTION;
        if (InterlockedIncrement(&p->undecoded) <= 3) {
            const uint8_t *ip = (const uint8_t *)ep->ContextRecord->Rip;
            xbox_HostLog("  [GPU] %s write not decoded (%02X %02X %02X %02X);"
                         " stepped\n", p->name, ip[0], ip[1], ip[2], ip[3]);
        }
    }
    /* Held until the step: one write at a time, and none beside the GPU
     * thread's raise. */
    EnterCriticalSection(&g_pgraph_cs);
    if (!VirtualProtect(p->page, 0x1000, PAGE_READWRITE, &old)) {
        LeaveCriticalSection(&g_pgraph_cs);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    s_rp_stepping = p;
    s_rp_off = off;
    s_rp_before = RP_REG(p, p->intr);
    ep->ContextRecord->EFlags |= 0x100u;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static LONG CALLBACK regpage_veh(PEXCEPTION_POINTERS ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;

    if (code == EXCEPTION_SINGLE_STEP && s_rp_stepping) {
        RegPage *p = s_rp_stepping;
        DWORD old;

        s_rp_stepping = NULL;
        regpage_wrote(p, s_rp_off, 4, s_rp_before);
        VirtualProtect(p->page, 0x1000, PAGE_READONLY, &old);
        LeaveCriticalSection(&g_pgraph_cs);
        ep->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];

        for (size_t i = 0; i < sizeof g_reg_pages / sizeof g_reg_pages[0]; i++) {
            RegPage *p = g_reg_pages[i];
            uintptr_t base = (uintptr_t)p->page;

            if (p->page && fault >= base && fault < base + 0x1000)
                return regpage_fault(p, ep, (uint32_t)(fault - base));
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* PCRTC_INTR's vblank bit, masked by PCRTC_INTR_EN, is the display's line
 * in PMC_INTR_0: the vblank latches the bit here and the title's write
 * takes it down, and the line with it, at that instruction. A title that
 * acknowledges the vblank in its interrupt routine then reads no vblank
 * when a trap calls the routine a moment later; with the line left up for
 * a deferred handler's write, such a title counted every vblank twice
 * while it had flips queued. 0 when the page is not kept (traps could not
 * be armed). */
int xbox_Nv2aVblankLatch(void)
{
    if (!xbox_Nv2aPgraphTrapOn() || !g_pc.page)
        return 0;
    EnterCriticalSection(&g_pgraph_cs);
    regpage_open(&g_pc);
    RP_W(&g_pc, PCRTC_INTR_OFF) = RP_REG(&g_pc, PCRTC_INTR_OFF) | PCRTC_INTR_VBLANK;
    regpage_close(&g_pc);
    regpage_line(&g_pc);
    LeaveCriticalSection(&g_pgraph_cs);
    return 1;
}

/* Keep `p`: its writable view, where there is one, and the page read-only. */
static int regpage_keep(RegPage *p)
{
    char *page = (char *)g_nv2a_memory + p->base;
    DWORD old;

    if (g_nv2a_section)
        p->alias = (char *)MapViewOfFile(g_nv2a_section, FILE_MAP_WRITE,
                                         0, p->base, 0x1000);
    if (!VirtualProtect(page, 0x1000, PAGE_READONLY, &old))
        return 0;
    p->page = page;
    return 1;
}

static void pgraph_trap_init(void)
{
    LONG on = 0;

    if (g_nv2a_memory) {
        InitializeCriticalSection(&g_pgraph_cs);
        /* First, before the title's crash reporter, as for AC'97. */
        if (AddVectoredExceptionHandler(1, regpage_veh) && regpage_keep(&g_pg)) {
            on = 1;
            regpage_keep(&g_pc);
        }
        xbox_HostLog("  [GPU] software-method traps %s\n",
                     !on ? "could not be armed"
                     : g_pg.alias ? "on (PGRAPH_INTR write-1-to-clear, writes decoded)"
                     : "on (PGRAPH_INTR write-1-to-clear, writes stepped)");
    }
    InterlockedExchange(&g_pgraph_trap_on, on);
}

int xbox_Nv2aPgraphTrapOn(void)
{
    if (g_pgraph_trap_on < 0)
        pgraph_trap_init();
    return g_pgraph_trap_on > 0;
}

int xbox_Nv2aPgraphRaise(uint32_t trapped_addr, uint32_t data)
{
    static int said;

    if (!xbox_Nv2aPgraphTrapOn())
        return 0;
    EnterCriticalSection(&g_pgraph_cs);
    regpage_open(&g_pg);
    PG_W(PGRAPH_TRAPPED_ADDR) = trapped_addr;
    PG_W(PGRAPH_TRAPPED_DATA) = data;
    PG_W(PGRAPH_NSOURCE_OFF) = PGRAPH_NSOURCE_METHOD;
    PG_W(PGRAPH_INTR_OFF) = PG_REG(PGRAPH_INTR_OFF) | PGRAPH_INTR_ERROR;
    PG_W(PGRAPH_FIFO_OFF) = PG_REG(PGRAPH_FIFO_OFF) & ~1u;
    regpage_close(&g_pg);
    regpage_line(&g_pg);
    LeaveCriticalSection(&g_pgraph_cs);
    if (said < 3) {
        said++;
        xbox_HostLog("  [GPU] trap %08X data %08X: PGRAPH_INTR_EN %08X\n",
                     trapped_addr, data, PG_REG(PGRAPH_INTR_EN_OFF));
    }
    return 1;
}

/* The GPU thread waits here, PGRAPH_FIFO closed by the raise, until the
 * title writes 1 to it. No bound, as for FLIP_STALL: it is said once a
 * second instead. While the interrupt's line is up the ISR is asked for,
 * again every 2 ms: a request that found the ISR masked stays latched for
 * the DPC, which may have finished its pass just before. The title's
 * handler can KickOff before it opens the FIFO, spinning on the PFB flush
 * that only this thread clears, so that is answered on every turn and the
 * thread's other duties every 200 us. */
void xbox_Nv2aPgraphTrapWait(void)
{
    volatile LONG *pmc = (volatile LONG *)((char *)g_nv2a_memory + NV2A_ACK_PMC_INTR_0);
    uint64_t start, asked = 0, duties = 0, said = 0, now;
    int place, was;

    if (!xbox_Nv2aPgraphTrapOn() || (PG_REG(PGRAPH_FIFO_OFF) & 1))
        return;
    was = nv2a_perf_phase(NV2A_PERF_TRAP);
    start = xbox_HostNowNs();
    place = ws_wait_begin(WS_TRAP);
    while (!(PG_REG(PGRAPH_FIFO_OFF) & 1)
           && !InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        ws_wait_turn();
        xbox_Nv2aAckKickoff();
        now = xbox_HostNowNs();
        if (!duties || now - duties >= 200000u) {
            nv2a_thread_duties();
            duties = now;
        }
        if ((*pmc & (LONG)PMC_INTR_PGRAPH) && (!asked || now - asked >= 2000000u)) {
            xbox_Nv2aRaiseGpuIrq();
            asked = now;
        }
        if ((now - start) / 1000000000u > said && said < 5) {
            said = (now - start) / 1000000000u;
            xbox_HostLog("  [GPU] trap: %u s with PGRAPH_FIFO closed by it"
                         " (PGRAPH_INTR %08X, PGRAPH_INTR_EN %08X)\n", (unsigned)said,
                         PG_REG(PGRAPH_INTR_OFF), PG_REG(PGRAPH_INTR_EN_OFF));
        }
        YieldProcessor();
    }
    ws_wait_end(place, start);
    nv2a_perf_phase(was);
}

/* A flip method of the pushbuffer: the indices move in PGRAPH_SURFACE. */
void xbox_Nv2aFlipMethod(uint32_t method, uint32_t param)
{
    uint32_t v;

    if (!xbox_Nv2aPgraphTrapOn())
        return;
    EnterCriticalSection(&g_pgraph_cs);
    v = PG_REG(PGRAPH_SURFACE_OFF);
    switch (method) {
    case NV097_SET_FLIP_READ:   v = nv2a_flip_set(v, NV2A_FLIP_READ_SHIFT, param); break;
    case NV097_SET_FLIP_WRITE:  v = nv2a_flip_set(v, NV2A_FLIP_WRITE_SHIFT, param); break;
    case NV097_SET_FLIP_MODULO: v = nv2a_flip_set(v, NV2A_FLIP_MODULO_SHIFT, param); break;
    case NV097_FLIP_INCREMENT_WRITE: v = nv2a_flip_increment_write(v); break;
    }
    regpage_open(&g_pg);
    PG_W(PGRAPH_SURFACE_OFF) = v;
    regpage_close(&g_pg);
    LeaveCriticalSection(&g_pgraph_cs);
}

static void pgraph_status(uint32_t v)
{
    EnterCriticalSection(&g_pgraph_cs);
    regpage_open(&g_pg);
    PG_W(PGRAPH_STATUS_OFF) = v;
    regpage_close(&g_pg);
    LeaveCriticalSection(&g_pgraph_cs);
}

/* FLIP_STALL: the GPU thread waits here while the read index equals the
 * write index, as the console's GPU does, until the title's vblank
 * interrupt (on the guest CPU) writes PGRAPH_INCREMENT. There is no bound:
 * a title that never completes the flip is stopped on the console too, and
 * going on would put the GPU ahead of the title's flip queue for good. It
 * is said once a second instead. Meanwhile the thread does what it owes
 * the title on every pass, the PFB flush answered as when idle (measured),
 * and PGRAPH_STATUS reads busy.
 * Returns 0 when the stall passed at once, 1 when it waited. */
static int flip_still_stalled(void)
{
    return nv2a_flip_stalled(PG_REG(PGRAPH_SURFACE_OFF));
}

/* The flips the title has yet to complete (nv2a_late.h). */
static void flips_left(void)
{
    uint32_t v = PG_REG(PGRAPH_SURFACE_OFF);
    uint32_t m = nv2a_flip_field(v, NV2A_FLIP_MODULO_SHIFT);
    uint32_t on = nv2a_flip_field(v, NV2A_FLIP_READ_SHIFT) + m
                - nv2a_flip_field(v, NV2A_FLIP_WRITE_SHIFT);

    nv2a_late_outstanding(m > 1 ? (int)(m - 1 - on % m) : -1);
}

int xbox_Nv2aFlipStall(void)
{
    uint64_t start, said = 0;
    int was, place;

    if (!xbox_Nv2aPgraphTrapOn())
        return 0;
    if (!nv2a_flip_stalled(PG_REG(PGRAPH_SURFACE_OFF))) {
        flips_left();
        return 0;
    }
    pgraph_status(1);
    was = nv2a_perf_phase(NV2A_PERF_HOLD);
    start = xbox_HostNowNs();
    place = ws_wait_begin(WS_FLIP);
    while (nv2a_flip_stalled(PG_REG(PGRAPH_SURFACE_OFF))
           && !InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        uint64_t s = (xbox_HostNowNs() - start) / 1000000000u;

        ws_wait_turn();
        nv2a_thread_duties();
        if (s > said && s <= 5) {
            said = s;
            xbox_HostLog("  [GPU] FLIP_STALL: %u s with no PGRAPH_INCREMENT"
                         " from the title (PGRAPH_SURFACE %08X)\n", (unsigned)s,
                         PG_REG(PGRAPH_SURFACE_OFF));
        }
        if (gpu_sleep_on())
            gpu_nap(flip_still_stalled);
        else
            Sleep(0);
    }
    ws_wait_end(place, start);
    nv2a_perf_phase(was);
    flips_left();
    pgraph_status(0);
    return 1;
}
#else
void xbox_Nv2aFlipMethod(uint32_t method, uint32_t param) { (void)method; (void)param; }
int xbox_Nv2aFlipStall(void) { return 0; }
int xbox_Nv2aPgraphTrapOn(void) { g_pgraph_trap_on = 0; return 0; }
int xbox_Nv2aVblankLatch(void) { return 0; }
int xbox_Nv2aPgraphRaise(uint32_t trapped_addr, uint32_t data)
{
    (void)trapped_addr; (void)data;
    return 0;
}
void xbox_Nv2aPgraphTrapWait(void) { }
#endif

void xbox_CpuLook(Nv2aLateGame *out);        /* kernel_cpu.c */

/* The pushbuffer walk and the executor (nv2a_pb_walk.c, nv2a_pb_exec.c). */
extern void nv2a_pb_scan(uint32_t put);
extern void nv2a_pb_scan_report(void);
extern void nv2a_pb_exec_idle(void);
extern void nv2a_pb_exec_idle_poll(void);

/* The walk's and the executor's report, off unless RECOMP_PB_REPORT_MS gives
 * its interval (at least 100 ms) or something is on that comes with it: then
 * every 10 s. */
static long report_interval(void)
{
    static const char *const with[] = {
        "RECOMP_NV2A_TRACE", "RECOMP_PB_SCAN", "RECOMP_PB_UNHANDLED_ALL", "RECOMP_FB_DUMP",
        "RECOMP_PEEK", "RECOMP_PEEK_CHAIN", "RECOMP_FIND_NAN", "RECOMP_FIND_QUAD",
        "RECOMP_TEX_STATE" };
    const char *e = getenv("RECOMP_PB_REPORT_MS");
    size_t i;

    if (e) {
        long ms = atol(e);

        return ms <= 0 ? 0 : ms < 100 ? 100 : ms;
    }
    for (i = 0; i < sizeof with / sizeof with[0]; i++)
        if (getenv(with[i]))
            return 10000;
    return 0;
}

static void nv2a_walk_report(DWORD now_ms)
{
    static long report_ms = -1;
    static DWORD last_report;

    if (report_ms < 0)
        report_ms = report_interval();
    if (report_ms && now_ms - last_report > (uint64_t)report_ms) {
        last_report = now_ms;
        nv2a_pb_scan_report();
    }
}

/* Execute what the title submitted up to `put`. The walk moves DMA_GET
 * itself, and follows the title when it moves it. */
static void nv2a_walk_to(uint32_t put, DWORD now_ms)
{
    nv2a_pb_scan(put);
    nv2a_walk_report(now_ms);
}

/* The GPU thread: its duties to the title, then whatever the title has
 * submitted since the last pass. With nothing new for 2 s it looks again
 * all the same. */
static DWORD WINAPI nv2a_ack_thread(LPVOID param)
{
    volatile uint32_t *regs = (volatile uint32_t *)param;
    DWORD last_put_ms = 0;
    uint32_t last_put = 0;

    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        DWORD now_ms;
        uint32_t put;

        nv2a_perf_phase(NV2A_PERF_TITLE);
        ws_idle_turn();
        nv2a_thread_duties();
        now_ms = GetTickCount();
        put = *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
        if (put != last_put || (now_ms - last_put_ms) > 2000) {
            if (put != last_put)
                ws_submission();
            nv2a_perf_phase(NV2A_PERF_WORK);
            nv2a_walk_to(put, now_ms);
            nv2a_pb_exec_idle();
            xbox_CpuDeviceEvent();          /* GET moved */
            nv2a_perf_phase(NV2A_PERF_TITLE);
            last_put = put;
            last_put_ms = now_ms;
            /* GET stuck behind PUT is the shape of a pushbuffer-full
             * hang. */
            if (g_nv2a_trace) {
                uint32_t g = *(volatile uint32_t *)
                             ((char *)regs + NV2A_USER_DMA_GET);
                xbox_HostLog("  [NV2A] DMA_PUT = 0x%08X  DMA_GET = "
                             "0x%08X%s\n", put, g,
                             g == put ? "" : "  (GPU behind)");
            }
        } else {
            uint64_t t = ws_on() ? xbox_HostNowNs() : 0;

            nv2a_pb_exec_idle_poll();
            ws_poll(t);
        }
        /* PCRTC_START: the frame buffer the title has put on screen. */
        if (g_nv2a_trace) {
            static uint32_t last_start = 0xFFFFFFFFu;
            uint32_t start = *(volatile uint32_t *)((char *)regs + 0x600800);
            if (start != last_start) {
                last_start = start;
                xbox_HostLog("  [NV2A] PCRTC_START = 0x%08X\n", start);
            }
        }

        Sleep(0);  /* yield; the waiter is spinning on another core */
    }
    return 0;
}

static void log_flush_at_exit(const char *why)
{
    (void)why;
    xbox_HostLogFlush();
}

void xbox_Nv2aAckStart(void)
{
    dsp_ack_init();
    poke_init();
    g_nv2a_ack_stop = 0;
    nv2a_late_ask = xbox_CpuLook;
    recomp_exit_hook_add(log_flush_at_exit);
    g_nv2a_ack_thread = CreateThread(NULL, 0, nv2a_ack_thread,
                                     g_nv2a_memory, 0, NULL);
    if (g_nv2a_ack_thread) {
        fprintf(stderr, "  NV2A busy-bit ack: %zu register(s) acknowledged\n",
                sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]));
    }
}
