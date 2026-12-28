/*
 * GP effects runtime: stands in for DirectSound's GP DSP program and runs a
 * title's effects (reverb, crosstalk, delays) translated to C.
 *
 * DirectSound loads one program into the GP, the same 371 words in every
 * title checked (XDK 3911 to 5849). It loads an effects image's code to
 * P:$171 and its state to X:$80 when the CPU rings the doorbell, and each
 * frame calls P:$171 once, copies mixbins 0-5 out to the EP and mixbins
 * 11-30 to scratch $B000 (sends_copy). This file
 * does those steps in plain C. The code DirectSound uploads is matched by
 * its hash to a chain that tools/apu/gp_fx_gen.py translated at regen time;
 * with no match, the mixdown sums every bin (apu_dsp.c).
 *
 * What the console showed (lab titles fx v1 and gp v5, 2026-12-12):
 * - X:$0C00-$0FFF and X:$1400-$17FF are the same 1024 words, the 32
 *   mixbins. The VP's mix replaces them at the start of each frame, an
 *   effect's write replaces a value (no sum), and the output copy takes
 *   them as they are.
 * - Scratch DMA format 6 moves the low 24 bits of each 32-bit word,
 *   format 2 the top 24.
 */
#include "apu_gp.h"
#include "platform/bringup.h"
#include "platform/host_log.h"
#include "apu_mixcap.h"
#include "apu_regs.h"
#include "apu_shim.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

#define GP_CMD_BLOCK  0x800u      /* scratch: the six-word command block */
#define GP_CODE        0x818u      /* scratch: the effects code */
#define GP_P_WORDS     0x1000u     /* code DirectSound may load, from P:$171 */
#define GP_STATE_AT    0x80u
#define GP_OUTPUTS     6           /* mixbins the output copy sends to the EP */
#define GP_X_CPU_WORDS 0x1800u     /* X words the CPU window shows: up to the Y window at +$6000 */

static dsp_t s_gp;
static const apu_gp_chain *s_chains;
static int s_chain_count;
static const apu_gp_chain *s_cur;
static uint64_t s_logged_hash;
static int s_y_logged;
static int s_bypass;               /* the A/B switch: effects heard or not */
static int s_sends_out;            /* scratch $B000 holds a frame (sends_copy) */
static int s_sends_stale;          /* reset left it there: logged when the GP runs again */

/* For the menu (xbox_AudioFx*): X as the first state upload after the code
 * left it, the uploads since, and each mixbin's energy before and after the
 * chain, smoothed over about half a second. */
#define FX_MAX 16
static uint32_t s_base[0x1000];
static int s_base_set, s_updates, s_fx_updates[FX_MAX];
static uint64_t s_last_update;
static float s_energy_in[NUM_MIXBINS], s_energy_out[NUM_MIXBINS];

int xbox_AudioEffects(void)
{
    return !qatomic_read(&s_bypass);
}

void xbox_AudioEffectsSet(int on)
{
    if (on == !qatomic_read(&s_bypass))
        return;
    qatomic_set(&s_bypass, !on);
    xbox_HostLog("[APU-GP] effects %s (A/B switch)\n", on ? "heard" : "bypassed");
}

void apu_gp_register(const apu_gp_chain *chains, int count)
{
    s_chains = chains;
    s_chain_count = count;
    xbox_HostLog("[APU-GP] effects runtime: %d translated chain(s)\n", count);
}

const dsp_t *apu_gp_state(void) { return &s_gp; }
const apu_gp_chain *apu_gp_current(void) { return s_cur; }

void apu_gp_reset(void)
{
    int i;
    /* While the GP is held, nothing rewrites $B000: the voices that loop it
     * play its last frame over and over, a buzz. Logged to find it. */
    s_sends_stale = s_sends_out;
    if (s_cur)
        xbox_HostLog("[APU-GP] GP reset: chain %s unloaded%s\n", s_cur->name,
                     s_sends_stale ? "; scratch $B000 keeps its last frame, replayed by the voices"
                     " that loop it until the GP runs again" : "");
    memset(&s_gp, 0, sizeof s_gp);
    for (i = 0; i < 8; i++)
        s_gp.m[i] = M24;                   /* linear addressing */
    s_cur = NULL;
}

