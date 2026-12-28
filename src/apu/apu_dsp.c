/*
 * MCPX APU DSP (GP/EP) - Stub implementation
 *
 * The DSP Global Processor (GP) and Encode Processor (EP) handle effects
 * processing (reverb, chorus, etc.) and final output encoding. The full
 * DSP is ~3000 lines of DSP56300 emulation code.
 *
 * No DSP is emulated. The GP's effects run as C translated from the title's
 * effects image (apu_gp.c); the EP's stereo mixdown is done here in C.
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "apu_state.h"
#include "platform/bringup.h"
#include "platform/host_log.h"
#include "apu_xaudio2.h"
#include "apu_gp.h"
#include "fpconv.h"
#include "apu_mixcap.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ── DSP command doorbell acknowledgement ────────────────────────────────
 *
 * DirectSound does not stop at creating the device. It hands the audio DSP a
 * command block in guest RAM, writes a command word, and spins until the DSP
 * writes zero back. On real hardware the GP runs a DSP56300 program that does
 * that. Here the DSP is a passthrough stub, so the word never changes and the
 * title hangs inside DirectSound initialisation -- which on Wreckless gates the
 * entire engine, not just audio.
 *
 * RECOMP_APU_DSP_ACK=<addr>[,<addr>...] clears those guest dwords once per APU
 * frame, which is what "the command completed" looks like to the title.
 *
 * RECOMP_APU_DSP_ACK=auto, the default when the variable is unset, finds the
 * doorbell from what the title programs; "0" or "off" turns the ack off.
 * The XDK DSOUND GP program takes its commands through the first page of
 * the GP's scratch space: a 2 KB command FIFO, then a header whose dword at
 * +0x810 is the doorbell the host writes and the DSP program clears (the
 * DSOUND submit of every XDK title seen spins on <block>+0x810). The
 * scratch pages are what NV_PAPU_GPSADDR's scatter-gather table maps -- 8
 * bytes an entry, the physical page in the first dword, as xemu's apu.c
 * scratch_rw walks it -- so the doorbell is SGE[0] + 0x810 wherever the
 * contiguous allocator put the block. A fixed address moves with allocation
 * order (reserving physical page 0 moved one title's by a page); this does
 * not. Wreckless fits too: its doorbell 0x014F8810 is the first page of the
 * scratch its GPSADDR table (0x01504000) maps, not the table itself, which
 * is where the earlier note here looked.
 *
 * ponytail: this is a handshake acknowledgement, not a DSP. It says every
 * command succeeded instantly and computes nothing, so anything whose *result*
 * the title reads back will still be wrong. The real fix is DSP56300 emulation
 * in the GP/EP; this exists so audio init stops blocking everything behind it.
 */
#define APU_DSP_ACK_MAX 8
#define GP_DOORBELL_OFFSET 0x810u
static uint32_t s_dsp_ack[APU_DSP_ACK_MAX];
static int s_dsp_ack_count = -1;
static int s_dsp_ack_auto;                /* =auto: derive from GPSADDR */
static uint32_t s_dsp_ack_auto_page;      /* the page last reported */
static volatile int s_gp_in_reset;        /* last GPRST write held the GP */
static int s_gp_reset_pending;            /* the effects runtime to start over */

static void dsp_ack_init(void)
{
    const char *spec = getenv("RECOMP_APU_DSP_ACK");
    char buf[256], *p, *end;

    s_dsp_ack_count = 0;
    if (!spec || !*spec)
        spec = "auto";                    /* default: derive it */
    if (!strcmp(spec, "0") || !strcmp(spec, "off"))
        return;
    if (!strcmp(spec, "auto")) {
        s_dsp_ack_auto = 1;
        xbox_HostLog("[APU] DSP doorbell ack: auto (GP scratch page 0"
                     " + 0x%X, from GPSADDR)\n", GP_DOORBELL_OFFSET);
        return;
    }
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (p = buf; *p && s_dsp_ack_count < APU_DSP_ACK_MAX; ) {
        unsigned long v = strtoul(p, &end, 0);
        if (end == p)
            break;
        if (v)
            s_dsp_ack[s_dsp_ack_count++] = (uint32_t)v;
        p = (*end == ',') ? end + 1 : end;
    }
    if (s_dsp_ack_count)
        xbox_HostLog("[APU] DSP doorbell ack: %d address(es), first 0x%08X\n",
                     s_dsp_ack_count, s_dsp_ack[0]);
}

