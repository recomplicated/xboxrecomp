/* The voice processor against a small fake guest RAM.
 *
 * apu_vp.c is compiled into this file so its static helpers can be called
 * directly. Each check below fails on the code it was written for:
 *   - adpcm_*: the decode buffers held two 36-byte blocks' worth, so a
 *     wider samples-per-block value overran them on the stack (a mono
 *     voice already at two).
 *   - voice_lock_*: VOICE_LOCK took d->lock, which the frame thread holds for
 *     a whole frame of voices, so a title's lock waited out the frame.
 *   - gain_*: a volume change stepped at the frame boundary instead of
 *     ramping across the frame.
 *   - mono_hrtf_*: a mono 3D voice was filtered into two HRTF channels, but
 *     the bin mixer still selected channels using the one-channel source
 *     format and copied the left result into every bin. Then it alternated
 *     them over the four submixes, which DirectSound programs front left,
 *     back left, front right, back right: both front bins got the left ear
 *     and both back bins the right one.
 *   - voice_fields_*: voice_set_mask was a plain read-modify-write, so the
 *     frame thread's envelope write could put back a VOICE_OFF's active bit.
 *   - hrir_*: the HRTF taps were read as two's complement; they are
 *     sign-magnitude, so every small negative tap became a large one.
 *   - idle_traps_*: each frame trapped on the first idle voice in the list,
 *     so one the title left listed hid every idle voice behind it.
 *   - ssl_*: a stream voice stayed on an empty segment list for good and
 *     replayed a list it had played.
 *   - fe_methods_*: the title's methods ran while the front end was trapped
 *     on an idle voice, beside the ISR taking that voice out of its list.
 *   - self_linked_*: an idle voice the ISR had linked to itself but left
 *     reachable took every trap, and the idle voices in the lists after it
 *     never got one.
 *   - race_counters_*: not a fix. Each race between a title's method and
 *     the frame thread that is still open must show in its counter.
 *   - filter_*: the voice filter scaled its input down by its resonance and
 *     softened its band-pass term; the console's does neither (vp v6).
 *   - decay_*: the amplitude decay fell about 8 % slower than the console's.
 *   - resampler_*: pitch interpolated between 2 samples; the console's
 *     kernel is 8-point Lagrange.
 *   - pitch_*: pitch had no ceiling; the console's stops at 3.8125.
 *
 * Run with: ctest --test-dir <build> */
#include "../../src/apu/apu_vp.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Symbols the VP takes from the rest of the APU. */
MCPXAPUState *g_state;
struct McpxApuDebug g_dbg, g_dbg_cache;
int g_dbg_voice_monitor = -1;
uint64_t g_dbg_muted_voices[4];
uint8_t *g_apu_ram_ptr;

#define RAM_SIZE   0x100000u
#define VOICE_BASE 0x10000u   /* NV_PAPU_VPVADDR */
#define SGE_BASE   0x20000u   /* NV_PAPU_VPSGEADDR */
#define DATA_BASE  0x30000u   /* what SGE entry 0 names */
#define NOTIFIER_BASE 0x40000u   /* NV_PAPU_FENADDR */

static uint8_t *s_ram;
static int s_failures;

uint8_t *mcpx_apu_phys(uint64_t addr)
{
    if (addr >= RAM_SIZE) {
        fprintf(stderr, "FAIL: guest access at 0x%llX is outside the fake RAM\n",
                (unsigned long long)addr);
        exit(1);
    }
    return s_ram + addr;
}

const char *mcpx_apu_phys_class(uint64_t addr) { (void)addr; return "fake"; }
int apu_env_on(const char *name) { (void)name; return 0; }
void xbox_HostLog(const char *format, ...) { (void)format; }
ApuIrqStats apu_irq_stats;

#define CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); s_failures++; } } while (0)

static void set_voice_reg(uint16_t v, uint32_t reg, uint32_t value)
{
    memcpy(s_ram + VOICE_BASE + v * NV_PAVS_SIZE + reg, &value, 4);
}

/* Voice 0: an ADPCM mono buffer voice whose block holds `blocks` * 36 bytes,
 * the data read through SGE entries 0 and 1. */
static void setup_adpcm_voice(MCPXAPUState *d, unsigned blocks)
{
    uint32_t fmt = (NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM << 30) |
                   (((blocks - 1) & 0x1F) << 16);
    uint32_t sge[4] = { DATA_BASE, 0, DATA_BASE + 0x1000u, 0 };

    memset(s_ram, 0, RAM_SIZE);
    memset(d, 0, sizeof(*d));
    d->regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d->regs[NV_PAPU_VPSGEADDR] = SGE_BASE;
    memcpy(s_ram + SGE_BASE, sge, sizeof(sge));
    set_voice_reg(0, NV_PAVS_VOICE_CFG_FMT, fmt);
    set_voice_reg(0, NV_PAVS_VOICE_PAR_NEXT, 0x1000);         /* EBO */

    /* A block header (predictor 0, step index 20) and varied nibbles. */
    s_ram[DATA_BASE + 2] = 20;
    for (unsigned i = 4; i < 36u * blocks; i++)
        s_ram[DATA_BASE + i] = (uint8_t)(i * 37u + 11u);
}

static void adpcm_wide_block_decodes(void)
{
    static MCPXAPUState d;
    float samples[NUM_SAMPLES_PER_FRAME][2];
    int16_t expect[65 * ADPCM_MAX_BLOCKS * 2];

    for (unsigned blocks = 1; blocks <= ADPCM_MAX_BLOCKS; blocks++) {
        setup_adpcm_voice(&d, blocks);
        adpcm_decode_block(expect, s_ram + DATA_BASE, 36u * blocks, 1);
        memset(samples, 0, sizeof(samples));
        int n = voice_get_samples(&d, 0, samples, NUM_SAMPLES_PER_FRAME);
        CHECK(n == NUM_SAMPLES_PER_FRAME, "%u blocks: %d samples", blocks, n);
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            if (samples[i][0] != int16_to_float(expect[i])) {
                CHECK(0, "%u blocks: sample %d is %f, decoder says %f",
                      blocks, i, samples[i][0], int16_to_float(expect[i]));
                break;
            }
    }
}

static void adpcm_whole_field_fits(void)
{
    /* samples-per-block is 5 bits plus one: the buffers hold every value
     * the descriptor can name, so adpcm_wide_block_decodes covers them all
     * and no voice is ever refused. */
    CHECK(ADPCM_MAX_BLOCKS >= 0x1F + 1, "ADPCM_MAX_BLOCKS %d < 32", ADPCM_MAX_BLOCKS);
}

static MCPXAPUState s_lock_d;
static volatile LONG s_lock_done;

static DWORD WINAPI lock_voice_3(LPVOID arg)
{
    (void)arg;
    voice_lock(&s_lock_d, 3, true);
    InterlockedExchange(&s_lock_done, 1);
    return 0;
}

static int lock_finishes_within(DWORD ms)
{
    HANDLE t;
    DWORD r;

    InterlockedExchange(&s_lock_done, 0);
    t = CreateThread(NULL, 0, lock_voice_3, NULL, 0, NULL);
    r = WaitForSingleObject(t, ms);
    CloseHandle(t);
    return r == WAIT_OBJECT_0 && s_lock_done;
}