/* Scratch is the pages GPSADDR's table names: 8 bytes an entry, the page's
 * physical address first, up to GPSMAXSGE entries. */
uint8_t *apu_gp_scratch(dsp_t *s, uint32_t sa)
{
    MCPXAPUState *d = (MCPXAPUState *)s->ctx;
    uint32_t table, page;

    if (!d || (sa & 3))
        return NULL;
    table = qatomic_read(&d->regs[NV_PAPU_GPSADDR]);
    if (!table || (sa >> 12) > qatomic_read(&d->regs[NV_PAPU_GPSMAXSGE]))
        return NULL;
    page = ldl_le_phys(address_space_memory, table + (sa >> 12) * 8);
    if (!page)
        return NULL;
    /* An entry need not be page-aligned (DirectSound gives the effects'
     * delay lines unaligned ones); as for the VP, it is added as it is. */
    return mcpx_apu_phys(page + (sa & 0xFFFu));
}

/* A scratch word as a format 6 transfer reads it: the low 24 bits. */
static int scratch_word(MCPXAPUState *d, uint32_t sa, uint32_t *v)
{
    uint8_t *p;
    s_gp.ctx = d;
    p = apu_gp_scratch(&s_gp, sa);
    if (!p)
        return 0;
    memcpy(v, p, 4);
    *v &= M24;
    return 1;
}

static void load_code(MCPXAPUState *d, uint32_t n)
{
    static uint32_t words[GP_P_WORDS];
    uint64_t h;
    int i;

    if (!n || n > GP_P_WORDS - 0x171) {
        xbox_HostLog("[APU-GP] effects code of %u words: not loaded\n", n);
        s_cur = NULL;
        return;
    }
    for (i = 0; i < (int)n; i++)
        if (!scratch_word(d, GP_CODE + 4 * i, &words[i])) {
            xbox_HostLog("[APU-GP] effects code: scratch 0x%X unmapped\n", GP_CODE + 4 * i);
            s_cur = NULL;
            return;
        }
    h = apu_gp_hash(words, n);
    apu_mixcap_fx(MIXCAP_FX_CODE, 0x171, words, n);

    /* DirectSound clears X:$80-$FFF and Y before loading, and sets
     * m0-m5 linear (the others already are). */
    memset(&s_gp.x[GP_STATE_AT], 0, (0x1000 - GP_STATE_AT) * 4);
    memset(s_gp.y, 0, sizeof s_gp.y);
    for (i = 0; i < 8; i++)
        s_gp.m[i] = M24;

    s_cur = NULL;
    s_base_set = 0;
    s_updates = 0;
    memset(s_fx_updates, 0, sizeof s_fx_updates);
    for (i = 0; i < s_chain_count; i++)
        if (s_chains[i].words == n && s_chains[i].hash == h)
            s_cur = &s_chains[i];
    if (s_cur)
        xbox_HostLog("[APU-GP] effects code %u words, hash %016llX: chain %s\n",
                     n, (unsigned long long)h, s_cur->name);
    else if (h != s_logged_hash)
        xbox_HostLog("[APU-GP] effects code %u words, hash %016llX: no translated"
                     " chain, every mixbin mixed down without effects\n", n,
                     (unsigned long long)h);
    s_logged_hash = h;
}

static void load_state(MCPXAPUState *d, uint32_t src, uint32_t dest, uint32_t n)
{
    static uint32_t words[0x1800];
    uint32_t i, v;

    /* The program's DMA reaches X up to $17FF. */
    if (dest + n > 0x1800) {
        xbox_HostLog("[APU-GP] effects state X:$%X + %u words: not loaded\n", dest, n);
        return;
    }
    for (i = 0; i < n; i++) {
        if (!scratch_word(d, src + 4 * i, &v)) {
            xbox_HostLog("[APU-GP] effects state: scratch 0x%X unmapped\n", src + 4 * i);
            return;
        }
        s_gp.x[gp_mixbuf(dest + i)] = words[i] = v;
    }
    apu_mixcap_fx(MIXCAP_FX_STATE, dest, words, n);
    if (!s_base_set) {
        memcpy(s_base, s_gp.x, sizeof s_base);
        s_base_set = 1;
    }
    s_updates++;
    s_last_update = GetTickCount64();
    if (s_cur)
        for (i = 0; i < (uint32_t)s_cur->effects && i < FX_MAX; i++) {
            uint32_t at = s_cur->effect_state[2 * i], len = s_cur->effect_state[2 * i + 1];
            if (dest < at + len && at < dest + n)
                s_fx_updates[i]++;
        }
}