/* GPRST (GP region + 0xFFFC): the GP runs only with both reset bits set, as
 * in xemu's gp_write. Nothing else models the GP, so this is kept for the
 * =auto ack alone. Before the first write the GP counts as running: a title
 * that never touches GPRST keeps its ack. */
void mcpx_apu_dsp_gprst_write(uint32_t val)
{
    const uint32_t run = NV_PAPU_GPRST_GPRST | NV_PAPU_GPRST_GPDSPRST;
    int held = (val & run) != run;

    if (held != s_gp_in_reset && s_dsp_ack_auto)
        xbox_HostLog("[APU] GPRST 0x%X: GP %s; DSP doorbell ack %s\n",
                     val, held ? "held in reset" : "running",
                     held ? "paused" : "resumed");
    /* The effects runtime starts over, on the frame thread that runs it. */
    if (held && !s_gp_in_reset)
        qatomic_set(&s_gp_reset_pending, 1);
    s_gp_in_reset = held;
}

/* The doorbell for =auto: SGE[0] of the GP scratch table + 0x810, re-read on
 * every poll, so the slot always lies in the page the table names now. NULL
 * while GPSADDR is unset, the table's first entry names no page, or the GP
 * is held in reset: a title that tears DirectSound down frees the scratch,
 * and a dword cleared there after that would land in whatever reuses the
 * page. */
static uint32_t *dsp_ack_auto_slot(MCPXAPUState *d)
{
    uint32_t sge = qatomic_read(&d->regs[NV_PAPU_GPSADDR]), page;

    if (!sge || s_gp_in_reset)
        return NULL;
    page = *(const uint32_t *)mcpx_apu_phys(sge);
    if (!page || (page & 0xFFF))
        return NULL;                       /* table not filled in yet */
    if (page != s_dsp_ack_auto_page) {
        s_dsp_ack_auto_page = page;
        xbox_HostLog("[APU] DSP doorbell: GP scratch SGE table 0x%08X maps"
                     " page 0x%08X (%s); doorbell at physical 0x%08X\n",
                     sge, page, mcpx_apu_phys_class(page),
                     page + GP_DOORBELL_OFFSET);
    }
    return (uint32_t *)(mcpx_apu_phys(page) + GP_DOORBELL_OFFSET);
}

void mcpx_apu_dsp_ack_poll(MCPXAPUState *d)
{
    int i;

    if (s_dsp_ack_count < 0)
        dsp_ack_init();
    if (!d->ram_ptr)
        return;
    if (qatomic_read(&s_gp_reset_pending)) {
        qatomic_set(&s_gp_reset_pending, 0);
        apu_gp_reset();
        apu_mixcap_fx(MIXCAP_FX_RESET, 0, NULL, 0);
    }
    if (s_dsp_ack_auto) {
        uint32_t *slot = dsp_ack_auto_slot(d);
        if (slot && *slot) {
            static int shown;
            if (xbox_BringupMs() && shown++ < 3)
                xbox_HostLog("[APU] DSP doorbell (auto): command 0x%08X"
                             " acknowledged\n", *slot);
            /* The command block sits just below the doorbell. */
            apu_gp_command(d);
            *slot = 0;
        }
    }
    for (i = 0; i < s_dsp_ack_count; i++) {
        uint32_t *slot = (uint32_t *)(d->ram_ptr + s_dsp_ack[i]);
        if (*slot) {
            static int shown[APU_DSP_ACK_MAX];
            if (xbox_BringupMs() && shown[i]++ < 3)
                xbox_HostLog("[APU] DSP doorbell 0x%08X: command 0x%08X"
                             " acknowledged\n", s_dsp_ack[i], *slot);
            *slot = 0;
        }
    }
}

void mcpx_apu_dsp_init(MCPXAPUState *d)
{
    /* The doorbell ack's state is file-static, so it outlives an instance:
     * a GP the last instance held in reset would leave this one's ack
     * paused, and the RECOMP_APU_DSP_ACK setting would never be read again.
     * Start from what a fresh process has. */
    s_dsp_ack_count = -1;                  /* re-read on the first poll */
    s_dsp_ack_auto = 0;
    s_dsp_ack_auto_page = 0;
    s_gp_in_reset = 0;
    s_gp_reset_pending = 0;
    apu_gp_reset();

    /* Allocate minimal DSP state for GP and EP.
     * We need these to exist so reset doesn't crash,
     * but they won't actually run DSP programs. */
    d->gp.dsp = (DSPState *)calloc(1, sizeof(DSPState));
    d->ep.dsp = (DSPState *)calloc(1, sizeof(DSPState));

    if (d->gp.dsp) d->gp.dsp->is_gp = true;
    if (d->ep.dsp) d->ep.dsp->is_gp = false;

    d->gp.realtime = false;
    d->ep.realtime = false;

    xbox_HostLog("[APU] DSP GP/EP initialized (STUBBED - passthrough mode)\n");
}