static void voice_lock_waits_only_for_its_voice(void)
{
    MCPXAPUState *d = &s_lock_d;
    HANDLE t;

    qemu_mutex_init(&d->lock);
    qemu_cond_init(&d->cond);

    /* The frame thread holds d->lock for a whole frame of voices. */
    qemu_mutex_lock(&d->lock);
    CHECK(lock_finishes_within(1000),
          "VOICE_LOCK waited for d->lock, which the frame holds");
    qemu_mutex_unlock(&d->lock);
    CHECK(is_voice_locked(d, 3), "voice 3 is not locked");
    CHECK(!is_voice_locked(d, 4), "voice 4 is locked");

    /* While the processor mixes voice 3, a lock on it waits for that. */
    voice_lock(d, 3, false);
    voice_spin_lock(d, 3);
    InterlockedExchange(&s_lock_done, 0);
    t = CreateThread(NULL, 0, lock_voice_3, NULL, 0, NULL);
    CHECK(WaitForSingleObject(t, 200) == WAIT_TIMEOUT,
          "VOICE_LOCK did not wait while voice 3 was being mixed");
    voice_spin_unlock(d, 3);
    CHECK(WaitForSingleObject(t, 1000) == WAIT_OBJECT_0,
          "VOICE_LOCK did not finish once voice 3 was mixed");
    CloseHandle(t);
    CHECK(is_voice_locked(d, 3), "voice 3 is not locked");
}

/* Voice 100 (not 3D, so no HRTF) in multipass mode: its input is mixbin 20,
 * held at 1.0, and only bin 1 is audible. Full volume for a frame, then
 * silent: the second frame must fall from the first's level to nothing. */
static void gain_ramps_across_a_frame(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    const uint16_t v = 100;
    const uint32_t vola_silent = 0xFFFFFFFFu;  /* every volume 0xFFF: off */
    const uint32_t vola_full = vola_silent & ~NV_PAVS_VOICE_TAR_VOLA_VOLUME0;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    set_voice_reg(v, NV_PAVS_VOICE_CFG_FMT,
                  NV_PAVS_VOICE_CFG_FMT_MULTIPASS | (20u << 16));
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE,
                  NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);  /* envelopes off: 1.0 */
    set_voice_reg(v, NV_PAVS_VOICE_CFG_VBIN, 1);              /* V0BIN = 1 */
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFFu);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFFu);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        mixbins[20][i] = 1.0f;

    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA, vola_full);
    voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        if (fabsf(mixbins[1][i] - 1.0f) > 1e-6f) {
            CHECK(0, "frame 1 sample %d is %f, expected the voice's level 1.0",
                  i, mixbins[1][i]);
            break;
        }

    memset(mixbins[1], 0, sizeof(mixbins[1]));
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA, vola_silent);
    voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        float expect = 1.0f - (float)i / NUM_SAMPLES_PER_FRAME;
        if (fabsf(mixbins[1][i] - expect) > 1e-6f) {
            CHECK(0, "frame 2 sample %d is %f, expected the ramp's %f",
                  i, mixbins[1][i], expect);
            break;
        }
    }
}

static void mono_hrtf_keeps_binaural_channels(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    const uint16_t v = 0;
    HrtfFilter *hrtf;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    memset(mixbins, 0, sizeof(mixbins));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    /* As DirectSound programs them: front left, back left, front right,
     * back right. All four are audible here, as on a surround console; a
     * stereo one mutes the two back ones, volumes 1 and 3. */
    fe_method(&d, NV1BA0_PIO_SET_HRTF_SUBMIXES, 0x09070806);

    set_voice_reg(v, NV_PAVS_VOICE_CFG_FMT,
                  NV_PAVS_VOICE_CFG_FMT_MULTIPASS | (20u << 16));
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE,
                  NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    set_voice_reg(v, NV_PAVS_VOICE_CFG_HRTF_TARGET, 0);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA,
                  0xFFFFFFFFu & ~NV_PAVS_VOICE_TAR_VOLA_VOLUME0
                              & ~NV_PAVS_VOICE_TAR_VOLA_VOLUME1);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLB,
                  0xFFFFFFFFu & ~NV_PAVS_VOICE_TAR_VOLB_VOLUME2
                              & ~NV_PAVS_VOICE_TAR_VOLB_VOLUME3);
    /* slot 4, unfiltered, to bin 3 */
    set_voice_reg(v, NV_PAVS_VOICE_CFG_VBIN, 3u << 21);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLC,
                  0xFFFFFFFFu & ~NV_PAVS_VOICE_TAR_VOLC_VOLUME4);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        mixbins[20][i] = 0.5f;

    hrtf = &d.vp.filters[v].hrtf;
    hrtf->ch[0].hrir_coeff_tar[0] = 1.0f;
    hrtf->ch[1].hrir_coeff_tar[0] = -1.0f;

    voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        if (fabsf(mixbins[6][i] - 0.5f) > 1e-6f ||
            fabsf(mixbins[7][i] + 0.5f) > 1e-6f ||
            fabsf(mixbins[8][i] - 0.5f) > 1e-6f ||
            fabsf(mixbins[9][i] + 0.5f) > 1e-6f ||
            fabsf(mixbins[3][i] - 0.5f) > 1e-6f) {
            CHECK(0,
                  "mono HRTF sample %d routed left/right as %f/%f in front and "
                  "%f/%f behind, expected 0.5/-0.5 in both; unfiltered %f, expected 0.5",
                  i, mixbins[6][i], mixbins[7][i], mixbins[8][i], mixbins[9][i],
                  mixbins[3][i]);
            break;
        }
    }
}

/* A 3D voice names bins 0-3 itself, the submixes are 6, 8, 7, 9: with a
 * filter it plays into the submixes only, without one into its own only. */
static void hrtf_voice_without_filter_uses_its_own_bins(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    const uint16_t v = 0;

    for (int filtered = 0; filtered < 2; filtered++) {
        memset(s_ram, 0, RAM_SIZE);
        memset(&d, 0, sizeof(d));
        memset(mixbins, 0, sizeof(mixbins));
        d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
        fe_method(&d, NV1BA0_PIO_SET_HRTF_SUBMIXES, 0x09070806);
        set_voice_reg(v, NV_PAVS_VOICE_CFG_FMT,
                      NV_PAVS_VOICE_CFG_FMT_MULTIPASS | (20u << 16));
        set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
        set_voice_reg(v, NV_PAVS_VOICE_CFG_HRTF_TARGET, filtered ? 0 : HRTF_NULL_HANDLE);
        set_voice_reg(v, NV_PAVS_VOICE_CFG_VBIN, 0u | 1u << 5 | 2u << 10 | 3u << 16);
        set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA,
                      0xFFFFFFFFu & ~NV_PAVS_VOICE_TAR_VOLA_VOLUME0
                                  & ~NV_PAVS_VOICE_TAR_VOLA_VOLUME1);
        set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLB,
                      0xFFFFFFFFu & ~NV_PAVS_VOICE_TAR_VOLB_VOLUME2
                                  & ~NV_PAVS_VOICE_TAR_VOLB_VOLUME3);
        set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFFu);
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            mixbins[20][i] = 0.5f;
        for (int ch = 0; ch < 2; ch++)
            d.vp.filters[v].hrtf.ch[ch].hrir_coeff_tar[0] = 1.0f;

        voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
        for (int b = 0; b < 4; b++) {
            float own = mixbins[b][5], sub = mixbins[6 + b][5];
            CHECK(fabsf(own - (filtered ? 0.0f : 0.5f)) < 1e-6f &&
                  fabsf(sub - (filtered ? 0.5f : 0.0f)) < 1e-6f,
                  "%s filter: own bin %d has %f, submix %d has %f",
                  filtered ? "with a" : "no", b, own, 6 + b, sub);
        }
    }
}

/* A title loads HRTF entry 5: two taps per ear in each SET_HRIR word, the
 * last tap and the delay in SET_HRIR_X. What an Xbox plays for a byte, in
 * 1/2048 (the audio lab's hrtf v2 heard all 256). */