/* The menu's view (apu_gp.h). */
const char *xbox_AudioFxChain(void)
{
    const apu_gp_chain *c = s_cur;
    return c ? c->name : NULL;
}

int xbox_AudioFxCount(void)
{
    const apu_gp_chain *c = s_cur;
    if (!c || !c->effect_state)
        return 0;
    return c->effects < FX_MAX ? c->effects : FX_MAX;
}

int xbox_AudioFxGet(int k, XboxAudioFx *fx)
{
    const apu_gp_chain *c = s_cur;
    uint32_t i, at, len;

    memset(fx, 0, sizeof *fx);
    /* The count from c itself: s_cur may be another chain by now. */
    if (!c || !c->effect_state || k < 0 || k >= (c->effects < FX_MAX ? c->effects : FX_MAX))
        return 0;
    at = c->effect_state[2 * k];
    len = c->effect_state[2 * k + 1];
    fx->at = at;
    fx->words = len;
    /* The state's header, as DirectSound's images have it: delay scratch
     * offset and size, Y offset and size, flags, then the mixbins read (as
     * X:$1400 + 32 x bin) and written ($0C00 + 32 x bin). */
    if (len > 4) {
        fx->delay_bytes = s_gp.x[at + 1];
        fx->flags = s_gp.x[at + 4];
    }
    for (i = 5; i < len; i++) {
        uint32_t v = s_gp.x[at + i];
        if (v & 0x1F)
            break;
        if (v >= GP_MIXBUF_ALT && v < GP_MIXBUF_ALT + GP_MIXBUF_WORDS && fx->ins < 8)
            fx->in[fx->ins++] = (int)((v - GP_MIXBUF_ALT) / NUM_SAMPLES_PER_FRAME);
        else if (v >= GP_MIXBUF && v < GP_MIXBUF + GP_MIXBUF_WORDS && fx->outs < 8)
            fx->out[fx->outs++] = (int)((v - GP_MIXBUF) / NUM_SAMPLES_PER_FRAME);
        else
            break;
    }
    if (s_base_set)
        for (i = 0; i < len; i++)
            fx->changed += s_gp.x[at + i] != s_base[at + i];
    fx->updates = s_fx_updates[k];
    return 1;
}

int xbox_AudioFxState(int k, uint32_t *words, uint8_t *changed, int max)
{
    XboxAudioFx fx;
    int i, n;

    if (!xbox_AudioFxGet(k, &fx))
        return 0;
    n = (int)fx.words < max ? (int)fx.words : max;
    for (i = 0; i < n; i++) {
        words[i] = s_gp.x[fx.at + i];
        if (changed)
            changed[i] = s_base_set && words[i] != s_base[fx.at + i];
    }
    return n;
}

int xbox_AudioFxUpdates(int64_t *ms_ago)
{
    if (ms_ago)
        *ms_ago = s_updates ? (int64_t)(GetTickCount64() - s_last_update) : -1;
    return s_cur ? s_updates : 0;
}

void xbox_AudioFxLevels(float in_db[32], float out_db[32])
{
    int b;
    for (b = 0; b < 32; b++) {
        float i = b < NUM_MIXBINS ? s_energy_in[b] : 0.0f;
        float o = b < NUM_MIXBINS ? s_energy_out[b] : 0.0f;
        in_db[b] = i > 1e-15f ? 10.0f * log10f(i) : -150.0f;
        out_db[b] = o > 1e-15f ? 10.0f * log10f(o) : -150.0f;
    }
}

static void make_dir(const char *dir)
{
#ifdef _WIN32
    (void)_mkdir(dir);
#else
    (void)mkdir(dir, 0777);
#endif
}

/* DIAG RECOMP_APU_GP_DUMP=<folder>: each command logged, and GP X and Y
 * memory after it written to <folder>/gpN.bin (the first 64). The folder
 * is made if it does not exist. */
