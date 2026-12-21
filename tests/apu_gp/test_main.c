/* The GP effects runtime, driven as DirectSound drives the GP:
 * - the effects code and state go into GP scratch (the pages GPSADDR's
 *   table maps), the command block at $800, then the doorbell at $810;
 * - the APU frame thread's doorbell poll loads them, and each frame runs
 *   the chain on the mixbins.
 * The chain is the test's own program (test_chain.c), registered by its
 * constructor; its outputs must equal the interpreter's (test_expect.h).
 *
 * A small zeroed buffer stands in for RAM: with no heap, no image and no
 * contiguous allocation above page 0, mcpx_apu_phys resolves a low physical
 * address to g_apu_ram_ptr + address. */
#include "apu_state.h"
#include "apu_shim.h"
#include "apu_gp.h"
#include <windows.h>
#include "test_expect.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

#define FAKE_RAM   (256u << 10)
#define SGE_TABLE  0x00010000u
#define PAGES      0x00020000u   /* scratch page k at PAGES + k * 0x1000 */
#define NPAGES     16u
/* Page 12 (the delay line) has an unaligned entry, as DirectSound gives
 * the effects' delay lines: it is used as it is, not rounded down. */
#define ODD_PAGE   12u
#define ODD_ENTRY  0x000312A0u
#define STATE_AT   0x1000u       /* scratch: where the state is uploaded */

static uint8_t *ram;
static int failures;
static uint32_t *window;              /* the GP window at 0xFE830000 */
extern ptrdiff_t g_xbox_mem_offset;