static void hrir_taps_match_console(void)
{
    static MCPXAPUState d;
    static const struct { uint8_t raw; int level; } tap[] = {
        { 0x00, 0 }, { 0x80, 0 }, { 0x01, 1 }, { 0x81, -1 }, { 0x0F, 15 },
        { 0x10, 16 }, { 0x1F, 31 }, { 0x20, 32 }, { 0x2D, 58 }, { 0x3F, 124 },
        { 0x40, 128 }, { 0xC0, -128 }, { 0x75, 1344 }, { 0x7F, 1984 }, { 0xFF, -1984 },
    };

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY, 5, 4);
    for (unsigned i = 0; i < sizeof(tap) / sizeof(tap[0]); i++) {
        const float expect = tap[i].level / 2048.0f;
        const float (*h)[HRTF_NUM_TAPS] = d.vp.hrtf.entries[5].hrir;

        mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_HRIR + 4, tap[i].raw * 0x01010101u, 4);
        mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_HRIR_X, tap[i].raw * 0x0101u, 4);
        for (int ch = 0; ch < 2; ch++)
            CHECK(h[ch][2] == expect && h[ch][3] == expect && h[ch][30] == expect,
                  "tap byte 0x%02X, ear %d: %f %f %f, expected %f", tap[i].raw,
                  ch, h[ch][2], h[ch][3], h[ch][30], expect);
    }
}

/* Runs a constant 1.0 or one impulse at the first sample through f. */
static void hrtf_run(HrtfFilter *f, int impulse, int frames, float out[][2])
{
    for (int n = 0; n < frames; n++) {
        float in[NUM_SAMPLES_PER_FRAME][2] = {{0}};

        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            in[i][0] = in[i][1] = !impulse || (n == 0 && i == 0) ? 1.0f : 0.0f;
        hrtf_filter_process(f, in, out + n * NUM_SAMPLES_PER_FRAME);
    }
}

static void hrtf_filter_matches_console(void)
{
    static HrtfFilter f;
    static float out[NUM_SAMPLES_PER_FRAME * 24][2];
    float h[2][HRTF_NUM_TAPS] = {{0}};

    /* A new voice: taps as they are, in place at once, the left ear late. */
    h[0][0] = 0.25f; h[0][1] = 0.5f; h[1][0] = 0.125f;
    hrtf_filter_init(&f);
    hrtf_filter_set_target_params(&f, h, 20.0f);
    hrtf_run(&f, 1, 2, out);
    CHECK(out[20][0] == 0.25f && out[21][0] == 0.5f && out[0][1] == 0.125f
          && out[0][0] == 0.0f && out[20][1] == 0.0f,
          "new voice: left %f %f at 20, right %f at 0", out[20][0], out[21][0], out[0][1]);

    /* 42 samples or more: no delay, in either ear. */
    for (int s = -1; s <= 1; s += 2) {
        hrtf_filter_init(&f);
        hrtf_filter_set_target_params(&f, h, 42.0f * s);
        hrtf_run(&f, 1, 2, out);
        CHECK(out[0][0] == 0.25f && out[0][1] == 0.125f,
              "delay %d: %f %f at 0", 42 * s, out[0][0], out[0][1]);
    }

    /* New taps on a constant: a line over one frame, from the old level. */
    hrtf_filter_init(&f);
    hrtf_filter_set_target_params(&f, h, 0.0f);
    hrtf_run(&f, 0, 2, out);
    h[0][1] = 0.0f;
    hrtf_filter_set_target_params(&f, h, 0.0f);
    hrtf_run(&f, 0, 2, out);
    for (int i = 0; i < 2 * NUM_SAMPLES_PER_FRAME; i++) {
        float want = 0.25f + (i < 32 ? 0.5f * (32 - i) / 32 : 0.0f);
        if (fabsf(out[i][0] - want) > 1e-5f) {
            CHECK(0, "changed taps, sample %d: %f, expected %f", i, out[i][0], want);
            break;
        }
    }

    /* The delay 0 to 20: 511/512 of a sample a frame, so 21 frames. */
    hrtf_filter_set_target_params(&f, h, 20.0f);
    hrtf_run(&f, 0, 1, out);
    CHECK(f.itd_cur == 511.0f / 512.0f, "delay after a frame %f", f.itd_cur);
    hrtf_run(&f, 0, 19, out);
    CHECK(f.itd_cur < 20.0f, "delay there after 20 frames");
    hrtf_run(&f, 0, 1, out);
    CHECK(f.itd_cur == 20.0f, "delay after 21 frames %f", f.itd_cur);
}

/* Three voices into one bin: 1, 1, then -1. Each sum is clamped, so what is
 * left is about 0, not 1. */
static void mixbins_saturate_after_each_voice(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    memset(mixbins, 0, sizeof(mixbins));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    for (uint16_t v = 100; v < 103; v++) {
        set_voice_reg(v, NV_PAVS_VOICE_CFG_FMT,
                      NV_PAVS_VOICE_CFG_FMT_MULTIPASS | (20u << 16));
        set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
        set_voice_reg(v, NV_PAVS_VOICE_CFG_VBIN, 1);
        set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA,
                      0xFFFFFFFFu & ~NV_PAVS_VOICE_TAR_VOLA_VOLUME0);
        set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFFu);
        set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFFu);
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            mixbins[20][i] = v == 102 ? -1.0f : 1.0f;
        voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    }
    CHECK(fabsf(mixbins[1][5]) < 1e-6f, "1 + 1 - 1 left %f, expected 0", mixbins[1][5]);
}

/* voice_set_mask from two threads on two fields of one word, as the frame
 * thread's envelope and a title's VOICE_OFF share PAR_STATE: each thread
 * counts its own half up, so a write that puts back the other half's old
 * value shows as a count that comes up short. */
#define FIELD_RACE_N 300000
static MCPXAPUState s_race_d;
static volatile LONG s_race_go;

static DWORD WINAPI field_race_thread(LPVOID arg)
{
    uint32_t mask = (uint32_t)(uintptr_t)arg;
    while (!s_race_go)
        ;
    for (int i = 0; i < FIELD_RACE_N; i++) {
        uint32_t n = voice_get_mask(&s_race_d, 5, NV_PAVS_VOICE_PAR_STATE, mask);
        voice_set_mask(&s_race_d, 5, NV_PAVS_VOICE_PAR_STATE, mask, (n + 1) & 0xFFFF);
    }
    return 0;
}

static void voice_fields_survive_concurrent_writes(void)
{
    HANDLE t[2];

    memset(s_ram, 0, RAM_SIZE);
    memset(&s_race_d, 0, sizeof(s_race_d));
    s_race_d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    s_race_go = 0;
    t[0] = CreateThread(NULL, 0, field_race_thread, (LPVOID)(uintptr_t)0x0000FFFFu, 0, NULL);
    t[1] = CreateThread(NULL, 0, field_race_thread, (LPVOID)(uintptr_t)0xFFFF0000u, 0, NULL);
    InterlockedExchange(&s_race_go, 1);
    WaitForMultipleObjects(2, t, TRUE, INFINITE);
    CloseHandle(t[0]);
    CloseHandle(t[1]);

    uint32_t lo = voice_get_mask(&s_race_d, 5, NV_PAVS_VOICE_PAR_STATE, 0x0000FFFFu);
    uint32_t hi = voice_get_mask(&s_race_d, 5, NV_PAVS_VOICE_PAR_STATE, 0xFFFF0000u);
    CHECK(lo == (FIELD_RACE_N & 0xFFFF) && hi == (FIELD_RACE_N & 0xFFFF),
          "a field write lost the other field's update: low %u, high %u, expected %u each",
          lo, hi, FIELD_RACE_N & 0xFFFF);
}