static void dump_memory(const uint32_t blk[6])
{
    static int n;
    const char *dir = getenv("RECOMP_APU_GP_DUMP");
    char path[512];
    FILE *f;

    if (!dir || !*dir || n >= 64)
        return;
    snprintf(path, sizeof path, "%s/gp%02d.bin", dir, n);
    {
        /* Where the state words sit in the guest's own address space, for
         * XR_WATCH on the code that fills them. */
        extern ptrdiff_t g_xbox_mem_offset;
        uint8_t *src = apu_gp_scratch(&s_gp, blk[2]);
        xbox_HostLog("[APU-GP] command %u: offset %u, code %u words, state %u words from 0x%X"
                     " (guest %08llX) -> %s\n", blk[4], blk[0], blk[1], blk[3], blk[2],
                     src ? (unsigned long long)((uintptr_t)src - (uintptr_t)g_xbox_mem_offset) : 0ull, path);
    }
    if (n++ == 0)
        make_dir(dir);              /* its parent must exist */
    if ((f = fopen(path, "wb")) != NULL) {
        fwrite(s_gp.x, sizeof s_gp.x, 1, f);
        fwrite(s_gp.y, sizeof s_gp.y, 1, f);
        fclose(f);
    } else {
        xbox_HostLog("[APU-GP] cannot write %s\n", path);
    }
}

/* The CPU's window on GP memory, APU + $30000: X a word every 4 bytes, then Y
 * at +$6000. It is plain RAM, not trapped (titles bulk-copy it), so the
 * runtime copies its memory there after each command and frame.
 * DirectSound's GetEffectData reads an effect's state back from it before
 * updating part of it; reading zeros, it rewrote a reverb with the late
 * lines' filters at 0 and the late reverb silent. CPU writes there are not
 * seen. */
#define GP_CPU_WINDOW  0xFE830000u
static void cpu_window_update(void)
{
    extern ptrdiff_t g_xbox_mem_offset;
    static int mapped = -1;
    uint32_t *w;

    if (!g_xbox_mem_offset)
        return;
    w = (uint32_t *)((uintptr_t)g_xbox_mem_offset + GP_CPU_WINDOW);
    if (mapped < 0) {                      /* the MCPX aperture, if it was committed */
        MEMORY_BASIC_INFORMATION mi;
        mapped = VirtualQuery(w, &mi, sizeof mi) && mi.State == MEM_COMMIT
                 && (mi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE))
                 && (uintptr_t)mi.BaseAddress + mi.RegionSize
                    >= (uintptr_t)(w + GP_X_CPU_WORDS + YSIZE);
        if (!mapped)
            xbox_HostLog("[APU-GP] GP memory window at 0x%08X not mapped: CPU reads of it"
                         " stay 0\n", GP_CPU_WINDOW);
    }
    if (!mapped)
        return;
    memcpy(w, s_gp.x, 4 * GP_MIXBUF_ALT);
    memcpy(w + GP_MIXBUF_ALT, &s_gp.x[GP_MIXBUF], 4 * GP_MIXBUF_WORDS);
    memcpy(w + GP_X_CPU_WORDS, s_gp.y, sizeof s_gp.y);
}

void apu_gp_command(MCPXAPUState *d)
{
    uint32_t blk[6];
    int i;

    for (i = 0; i < 6; i++)
        if (!scratch_word(d, GP_CMD_BLOCK + 4 * i, &blk[i]))
            return;
    /* X:$0 state offset, X:$1 code words, X:$2 state source, X:$3 state
     * words, X:$4 command */
    if (blk[4] & 1)
        load_code(d, blk[1]);
    if (blk[4] & 2)
        load_state(d, blk[2], GP_STATE_AT + blk[0], blk[3]);
    if (blk[4] & ~3u)
        xbox_HostLog("[APU-GP] command 0x%X: bits above 1 ignored\n", blk[4]);
    cpu_window_update();
    dump_memory(blk);
}

/* The VP's mixbins as 24-bit words: a 16-bit sample at 0 dB is sample << 8
 * (console, gp v5), so full scale 1.0 is 2^23. */
static uint32_t to_word(float f)
{
    float v = f * 8388608.0f;
    if (v >= 8388607.0f) return 0x7FFFFFu;
    if (v <= -8388608.0f) return 0x800000u;
    return (uint32_t)(int32_t)(v < 0 ? v - 0.5f : v + 0.5f) & M24;
}