static void check(int ok, const char *what)
{
    printf("  %-60s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static uint32_t *scratch(uint32_t sa)
{
    return (uint32_t *)(ram + *(uint32_t *)(ram + SGE_TABLE + 8 * (sa >> 12)) + (sa & 0xFFF));
}

static void doorbell(MCPXAPUState *d, uint32_t cmd, uint32_t state_words)
{
    uint32_t i;
    scratch(0x800)[0] = 0;                        /* state offset in X:$80 */
    scratch(0x800)[1] = sizeof test_code / 4;     /* code words */
    scratch(0x800)[2] = STATE_AT;
    scratch(0x800)[3] = state_words;
    scratch(0x800)[5] = 0;
    for (i = 0; i < sizeof test_code / 4; i++)
        scratch(0x818)[i] = test_code[i];         /* format 6: the low 24 bits */
    for (i = 0; i < state_words; i++)
        scratch(STATE_AT)[i] = test_state[i] | 0xAB000000u;   /* top byte ignored */
    scratch(0x800)[4] = cmd;
    mcpx_apu_dsp_ack_poll(d);
}

static uint32_t lcg_state = TEST_SEED;

static void fill(float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    int b, i;
    for (b = 0; b < NUM_MIXBINS; b++)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            uint32_t w;
            lcg_state = lcg_state * 1103515245u + 12345u;
            w = lcg_state >> 8 & 0xFFFFFFu;
            mixbins[b][i] = (float)sx24(w) / 8388608.0f;
        }
}

int main(void)
{
    MCPXAPUState *d = (MCPXAPUState *)calloc(1, sizeof(*d));
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME], before[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    uint32_t k;
    int f, b, i, ok;

    ram = (uint8_t *)calloc(1, FAKE_RAM);
    if (!d || !ram) { fprintf(stderr, "out of memory\n"); return 2; }
    setvbuf(stdout, NULL, _IONBF, 0);
    g_apu_ram_ptr = ram;
    d->ram_ptr = ram;
    /* Guest memory here is only the GP window at 0xFE830000. */
    window = (uint32_t *)VirtualAlloc(NULL, 0x8000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!window) { fprintf(stderr, "out of memory\n"); return 2; }
    g_xbox_mem_offset = (ptrdiff_t)((uintptr_t)window - 0xFE830000u);
    mcpx_apu_dsp_init(d);
    d->regs[NV_PAPU_GPSADDR] = SGE_TABLE;
    d->regs[NV_PAPU_GPSMAXSGE] = NPAGES - 1;
    for (k = 0; k < NPAGES; k++)
        *(uint32_t *)(ram + SGE_TABLE + 8 * k) = k == ODD_PAGE ? ODD_ENTRY : PAGES + k * 0x1000;

    fill(mixbins);
    memcpy(before, mixbins, sizeof mixbins);
    check(!apu_gp_frame(d, mixbins) && !memcmp(before, mixbins, sizeof mixbins),
          "no code loaded: the frame passes the mixbins through");

    doorbell(d, 3, sizeof test_state / 4);
    check(scratch(0x810)[0] == 0, "doorbell cleared after the command");
    check(apu_gp_current() && !strcmp(apu_gp_current()->name, "test"),
          "the uploaded code's hash picks the translated chain");
    ok = 1;
    for (k = 0; k < sizeof test_state / 4; k++)
        ok &= apu_gp_state()->x[0x80 + k] == test_state[k];
    check(ok, "state loaded to X:$80, low 24 bits of each word");
    /* The CPU's window, plain RAM at APU + $30000: DirectSound's
     * GetEffectData reads an effect's state back there (X:$80 at +$200). */
    ok = 1;
    for (k = 0; k < sizeof test_state / 4; k++)
        ok &= window[0x80 + k] == test_state[k];
    check(ok, "APU + $30200: the CPU reads the state back after the command");

    /* Frame by frame against the interpreter, from the same inputs. */
    lcg_state = TEST_SEED;
    ok = 1;
    for (f = 0; f < TEST_FRAMES; f++) {
        fill(mixbins);
        memcpy(before, mixbins, sizeof mixbins);
        if (!apu_gp_frame(d, mixbins)) { ok = 0; break; }
        if (f == 0) {
            /* Bin 6 went to the delay line at scratch $C100, format 2: the
             * sample in the top 24 bits of each word. */
            int fmt_ok = 1;
            for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
                fmt_ok &= scratch(0xC100)[i] ==
                          (uint32_t)(int32_t)(before[6][i] * 8388608.0f) << 8;
            check(fmt_ok, "delay line in scratch: format 2, sample << 8");
            check(*(uint32_t *)(ram + PAGES + ODD_PAGE * 0x1000 + 0x100) == 0,
                  "unaligned page entry: nothing written at the rounded-down address");
        }
        for (b = 0; b < NUM_MIXBINS; b++)
            for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                float want = b < 6 ? (float)sx24(test_out[f][b * 32 + i]) / 8388608.0f : 0.0f;
                if (mixbins[b][i] != want) {
                    if (ok)
                        printf("    frame %d bin %d sample %d: %.9f, interpreter %.9f\n",
                               f, b, i, mixbins[b][i], want);
                    ok = 0;
                }
            }
    }
    check(ok, "six frames: bins 0-5 equal the interpreter's, bins 6-31 zero");
    ok = 1;
    for (k = 0; k < 0x400; k++)
        ok &= window[0x1400 + k] == apu_gp_state()->x[0xC00 + k];
    for (k = 0; k < 0x800; k++)
        ok &= window[0x1800 + k] == apu_gp_state()->y[k];
    check(ok, "APU + $30000 after a frame: the mixbins at $1400, Y memory at +$6000");

    /* Mixbins 11-30 go to scratch $B000 after the chain. */
    ok = 1;
    for (k = 0; k < 0x280; k++)
        ok &= scratch(0xB000)[k] == apu_gp_state()->x[0xC00 + 11 * 32 + k];
    check(ok, "scratch $B000: mixbins 11-30 as the chain left them");

    /* The A/B switch: bypassed, the chain still runs but the mixbins pass
     * through, sends included; switched back, its output is heard again. */
    {
        int64_t ran = apu_gp_state()->icount;
        check(xbox_AudioEffects() == 1, "A/B switch: effects heard by default");
        xbox_AudioEffectsSet(0);
        fill(mixbins);
        memcpy(before, mixbins, sizeof mixbins);
        check(xbox_AudioEffects() == 0 && apu_gp_frame(d, mixbins)
              && !memcmp(before, mixbins, sizeof mixbins) && apu_gp_state()->icount > ran,
              "A/B switch off: the chain runs, the mixbins pass through");
        ok = 1;
        for (k = 0; k < 0x280; k++)
            ok &= scratch(0xB000)[k]
                  == ((uint32_t)(int32_t)(before[11 + k / 32][k % 32] * 8388608.0f) & 0xFFFFFF);
        check(ok, "A/B switch off: scratch $B000 gets mixbins 11-30 as they came in");
        /* The EP mixdown with the chain loaded: front, centre and back only,
         * so a send bin alone is silent. */
        memset(mixbins, 0, sizeof mixbins);
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            mixbins[6][i] = 0.5f;
        mcpx_apu_dsp_frame(d, mixbins);
        ok = 1;
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            ok &= !d->monitor.frame_buf[i][0] && !d->monitor.frame_buf[i][1];
        check(ok, "a chain loaded: the mixdown leaves send bin 6 out");
        /* 5.1: bins 0-5 one to one, the LFE too, a peak above full scale
         * kept; the stereo fold-down beside it leaves the LFE out. */
        {
            static const float v[6] = { 0.1f, -0.2f, 0.3f, 0.4f, -0.5f, 1.5f };
            memset(mixbins, 0, sizeof mixbins);
            for (k = 0; k < 6; k++)
                for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
                    mixbins[k][i] = v[k];
            mcpx_apu_dsp_frame(d, mixbins);
            ok = 1;
            for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
                for (k = 0; k < 6; k++)
                    ok &= d->monitor.surround_buf[i][k] == v[k];
            check(ok, "a chain loaded: 5.1 gets bins 0-5 as they are, peaks kept");
            ok = 1;
            for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
                ok &= d->monitor.frame_buf[i][0] == 0.1f + 0.70710678f * (0.3f - 0.5f)
                      && d->monitor.frame_buf[i][1] == -0.2f + 0.70710678f * (0.3f + 1.5f);
            check(ok, "a chain loaded: stereo is the fold-down, no LFE, peaks kept");
        }
        xbox_AudioEffectsSet(1);
        fill(mixbins);
        check(xbox_AudioEffects() == 1 && apu_gp_frame(d, mixbins),
              "A/B switch on: the chain's output again");
    }

    /* A state-only command keeps the chain and replaces the state. */
    doorbell(d, 2, 1);
    check(apu_gp_current() != NULL, "state-only command keeps the chain");

    /* The CPU's window on GP Y memory. */
    apu_gp_y_write(8, 0xAB123456u);
    check(apu_gp_state()->y[2] == 0x123456 && apu_gp_y_read(8) == 0x123456,
          "GP + $6000: CPU writes and reads Y memory (24 bits)");

    /* Code the runtime has no translation for. */
    scratch(0x818)[0] ^= 1;
    scratch(0x800)[4] = 1;
    mcpx_apu_dsp_ack_poll(d);
    check(apu_gp_current() == NULL, "unknown code: no chain");
    fill(mixbins);
    memcpy(before, mixbins, sizeof mixbins);
    check(!apu_gp_frame(d, mixbins) && !memcmp(before, mixbins, sizeof mixbins),
          "unknown code: the frame passes the mixbins through");

    /* GPRST resets the runtime on the next poll (the frame thread's). */
    doorbell(d, 3, sizeof test_state / 4);
    check(apu_gp_current() != NULL, "known code loaded again");

    /* The menu's DSP tab, for a chain whose one effect is described: the
     * mixbins its state header names, the words the game changed since the
     * first upload, and the levels. */
    {
        static const uint16_t places[] = { 0x80, sizeof test_state / 4 };
        static apu_gp_chain described;
        XboxAudioFx fx;
        float in_db[32], out_db[32];
        int64_t ago;

        described = *apu_gp_current();
        described.effects = 1;
        described.effect_state = places;
        apu_gp_register(&described, 1);
        doorbell(d, 3, sizeof test_state / 4);
        scratch(STATE_AT)[0] = 0x1540;            /* reads mixbin 10 */
        scratch(STATE_AT)[1] = 0x0CC0;            /* writes mixbin 6 */
        scratch(0x800)[0] = 5;                    /* to X:$85 */
        scratch(0x800)[3] = 2;
        scratch(0x800)[4] = 2;
        mcpx_apu_dsp_ack_poll(d);
        check(xbox_AudioFxCount() == 1 && xbox_AudioFxGet(0, &fx) && fx.at == 0x80
              && fx.delay_bytes == 0x123456 && fx.ins == 1 && fx.in[0] == 10
              && fx.outs == 1 && fx.out[0] == 6,
              "DSP tab: the effect's delay size and mixbins from its state");
        check(fx.changed == 2 && fx.updates == 2 && xbox_AudioFxUpdates(&ago) == 2 && ago >= 0,
              "DSP tab: two words changed since the first upload, two uploads");
        for (f = 0; f < 8; f++) {
            fill(mixbins);
            apu_gp_frame(d, mixbins);
        }
        xbox_AudioFxLevels(in_db, out_db);
        check(in_db[0] > -100.0f && in_db[0] < 0.0f && out_db[0] > -100.0f,
              "DSP tab: levels of bin 0 before and after the chain");

        /* The stereo output's meter: centre alone, both sides 3 dB lower. */
        xbox_AudioEffectsSet(0);
        for (f = 0; f < 15000; f++) {
            memset(mixbins, 0, sizeof mixbins);
            for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
                mixbins[2][i] = 0.5f;
            mcpx_apu_dsp_frame(d, mixbins);
        }
        xbox_AudioEffectsSet(1);
        check(xbox_AudioOutput(in_db) == 2 && fabsf(in_db[0] + 9.03f) < 0.05f
              && fabsf(in_db[1] + 9.03f) < 0.05f,
              "DSP tab: the stereo output's level, the centre folded at -3 dB");
    }
    mcpx_apu_dsp_gprst_write(0);
    mcpx_apu_dsp_ack_poll(d);
    check(apu_gp_current() == NULL, "GPRST holding the GP: the runtime starts over");

    printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    mcpx_apu_dsp_finalize(d);
    free(ram);
    free(d);
    return failures ? 1 : 0;
}