/* Two idle voices left listed (0xF2 then 0xF4, as DirectSound leaves a
 * stopped two-voice stream until its last voice's notice): the front end
 * traps on one per frame, and the ISR resumes it between frames. Each must
 * get its turn; starting from the list head every frame, 0xF4 never did. */
static void idle_traps_take_turns(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    static const uint16_t expect[4] = { 0xF2, 0xF4, 0xF2, 0xF4 };

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_SECTL] = NV_PAPU_SECTL_XCNTMODE_ON;
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
    d.regs[NV_PAPU_TVL2D] = 0xF2;
    d.regs[NV_PAPU_TVL3D] = 0xFFFF;
    d.regs[NV_PAPU_TVLMP] = 0xFFFF;
    d.vp.idle_trap_last = 0xFFFF;
    voice_set_mask(&d, 0xF2, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0xF4);
    voice_set_mask(&d, 0xF4, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0xFFFF);

    for (int f = 0; f < 4; f++) {
        mcpx_apu_vp_frame(&d, mixbins);
        CHECK((d.regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE)
                  == NV_PAPU_FECTL_FEMETHMODE_TRAPPED,
              "frame %d raised no idle-voice trap", f);
        CHECK(d.regs[NV_PAPU_FEDECPARAM] == expect[f],
              "frame %d trapped on voice 0x%X, expected 0x%X",
              f, d.regs[NV_PAPU_FEDECPARAM], expect[f]);
        d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;   /* the ISR resumes */
    }
}

/* Stream voice 1: 16-bit mono, persistent, lists A (page 0) and B (page 1)
 * of one 32-sample segment each. A segment's samples all hold its tag, so
 * the level tells which segment played. */
#define SSL_BASE 0x40000u
static void ssl_segment(unsigned page, unsigned slot, int16_t tag)
{
    uint32_t at = DATA_BASE + slot * 0x100u;
    uint32_t desc[2] = { at, NUM_SAMPLES_PER_FRAME
                             | (NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 16) };
    for (unsigned i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        memcpy(s_ram + at + i * 2, &tag, 2);
    memcpy(s_ram + SSL_BASE + page * 8, desc, sizeof(desc));
}

static float ssl_frame(MCPXAPUState *d)
{
    float samples[NUM_SAMPLES_PER_FRAME][2];
    memset(samples, 0, sizeof(samples));
    return voice_get_samples(d, 1, samples, NUM_SAMPLES_PER_FRAME) > 0
         ? samples[0][0] * 32768.0f : 0.0f;
}

static void ssl_set(MCPXAPUState *d, int list, unsigned base, unsigned count)
{
    d->regs[NV_PAPU_FECV] = 1;
    fe_method(d, list ? NV1BA0_PIO_SET_VOICE_SSL_B : NV1BA0_PIO_SET_VOICE_SSL_A,
              (base << 8) | count);
}

/* What DirectSound does when the packet after list B comes late: B plays
 * out with A empty, and the next packet goes in B, the list that finished.
 * The voice must go on to it through the empty A, and must not replay a
 * list it has played. */
static void ssl_empty_list_passes_on(void)
{
    static MCPXAPUState d;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.regs[NV_PAPU_VPSSLADDR] = SSL_BASE;
    set_voice_reg(1, NV_PAVS_VOICE_CFG_FMT,
                  NV_PAVS_VOICE_CFG_FMT_DATA_TYPE | NV_PAVS_VOICE_CFG_FMT_PERSIST
                  | (NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28)
                  | ((uint32_t)NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30));
    ssl_segment(0, 0, 100);
    ssl_segment(1, 1, 200);
    ssl_set(&d, 0, 0, 1);
    ssl_set(&d, 1, 1, 1);

    CHECK(ssl_frame(&d) == 100.0f, "list A did not play first");
    CHECK(ssl_frame(&d) == 200.0f, "list B did not play second");
    CHECK(ssl_frame(&d) == 0.0f, "a played list A was replayed");
    CHECK(ssl_frame(&d) == 0.0f, "a played list was replayed");

    ssl_segment(2, 2, 300);             /* the late packet, in list B */
    ssl_set(&d, 1, 2, 1);
    CHECK(ssl_frame(&d) == 300.0f, "the voice stayed on the empty list A");
    CHECK(ssl_frame(&d) == 0.0f, "the late packet was replayed");
}

/* While the front end is trapped, the hardware decodes no method: the
 * title's wait in the PIO FIFO and run, in order, once the ISR resumes it.
 * Run at once, they raced the ISR's unlinking of the trapped voice (JSRF lost
 * a VOICE_ON's voice that way, and with it its level music). */
static void fe_methods_wait_while_trapped(void)
{
    static MCPXAPUState d;

    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;

    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 3, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 3, "a method did not run on a running front end");

    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 5, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_ANTECEDENT_VOICE, 6, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 7, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 3 && d.regs[NV_PAPU_FEAV] == 0,
          "a method ran while the front end was trapped (FECV %u, FEAV %u)",
          d.regs[NV_PAPU_FECV], d.regs[NV_PAPU_FEAV]);

    /* A FECTL write that leaves it trapped runs nothing. */
    mcpx_apu_fe_resumed(&d);
    CHECK(d.regs[NV_PAPU_FECV] == 3, "the queue ran while still trapped");

    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;   /* the ISR resumes */
    mcpx_apu_fe_resumed(&d);
    CHECK(d.regs[NV_PAPU_FECV] == 7 && d.regs[NV_PAPU_FEAV] == 6,
          "the queued methods did not run in order on resume (FECV %u, FEAV %u)",
          d.regs[NV_PAPU_FECV], d.regs[NV_PAPU_FEAV]);

    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 9, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 9, "a method after the resume did not run at once");

    /* The ISR's FECTL write stores "running" before mcpx_apu_fe_resumed
     * takes the lock. A method from another thread in between must not run
     * ahead of the ones still queued: it drains them first. */
    d.regs[NV_PAPU_FEAV] = 0;
    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 11, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_ANTECEDENT_VOICE, 12, 4);
    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;   /* resumed, not yet drained */
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 13, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 13 && d.regs[NV_PAPU_FEAV] == 12,
          "a method between the resume and the drain ran ahead of the queue"
          " (FECV %u, FEAV %u)", d.regs[NV_PAPU_FECV], d.regs[NV_PAPU_FEAV]);
    mcpx_apu_fe_resumed(&d);                              /* the late drain */
    CHECK(d.regs[NV_PAPU_FECV] == 13,
          "the late drain replayed methods already run (FECV %u)",
          d.regs[NV_PAPU_FECV]);
}

static uint16_t link_of(MCPXAPUState *d, uint16_t v)
{
    return (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                    NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
}

static void link_to(MCPXAPUState *d, uint16_t v, uint16_t next)
{
    voice_set_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, next);
}

/* 2D list 0x13 -> 0x17 -> 0x17 (the ISR linked 0x17 to itself to take it out, but
 * 0x13 still points at it), then the 3D list's idle 0x20. 0x13 trapped last. The walk
 * of the 2D list ends at 0x17, idle or active, and counts it; the trap goes to 0x20,
 * not to 0x17 (JSRF's DirectSound waited on 0x20 for good); the title's list stays. */