static float to_float(uint32_t w)
{
    return (float)sx24(w) / 8388608.0f;
}

/* Its cost, and how often the APU asked for a frame: two lines every 10 s
 * of host time under RECOMP_BRINGUP. */
static struct {
    LARGE_INTEGER freq, since;
    int64_t calls, frames, sum, worst;
    /* Loudness, as energy per sample summed over the bins: what goes in on
     * bins 0-5 (the dry mix) and 6-31 (sends), what comes out on 0-5, and
     * what the effects changed there (out - in), heard or bypassed. */
    double dry, sends, out, added;
} s_cost;

/* dB below full scale of an energy summed over the frames' samples */
static double level_db(double energy, int64_t frames)
{
    double e = frames ? energy / ((double)frames * NUM_SAMPLES_PER_FRAME) : 0.0;
    return e > 1e-15 ? 10.0 * log10(e) : -150.0;
}

static void cost_report(LARGE_INTEGER now)
{
    if (!s_cost.freq.QuadPart) {
        QueryPerformanceFrequency(&s_cost.freq);
        s_cost.since = now;
    }
    if (now.QuadPart - s_cost.since.QuadPart < 10 * s_cost.freq.QuadPart)
        return;
    if (!xbox_BringupMs())
        ;
    else if (s_cost.frames)
        xbox_HostLog("[APU-GP] %lld frames, %lld with the chain %s: mean %.1f us, worst %.1f us"
                     " (%.2f%% of their audio time)\n", (long long)s_cost.calls,
                     (long long)s_cost.frames, s_cur ? s_cur->name : "(unloaded)",
                     1e6 * s_cost.sum / s_cost.frames / s_cost.freq.QuadPart,
                     1e6 * s_cost.worst / s_cost.freq.QuadPart,
                     100.0 * s_cost.sum / s_cost.freq.QuadPart / (s_cost.frames * 32 / 48000.0));
    else
        xbox_HostLog("[APU-GP] %lld frames, none with a chain\n", (long long)s_cost.calls);
    if (xbox_BringupMs() && s_cost.frames)
        xbox_HostLog("[APU-GP] levels: dry (bins 0-5) %.1f dB, sends (6-31) %.1f dB;"
                     " out (0-5) %.1f dB, the effects' change to 0-5 %.1f dB (%+.1f dB on the dry)"
                     "%s\n", level_db(s_cost.dry, s_cost.frames),
                     level_db(s_cost.sends, s_cost.frames), level_db(s_cost.out, s_cost.frames),
                     level_db(s_cost.added, s_cost.frames),
                     level_db(s_cost.added, s_cost.frames) - level_db(s_cost.dry, s_cost.frames),
                     qatomic_read(&s_bypass) ? ", bypassed now" : "");
    s_cost.calls = s_cost.frames = s_cost.sum = s_cost.worst = 0;
    s_cost.dry = s_cost.sends = s_cost.out = s_cost.added = 0.0;
    s_cost.since = now;
}

/* DirectSound's program, after the effects and the EP copy, sends mixbins
 * 11-30 to scratch $B000 (DMA node X:$1E: out, format 6, linear, $280 words
 * from X:$1560). DirectSound plays a bin back from there with a voice that
 * loops its 32 samples, so a bin an effect filters in place reaches the
 * speakers only that way. words: the bins to send, from GP X after the
 * chain or as they came in when it is bypassed. NULL, with no chain, zeroes
 * them once: the mixdown then sums those bins itself, and the voices would
 * loop a stale frame. */
#define GP_SENDS_FROM  11u
#define GP_SENDS_AT    0xB000u
#define GP_SENDS_WORDS 0x280u

static void sends_copy(MCPXAPUState *d, const uint32_t *words)
{
    uint32_t i, v;
    uint8_t *p;

    if (!words && !s_sends_out)
        return;
    s_gp.ctx = d;
    for (i = 0; i < GP_SENDS_WORDS; i++) {
        if (!(p = apu_gp_scratch(&s_gp, GP_SENDS_AT + 4 * i)))
            break;
        v = words ? words[i] & M24 : 0;
        memcpy(p, &v, 4);
    }
    s_sends_out = words != NULL;
}