/* Called after the frame thread is joined. Only mcpx_apu_reset_locked
 * (currently uncalled) reads this state, and it would run on that thread.
 * Safe to call twice. */
void mcpx_apu_dsp_finalize(MCPXAPUState *d)
{
    free(d->gp.dsp);
    free(d->ep.dsp);
    d->gp.dsp = NULL;
    d->ep.dsp = NULL;
}

void mcpx_apu_update_dsp_preference(MCPXAPUState *d)
{
    /* In the real xemu, this reads settings to decide whether
     * GP/EP should run in realtime or cached mode. We ignore it. */
    (void)d;
}

/* The menu's meter of the stereo output: each side's mean square, over about
 * half a second (1500 frames a second), as the mixbins' in apu_gp.c. */
static float s_stereo_energy[2];

static void stereo_level(const float (*frame)[2])
{
    for (int c = 0; c < 2; c++) {
        float e = 0.0f;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            e += frame[i][c] * frame[i][c];
        s_stereo_energy[c] += (e / NUM_SAMPLES_PER_FRAME - s_stereo_energy[c]) / 750.0f;
    }
}

int xbox_AudioOutput(float stereo_db[2])
{
    for (int c = 0; c < 2; c++) {
        float e = s_stereo_energy[c];
        stereo_db[c] = e > 1e-15f ? 10.0f * log10f(e) : -150.0f;
    }
    return xa2_is_active() ? xa2_channels() : 2;
}

void mcpx_apu_dsp_frame(MCPXAPUState *d,
                         float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    /* The EP's stereo output. Mixbins 0-5 are the speakers (FL FR C LFE
     * BL BR); 6 on are sends, which DirectSound's effects read. */
    int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;
    /* The VP's 32 mixbins as they are, before the effects use them. */
    apu_mixcap_frame((const float (*)[NUM_SAMPLES_PER_FRAME])mixbins, 0);
    /* With a translated chain, bins 0-5 are what the GP sends the EP. */
    int gp_fx = !s_gp_in_reset && apu_gp_frame(d, mixbins);
    apu_mixcap_frame((const float (*)[NUM_SAMPLES_PER_FRAME])mixbins, 1);

    if (d->monitor.point != MCPX_APU_DEBUG_MON_VP) {
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            float left, right;
            if (gp_fx) {
                /* DirectSound's EP program in stereo: front at 1, centre and
                 * back at -3 dB, LFE not read (read from its code, not yet
                 * measured on a console). */
                const float k = 0.70710678f;
                left = mixbins[0][i] + k * (mixbins[2][i] + mixbins[4][i]);
                right = mixbins[1][i] + k * (mixbins[2][i] + mixbins[5][i]);
            } else {
                /* No chain: every bin, even bins left and odd right. A
                 * title's sends then reach the speakers dry, louder than on
                 * the console but heard; bins 0 and 1 alone lost every
                 * positional voice of a title that sends them to 6-10. */
                left = 0.0f;
                right = 0.0f;
                for (int b = 0; b < NUM_MIXBINS; ++b) {
                    if (b & 1) right += mixbins[b][i];
                    else       left  += mixbins[b][i];
                }
            }
            /* 5.1: with a chain, bins 0-5 as the EP gets them, the LFE
             * included; without one, the stereo sum on the front pair. */
            for (int c = 0; c < 6; c++) {
                float v = gp_fx ? mixbins[c][i] : c == 0 ? left : c == 1 ? right : 0.0f;
                d->monitor.surround_buf[off + i][c] = apu_out_sample(v);
            }
            /* Written, not accumulated: each of the 8 sub-frames has its
             * own 32-sample slice. Clipping is left to the device. */
            d->monitor.frame_buf[off + i][0] = apu_out_sample(left);
            d->monitor.frame_buf[off + i][1] = apu_out_sample(right);
        }
        stereo_level(&d->monitor.frame_buf[off]);
    }

    g_dbg.gp.cycles = 0;
    g_dbg.ep.cycles = 0;
}