static void self_linked_voice_ends_the_walk(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];

    for (int active = 0; active < 2; active++) {
        unsigned before = s_self_linked;

        memset(s_ram, 0, RAM_SIZE);
        memset(&d, 0, sizeof(d));
        d.regs[NV_PAPU_SECTL] = NV_PAPU_SECTL_XCNTMODE_ON;
        d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
        d.regs[NV_PAPU_VPSGEADDR] = SGE_BASE;
        d.regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
        d.regs[NV_PAPU_TVL2D] = 0x13;
        d.regs[NV_PAPU_TVL3D] = 0x20;
        d.regs[NV_PAPU_TVLMP] = 0xFFFF;
        d.vp.idle_trap_last = 0x13;
        link_to(&d, 0x13, 0x17);
        link_to(&d, 0x17, 0x17);
        link_to(&d, 0x20, 0xFFFF);
        if (active) {                   /* paused: nothing to play */
            voice_set_mask(&d, 0x17, NV_PAVS_VOICE_PAR_STATE,
                           NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 1);
            voice_set_mask(&d, 0x17, NV_PAVS_VOICE_PAR_STATE,
                           NV_PAVS_VOICE_PAR_STATE_PAUSED, 1);
        }

        mcpx_apu_vp_frame(&d, mixbins);
        CHECK(s_self_linked == before + 1, "counted %u times (active %d)",
              s_self_linked - before, active);
        CHECK(fe_trapped(&d) && d.regs[NV_PAPU_FEDECPARAM] == 0x20,
              "trapped on voice 0x%X, expected 0x20 (active %d)",
              d.regs[NV_PAPU_FEDECPARAM], active);
        CHECK(d.regs[NV_PAPU_TVL2D] == 0x13 && link_of(&d, 0x13) == 0x17
                  && link_of(&d, 0x17) == 0x17, "the title's list was changed (active %d)", active);
    }
}

/* The title takes 0x17 out as the walk, which has read the link to it, gets there. */
static void take_out_0x17(MCPXAPUState *d, int window, uint16_t v)
{
    if (window != RACE_W_WALK || v != 0x17 || link_of(d, 0x17) == 0x17)
        return;
    if (d->regs[NV_PAPU_TVL2D] == 0x17)
        d->regs[NV_PAPU_TVL2D] = 0x20;
    else
        link_to(d, 0x13, 0x20);
    link_to(d, 0x17, 0x17);
}

/* 2D list 0x13 -> 0x17 -> 0x20, then 0x17 -> 0x20. The voices behind one that is taken
 * out during the walk stay listed, and are walked in the same frame. */
static void voice_taken_out_during_the_walk_loses_none(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    int at_top;

    for (at_top = 0; at_top < 2; at_top++) {
        memset(s_ram, 0, RAM_SIZE);
        memset(&d, 0, sizeof(d));
        d.regs[NV_PAPU_SECTL] = NV_PAPU_SECTL_XCNTMODE_ON;
        d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
        d.regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
        d.regs[NV_PAPU_TVL2D] = at_top ? 0x17 : 0x13;
        d.regs[NV_PAPU_TVL3D] = 0xFFFF;
        d.regs[NV_PAPU_TVLMP] = 0xFFFF;
        d.vp.idle_trap_last = at_top ? 0xFFFF : 0x13;
        link_to(&d, 0x13, 0x17);
        link_to(&d, 0x17, 0x20);
        link_to(&d, 0x20, 0xFFFF);

        s_race_hook = take_out_0x17;
        mcpx_apu_vp_frame(&d, mixbins);
        s_race_hook = NULL;
        CHECK((at_top ? d.regs[NV_PAPU_TVL2D] : link_of(&d, 0x13)) == 0x20,
              "0x20 fell off the list (0x17 at its top: %d)", at_top);
        CHECK(d.regs[NV_PAPU_FEDECPARAM] == 0x20,
              "trapped on voice 0x%X, expected 0x20", d.regs[NV_PAPU_FEDECPARAM]);
    }
}

/* PIO_FREE counts the methods that wait behind a trap: 4 bytes each of the 0x80. */
static void pio_free_counts_waiting_methods(void)
{
    static MCPXAPUState d;
    int i;

    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    CHECK(mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4) == 0x80, "a running front end is not empty");

    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    for (i = 1; i <= 40; i++) {
        unsigned want = i < 32 ? 0x80 - 4 * i : 0, got;
        mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 5, 4);
        got = (unsigned)mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4);
        CHECK(got == want, "PIO_FREE 0x%X with %d methods waiting, expected 0x%X", got, i, want);
    }
    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
    mcpx_apu_fe_resumed(&d);
    CHECK(mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4) == 0x80, "not empty after the resume");
}

/* A method the model does not know is logged the first time only. */
static void unknown_methods_are_logged_once(void)
{
    static MCPXAPUState d;
    unsigned before = s_fe_unknown;

    memset(&d, 0, sizeof(d));
    mcpx_apu_vp_write(&d, 0x1F8, 1, 4);
    mcpx_apu_vp_write(&d, 0x1F8, 2, 4);
    mcpx_apu_vp_write(&d, 0x1FC, 1, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 1, 4);
    CHECK(s_fe_unknown == before + 2, "%u unknown methods logged, expected 2",
          s_fe_unknown - before);
}

/* DirectSound sends every new voice its oscillators, off; only a depth counts. */
static void only_an_oscillator_with_a_depth_is_logged(void)
{
    static MCPXAPUState d;
    unsigned uses = s_lfo_uses, unknown = s_fe_unknown;

    memset(&d, 0, sizeof(d));
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 5, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_VOICE_CFG_LFO, 0x12340000, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_VOICE_LFO_MOD, 0, 4);
    CHECK(s_lfo_uses == uses, "an oscillator with no depth was logged");
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_VOICE_LFO_MOD, 0x10, 4);
    CHECK(s_lfo_uses == uses + 1, "%u uses, expected 1", s_lfo_uses - uses);
    CHECK(s_fe_unknown == unknown, "the oscillator's methods count as unknown");
}

/* The title starts 0x13 at the top of 2D list 0x17 -> 0x20 while the front end is
 * trapped on the idle 0x17. DirectSound takes no voice out until PIO_FREE says the
 * start has run; taken out sooner, 0x17 is what 0x13 gets linked to, and 0x20 is lost. */
static void voice_started_behind_a_trap_loses_none(void)
{
    static MCPXAPUState d;
    int pass;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.regs[NV_PAPU_TVL2D] = 0x17;
    d.regs[NV_PAPU_TVL3D] = 0xFFFF;
    d.regs[NV_PAPU_TVLMP] = 0xFFFF;
    link_to(&d, 0x17, 0x20);
    link_to(&d, 0x20, 0xFFFF);

    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_ANTECEDENT_VOICE, 0x1FFFF, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_VOICE_ON, 0x13, 4);
    for (pass = 0; pass < 2; pass++) {              /* the interrupt routine, twice */
        if (mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4) == 0x80 && link_of(&d, 0x17) != 0x17) {
            link_to(&d, 0x13, 0x20);
            link_to(&d, 0x17, 0x17);
        }
        d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
        mcpx_apu_fe_resumed(&d);
    }
    CHECK(d.regs[NV_PAPU_TVL2D] == 0x13, "0x13 is not at the list's top");
    CHECK(link_of(&d, 0x13) == 0x20, "0x13 links to 0x%X: 0x20 fell off the list",
          link_of(&d, 0x13));
}