int apu_gp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    LARGE_INTEGER t0, t1;
    int b, i;

    QueryPerformanceCounter(&t0);
    s_cost.calls++;
    if (s_sends_stale) {
        s_sends_stale = 0;
        xbox_HostLog("[APU-GP] GP running again: scratch $B000 rewritten\n");
    }
    if (!s_cur) {
        sends_copy(d, NULL);
        cost_report(t0);
        return 0;
    }
    for (b = 0; b < NUM_MIXBINS; b++)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            s_gp.x[GP_MIXBUF + b * NUM_SAMPLES_PER_FRAME + i] = to_word(mixbins[b][i]);
    s_gp.ctx = d;
    s_gp.err = 0;
    s_cur->run(&s_gp);
    cpu_window_update();
    QueryPerformanceCounter(&t1);
    s_cost.frames++;
    s_cost.sum += t1.QuadPart - t0.QuadPart;
    if (t1.QuadPart - t0.QuadPart > s_cost.worst)
        s_cost.worst = t1.QuadPart - t0.QuadPart;
    for (b = 0; b < NUM_MIXBINS; b++) {
        float ein = 0.0f, eout = 0.0f;
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            double v = mixbins[b][i], o, c;
            o = to_float(s_gp.x[GP_MIXBUF + b * NUM_SAMPLES_PER_FRAME + i]);
            ein += (float)(v * v);
            eout += (float)(o * o);
            if (b >= GP_OUTPUTS) {
                s_cost.sends += v * v;
                continue;
            }
            c = o - v;
            s_cost.dry += v * v;
            s_cost.out += o * o;
            s_cost.added += c * c;
        }
        /* the menu's meters: 1500 frames a second, so 1/750 is half a second */
        s_energy_in[b] += (ein / NUM_SAMPLES_PER_FRAME - s_energy_in[b]) / 750.0f;
        s_energy_out[b] += (eout / NUM_SAMPLES_PER_FRAME - s_energy_out[b]) / 750.0f;
    }
    cost_report(t1);
    if (s_gp.err) {
        if (s_gp.err == 44)
            xbox_HostLog("[APU-GP] chain %s ran past its instruction budget, looping at"
                         " P:$%X: no effects until the next code load\n",
                         s_cur->name, 0x171 + s_gp.at);
        else
            xbox_HostLog("[APU-GP] chain %s stopped with error %d: no effects"
                         " until the next code load\n", s_cur->name, s_gp.err);
        s_cur = NULL;
        sends_copy(d, NULL);
        return 0;
    }
    if (qatomic_read(&s_bypass)) {
        /* A/B: the chain ran, its output unused. The mix goes on as the
         * VP made it, as with DirectSound's empty chain. */
        static uint32_t dry[GP_SENDS_WORDS];
        for (i = 0; i < (int)GP_SENDS_WORDS; i++)
            dry[i] = to_word(mixbins[GP_SENDS_FROM + i / NUM_SAMPLES_PER_FRAME]
                                    [i % NUM_SAMPLES_PER_FRAME]);
        sends_copy(d, dry);
        return 1;
    }
    sends_copy(d, &s_gp.x[GP_MIXBUF + GP_SENDS_FROM * NUM_SAMPLES_PER_FRAME]);
    for (b = 0; b < NUM_MIXBINS; b++)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            mixbins[b][i] = b < GP_OUTPUTS
                ? to_float(s_gp.x[GP_MIXBUF + b * NUM_SAMPLES_PER_FRAME + i]) : 0.0f;
    return 1;
}

/* DirectSound hands each effect a pointer into this window (its Y memory);
 * the first access is logged to see which titles use it. */
uint32_t apu_gp_y_read(uint32_t off)
{
    if (!s_y_logged++)
        xbox_HostLog("[APU-GP] CPU reads GP Y memory (first: +0x%X)\n", off);
    return off / 4 < YSIZE ? s_gp.y[off / 4] : 0;
}

void apu_gp_y_write(uint32_t off, uint32_t val)
{
    if (!s_y_logged++)
        xbox_HostLog("[APU-GP] CPU writes GP Y memory (first: +0x%X)\n", off);
    if (off / 4 < YSIZE)
        s_gp.y[off / 4] = val & M24;
}