/* 2D list 0x13 -> 0x17 -> 0x20, all idle, with the idle trap on. */
static void three_idle_voices(MCPXAPUState *d)
{
    memset(s_ram, 0, RAM_SIZE);
    memset(d, 0, sizeof(*d));
    d->regs[NV_PAPU_SECTL] = NV_PAPU_SECTL_XCNTMODE_ON;
    d->regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d->regs[NV_PAPU_FENADDR] = NOTIFIER_BASE;
    d->regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
    d->regs[NV_PAPU_TVL2D] = 0x13;
    d->regs[NV_PAPU_TVL3D] = 0xFFFF;
    d->regs[NV_PAPU_TVLMP] = 0xFFFF;
    d->vp.idle_trap_last = 0xFFFF;
    link_to(d, 0x13, 0x17);
    link_to(d, 0x17, 0x20);
    link_to(d, 0x20, 0xFFFF);
}

static unsigned s_walked;

static void count_walked(MCPXAPUState *d, int window, uint16_t v)
{
    (void)d; (void)v;
    s_walked += window == RACE_W_WALK;
}

/* A pause switches the sequencer off (SECTL's XCNTMODE, as on a console): the lists
 * are not walked and trap on nothing, until a resume or SECTL switches it on. A pause
 * sent behind a trap holds from the next frame on. */
static void paused_lists_are_not_walked(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];

    three_idle_voices(&d);
    d.regs[NV_PAPU_SECTL] |= 7;
    s_walked = 0;
    s_race_hook = count_walked;

    mcpx_apu_vp_write(&d, NV1BA0_PIO_LIST_PROCESSING, 0, 4);
    CHECK(!mcpx_apu_vp_frame(&d, mixbins) && s_walked == 0, "a paused list was walked");
    CHECK(!fe_trapped(&d), "a paused list trapped");
    CHECK(d.regs[NV_PAPU_SECTL] == 7, "SECTL %08X under a pause, expected 7",
          d.regs[NV_PAPU_SECTL]);

    mcpx_apu_vp_write(&d, NV1BA0_PIO_LIST_PROCESSING, 1, 4);
    CHECK(mcpx_apu_vp_frame(&d, mixbins) && s_walked == 3, "a resumed list was not walked");
    CHECK(fe_trapped(&d), "a resumed list did not trap");

    mcpx_apu_vp_write(&d, NV1BA0_PIO_LIST_PROCESSING, 0, 4);
    CHECK(mcpx_apu_seq_on(&d), "the pause ran while trapped");
    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;   /* resumed, not yet drained */
    CHECK(!mcpx_apu_vp_frame(&d, mixbins) && s_walked == 3,
          "the list was walked ahead of the pause behind the trap");

    mcpx_apu_vp_write(&d, NV1BA0_PIO_LIST_PROCESSING, 0, 4);   /* twice: no count */
    d.regs[NV_PAPU_SECTL] |= NV_PAPU_SECTL_XCNTMODE_ON;
    CHECK(mcpx_apu_vp_frame(&d, mixbins) && s_walked == 6,
          "a pause outlived the sequencer's start");
    s_race_hook = NULL;
}

static HANDLE s_pause_start, s_pause_done;
static bool s_done_during_walk;
static uint8_t s_status_during_walk;

#define SYNC_STATUS s_ram[NOTIFIER_BASE + 15]

static DWORD WINAPI pause_lists(LPVOID arg)
{
    MCPXAPUState *d = (MCPXAPUState *)arg;

    WaitForSingleObject(s_pause_start, INFINITE);
    mcpx_apu_vp_write(d, NV1BA0_PIO_LIST_PROCESSING, 0, 4);
    SYNC_STATUS = NV1BA0_NOTIFICATION_STATUS_IN_PROGRESS;
    mcpx_apu_vp_write(d, NV1BA0_PIO_SYNC, NV1BA0_PIO_SYNC_NOTIFY, 4);
    SetEvent(s_pause_done);
    return 0;
}

/* At the second voice the title pauses, and the walk stays there for 50 ms after. */
static void pause_at_0x17(MCPXAPUState *d, int window, uint16_t v)
{
    if (window != RACE_W_WALK || v != 0x17)
        return;
    SetEvent(s_pause_start);
    while (mcpx_apu_seq_on(d))
        SwitchToThread();
    s_done_during_walk = WaitForSingleObject(s_pause_done, 50) == WAIT_OBJECT_0;
    s_status_during_walk = SYNC_STATUS;
}

/* The title's pause does not return while a walk is under way, and that walk, which
 * it waits for, does end and traps on nothing. */
static void a_pause_waits_for_the_walk(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    HANDLE t;

    three_idle_voices(&d);
    s_pause_start = CreateEvent(NULL, TRUE, FALSE, NULL);
    s_pause_done = CreateEvent(NULL, TRUE, FALSE, NULL);
    t = CreateThread(NULL, 0, pause_lists, &d, 0, NULL);
    s_race_hook = pause_at_0x17;
    mcpx_apu_vp_frame(&d, mixbins);
    s_race_hook = NULL;
    CHECK(!s_done_during_walk, "the pause was over with the walk still in the lists");
    CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0, "the pause never returned");
    CHECK(!fe_trapped(&d), "the walk trapped after the pause");
    CHECK(s_status_during_walk != NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS,
          "the sync was done with the walk still in the lists");
    CHECK(SYNC_STATUS == NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS, "the sync was never done");
    CloseHandle(t);
    CloseHandle(s_pause_start);
    CloseHandle(s_pause_done);
}

/* A sync behind a trap is done when the methods before it have run, and raises no
 * interrupt. */
static void a_sync_waits_behind_a_trap(void)
{
    static MCPXAPUState d;

    three_idle_voices(&d);
    SYNC_STATUS = NV1BA0_NOTIFICATION_STATUS_IN_PROGRESS;
    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_LIST_PROCESSING, 0, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SYNC, NV1BA0_PIO_SYNC_NOTIFY, 4);
    CHECK(SYNC_STATUS == NV1BA0_NOTIFICATION_STATUS_IN_PROGRESS, "the sync ran while trapped");
    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
    mcpx_apu_fe_resumed(&d);
    CHECK(SYNC_STATUS == NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS && !mcpx_apu_seq_on(&d),
          "the sync was not done after the resume");
    CHECK(!d.set_irq && !d.regs[NV_PAPU_ISTS], "the sync raised an interrupt");
}

/* The race counters (apu_state.h). s_race_hook runs the other thread's part
 * inside each window, so one thread shows what two do by chance. Each check
 * also records the damage, which a fix will turn round. */
static MCPXAPUState s_rc_d;
static float s_rc_bins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
static int s_rc_window;         /* the window to act in, once */

static void rc_reset(int window)
{
    memset(s_ram, 0, RAM_SIZE);
    memset(&s_rc_d, 0, sizeof(s_rc_d));
    s_rc_d.regs[NV_PAPU_SECTL] = NV_PAPU_SECTL_XCNTMODE_ON;
    memset((void *)apu_race, 0, sizeof(apu_race));
    qemu_cond_init(&s_rc_d.cond);
    s_rc_d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    s_rc_d.regs[NV_PAPU_TVL2D] = 0xFFFF;
    s_rc_d.regs[NV_PAPU_TVL3D] = 0xFFFF;
    s_rc_d.regs[NV_PAPU_TVLMP] = 0xFFFF;
    s_rc_d.vp.idle_trap_last = 0xFFFF;
    s_rc_window = window;
}

static void rc_hook(MCPXAPUState *d, int window, uint16_t v)
{
    if (window != s_rc_window)
        return;
    s_rc_window = -1;
    switch (window) {
    case RACE_W_ON:     /* the frame thread walks the lists */
        mcpx_apu_vp_frame(d, s_rc_bins);
        break;
    case RACE_W_CBO:    /* the title seeks */
        fe_method(d, NV1BA0_PIO_SET_CURRENT_VOICE, v);
        fe_method(d, NV1BA0_PIO_SET_VOICE_BUF_CBO, 640);
        break;
    case RACE_W_ENV:    /* the title releases */
        fe_method(d, NV1BA0_PIO_VOICE_RELEASE, v);
        break;
    }
}

static float rc_step_amplitude(MCPXAPUState *d, uint16_t v)
{
    return voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA,
        NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE,
        NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL,
        NV_PAVS_VOICE_CUR_ECNT_EACOUNT, NV_PAVS_VOICE_PAR_STATE_EACUR);
}

static LONG rc_total(void)
{
    LONG sum = 0;
    for (int k = 0; k < APU_RACE_KINDS; k++)
        sum += apu_race[k];
    return sum;
}

static void race_counters_see_each_race(void)
{
    MCPXAPUState *d = &s_rc_d;
    float samples[NUM_SAMPLES_PER_FRAME][2];
    const uint32_t sustain = (uint32_t)NV_PAVS_VOICE_PAR_STATE_EFCUR_SUSTAIN << 28;

    s_race_hook = rc_hook;

    /* Nothing interleaved: a frame, a fetch and an envelope step count nothing. */
    rc_reset(-1);
    d->regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
    fe_method(d, NV1BA0_PIO_SET_ANTECEDENT_VOICE,
              (NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_2D_TOP << 16) | 0xFFFF);
    fe_method(d, NV1BA0_PIO_VOICE_ON, 7);
    set_voice_reg(5, NV_PAVS_VOICE_PAR_STATE,
                  NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE | sustain);
    rc_step_amplitude(d, 5);
    mcpx_apu_vp_frame(d, s_rc_bins);
    CHECK(rc_total() == 0, "%ld race(s) counted with nothing interleaved",
          (long)rc_total());

    /* A method for a voice the frame thread holds. */
    rc_reset(-1);
    d->vp.voice_spin[9] = 1;
    fe_method(d, NV1BA0_PIO_VOICE_PAUSE, 9 | NV1BA0_PIO_VOICE_PAUSE_ACTION);
    CHECK(apu_race[APU_RACE_BUSY] == 1 && rc_total() == 1,
          "a method on a voice in its frame: busy %ld of %ld",
          (long)apu_race[APU_RACE_BUSY], (long)rc_total());

    /* The walk passes a voice VOICE_ON has listed and not yet made active. */
    rc_reset(RACE_W_ON);
    d->regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
    fe_method(d, NV1BA0_PIO_SET_ANTECEDENT_VOICE,
              (NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_2D_TOP << 16) | 0xFFFF);
    fe_method(d, NV1BA0_PIO_VOICE_ON, 7);
    CHECK(apu_race[APU_RACE_IDLE_ON] == 1, "idle trap on a starting voice: %ld",
          (long)apu_race[APU_RACE_IDLE_ON]);
    CHECK(!(d->regs[NV_PAPU_ISTS] & NV_PAPU_ISTS_FETINTSTS)
          && d->vp.idle_trap_last == 0xFFFF
          && voice_get_mask(d, 7, NV_PAVS_VOICE_PAR_STATE,
                            NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE),
          "voice 7 is active and must not be trapped as idle");
    /* The next frame walks it as the active voice it is. */
    mcpx_apu_vp_frame(d, s_rc_bins);
    CHECK(!(d->regs[NV_PAPU_ISTS] & NV_PAPU_ISTS_FETINTSTS)
          && apu_race[APU_RACE_IDLE_ON] == 1,
          "the next frame should neither trap voice 7 nor count again");

    /* The title seeks while the frame thread fetches the voice's samples. */
    setup_adpcm_voice(d, 1);
    memset((void *)apu_race, 0, sizeof(apu_race));
    s_rc_window = RACE_W_CBO;
    voice_get_samples(d, 0, samples, NUM_SAMPLES_PER_FRAME);
    CHECK(apu_race[APU_RACE_CBO] == 1, "a seek during the fetch: %ld",
          (long)apu_race[APU_RACE_CBO]);
    CHECK(voice_get_mask(d, 0, NV_PAVS_VOICE_PAR_OFFSET,
                         NV_PAVS_VOICE_PAR_OFFSET_CBO) == NUM_SAMPLES_PER_FRAME,
          "the damage: the seek to 640 should be lost");

    /* The title releases a sustaining voice inside its envelope step. */
    rc_reset(RACE_W_ENV);
    set_voice_reg(5, NV_PAVS_VOICE_PAR_STATE,
                  NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE | sustain);
    set_voice_reg(5, NV_PAVS_VOICE_TAR_LFO_ENV, 0xFFFFFFFFu);  /* release rate */
    rc_step_amplitude(d, 5);
    CHECK(apu_race[APU_RACE_ENV_COUNT] == 1, "a release during the step: %ld",
          (long)apu_race[APU_RACE_ENV_COUNT]);
    CHECK(voice_get_mask(d, 5, NV_PAVS_VOICE_PAR_STATE,
                         NV_PAVS_VOICE_PAR_STATE_EACUR)
              == NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE
          && voice_get_mask(d, 5, NV_PAVS_VOICE_CUR_ECNT,
                            NV_PAVS_VOICE_CUR_ECNT_EACOUNT) == 0,
          "the damage: the release's count should be wiped");

    s_race_hook = NULL;
    memset((void *)apu_race, 0, sizeof(apu_race));
}

/* An impulse of 30000 through the voice low-pass at q 0x4000, against the
 * console's output words (24-bit, a sample's int16 lands << 8). fc 0 makes
 * the high-pass term saturate from the second sample. */
static void filter_matches_console(void)
{
    static const struct { int16_t fc; int32_t words[12]; } ref[] = {
        { -2048, { 3839180, 4401970, 2565290, 95534, -1548881, -1837694,
                   -1105756, -79810, 623345, 766318, 475671, 49988 } },
        { 0,     { 7679766, 6971180, -354085, -3662699, -1654444, 1004092,
                   1329320, 162658, -583335, -373020, 105148, 239091 } },
    };
    for (size_t r = 0; r < sizeof(ref) / sizeof(ref[0]); r++) {
        sv_filter sv;
        memset(&sv, 0, sizeof(sv));
        setup_svf(&sv, clampf(powf(2, ref[r].fc / 4096.0f), 0.003906f, 1.0f),
                  0x4000 / (1.0f * 0x8000), F_LP);
        for (int i = 0; i < 12; i++) {
            float y = run_svf(&sv, i == 0 ? 30000 / 32768.0f : 0.0f) * 8388608.0f;
            /* f differs from 2^(fc/4096) by up to 1e-4 on the console. */
            if (fabsf(y - (float)ref[r].words[i]) > 8388.0f) {
                CHECK(0, "fc %d sample %d is %.0f words, the console's %d",
                      ref[r].fc, i, y, ref[r].words[i]);
                break;
            }
        }
    }
}

/* Amplitude decay at rate 32 towards sustain 0: the console's level is
 * 255 exp(-t / 64) t frames in, so e^-1 of full at frame 64. */
static void decay_matches_console(void)
{
    static MCPXAPUState d;
    const uint16_t v = 100;
    float level = 0.0f;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    set_voice_reg(v, NV_PAVS_VOICE_CFG_ENVA, 32);             /* decay 32, sustain 0 */
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE,
                  NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE |
                  (NV_PAVS_VOICE_PAR_STATE_EFCUR_DECAY << 28));
    set_voice_reg(v, NV_PAVS_VOICE_CUR_ECNT, 32 * 16);
    for (int t = 0; t <= 64; t++)
        level = voice_step_envelope(
            &d, v, NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA,
            NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE,
            NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL,
            NV_PAVS_VOICE_CUR_ECNT_EACOUNT, NV_PAVS_VOICE_PAR_STATE_EACUR);
    CHECK(fabsf(level - expf(-1.0f)) < 0.002f,
          "decay level at frame 64 is %f, the console's %f", level, expf(-1.0f));
}

/* A release falls from the held level as exp(-t / (2 rate)), t in frames
 * since VOICE_RELEASE, and ends rate x 16 + 1 frames in (fe v3: tau / rate
 * 1.98-2.00 at held levels 0xFF, 0x80, 0x40; idle 257 frames after a rate-16
 * release). */
static void release_matches_console(void)
{
    static MCPXAPUState d;
    const uint16_t v = 100;
    float level = 0.0f;
    int frames = 0;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    set_voice_reg(v, NV_PAVS_VOICE_TAR_LFO_ENV, 16);         /* release 16 */
    set_voice_reg(v, NV_PAVS_VOICE_PAR_OFFSET, 0x80u << 24); /* held at 0x80 */
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE,
                  NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE |
                  (NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE << 28));
    set_voice_reg(v, NV_PAVS_VOICE_CUR_ECNT, 16 * 16);
    for (int t = 0; t <= 32; t++)
        level = voice_step_envelope(
            &d, v, NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA,
            NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE,
            NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL,
            NV_PAVS_VOICE_CUR_ECNT_EACOUNT, NV_PAVS_VOICE_PAR_STATE_EACUR);
    CHECK(fabsf(level - 128.0f / 255.0f * expf(-1.0f)) < 0.002f,
          "release level at frame 32 is %f, the console's %f", level,
          128.0f / 255.0f * expf(-1.0f));
    frames = 33;
    while (voice_get_mask(&d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_EACUR) ==
               NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE && frames < 1000) {
        voice_step_envelope(
            &d, v, NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA,
            NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE,
            NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL,
            NV_PAVS_VOICE_CUR_ECNT_EACOUNT, NV_PAVS_VOICE_PAR_STATE_EACUR);
        frames++;
    }
    CHECK(frames == 16 * 16 + 1, "release ended after %d frames, the console's %d",
          frames, 16 * 16 + 1);
}

/* The console's kernel halfway between two samples weighs nodes -3..4 as
 * -5, 49, -245, 1225, 1225, -245, 49, -5 over 2048 (vp v6). A new voice's
 * impulse played at half speed comes out as those weights, in that order
 * backwards, between the impulse's own sample and silence. */
static void resampler_matches_console(void)
{
    static const float half[8] = { -5, 49, -245, 1225, 1225, -245, 49, -5 };
    float w[8], hist[8][2], pos, src[16][2], out[16][2];
    int n;

    lagrange8_weights(0.5f, w);
    for (int k = 0; k < 8; k++)
        CHECK(fabsf(w[k] - half[k] / 2048.0f) < 1e-6f,
              "halfway weight of node %d is %f, the console's %f", k - 3, w[k],
              half[k] / 2048.0f);

    memset(hist, 0, sizeof(hist));
    memset(src, 0, sizeof(src));
    pos = 5.0f;                         /* a new voice, as voice_resample starts one */
    src[0][0] = src[0][1] = 1.0f;
    /* 9 outputs at step 0.5 take in the 5 pending samples and 4 more, as
     * voice_resample's count floor(5 + 8 * 0.5) says. */
    n = lagrange8_run(hist, &pos, (const float (*)[2])src, 9, out, 9, 0.5f);
    CHECK(n == 9, "%d outputs from 9 samples, expected 9", n);
    for (int i = 0; i < n; i++) {
        float expect = (i & 1) ? half[3 - i / 2] / 2048.0f : (i == 0 ? 1.0f : 0.0f);
        CHECK(fabsf(out[i][0] - expect) < 1e-6f && out[i][1] == out[i][0],
              "output %d is %f, expected %f", i, out[i][0], expect);
    }
    CHECK(pos == 0.5f, "position %f after the run, expected 0.5 pending", pos);
    for (int k = 0; k < 8; k++)
        CHECK(hist[k][0] == 0.0f, "the impulse is still in the history, node %d", k - 3);
    n = lagrange8_run(hist, &pos, (const float (*)[2])src, 0, out, 2, 0.5f);
    CHECK(n == 1, "%d outputs with the source run out, expected 1", n);
}

/* Pitch doubles per 4096 up to the console's ceiling of 3.8125 source
 * samples per output; above it the voice stays there. */
static void pitch_stops_at_console_ceiling(void)
{
    CHECK(fabsf(voice_pitch_rate(4096.0f) - 0.5f) < 1e-6f,
          "pitch 4096 rate %f, expected 0.5", voice_pitch_rate(4096.0f));
    CHECK(fabsf(voice_pitch_rate(-4096.0f) - 2.0f) < 1e-5f,
          "pitch -4096 rate %f, expected 2", voice_pitch_rate(-4096.0f));
    CHECK(fabsf(voice_pitch_rate(32767.0f) - 1.0f / 3.8125f) < 1e-6f,
          "pitch 32767 rate %f, expected the ceiling's %f",
          voice_pitch_rate(32767.0f), 1.0f / 3.8125f);
}

int main(void)
{
    s_ram = (uint8_t *)calloc(1, RAM_SIZE);
    if (!s_ram) return 2;

    voice_lock_waits_only_for_its_voice();
    adpcm_wide_block_decodes();
    adpcm_whole_field_fits();
    gain_ramps_across_a_frame();
    mono_hrtf_keeps_binaural_channels();
    hrtf_voice_without_filter_uses_its_own_bins();
    hrir_taps_match_console();
    hrtf_filter_matches_console();
    mixbins_saturate_after_each_voice();
    voice_fields_survive_concurrent_writes();
    idle_traps_take_turns();
    ssl_empty_list_passes_on();
    fe_methods_wait_while_trapped();
    self_linked_voice_ends_the_walk();
    voice_taken_out_during_the_walk_loses_none();
    pio_free_counts_waiting_methods();
    voice_started_behind_a_trap_loses_none();
    unknown_methods_are_logged_once();
    only_an_oscillator_with_a_depth_is_logged();
    paused_lists_are_not_walked();
    a_pause_waits_for_the_walk();
    a_sync_waits_behind_a_trap();
    race_counters_see_each_race();
    filter_matches_console();
    decay_matches_console();
    release_matches_console();
    resampler_matches_console();
    pitch_stops_at_console_ceiling();

    free(s_ram);
    if (s_failures) {
        fprintf(stderr, "%d check(s) failed\n", s_failures);
        return 1;
    }
    puts("PASS: every ADPCM block count the descriptor can name decodes, "
         "VOICE_LOCK waits only for its own voice, and volume "
         "changes ramp across a frame; mono HRTF keeps both output channels; "
         "HRTF taps, delay and levels are the console's; "
         "voice fields survive concurrent writes; "
         "idle-voice traps take turns; "
         "a stream voice passes through an empty segment list; "
         "methods wait while the front end is trapped; "
         "a self-linked voice ends the walk, its list unchanged; "
         "one taken out during the walk loses none behind it; "
         "PIO_FREE counts the methods that wait; "
         "a voice started behind a trap loses none; "
         "an unknown method is logged once; "
         "a voice's oscillator is logged when it has a depth; "
         "paused lists are not walked; a pause waits for the walk; "
         "a sync is done after both; "
         "the race counters see each open race; "
         "the voice filter, decay, release, resampler and pitch ceiling match the "
         "console.");
    return 0;
}
