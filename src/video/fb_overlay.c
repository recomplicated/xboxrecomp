/*
 * The video overlay (PVIDEO), drawn by the CPU over the window's picture
 * (host_window.h: xbox_FramebufferOverlay). The same on every host.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "platform/xbox_winnt.h"
#include "host_window.h"
#include "pvideo_scanout.h"
#include "../nv2a/nv2a_mmio_hook.h"
#include "../kernel/guest_guard.h"

extern ptrdiff_t xbox_GetMemoryOffset(void);

#define OVER_W 640u
#define OVER_H 480u

/* The last PVIDEO frame shown. A frame stays on screen until the next one or
 * STOP, but once its bank is consumed the title may reuse the memory, so the
 * pixels are kept here rather than read again. */
static uint8_t      *s_pvideo_source;
static size_t        s_pvideo_bytes;
static unsigned      s_pvideo_bank;
static uint32_t      s_pvideo_regs[0x1000 / 4];
static SRWLOCK       s_pvideo_lock = SRWLOCK_INIT;

/* Draw it over rgb, the window's frame: a newly submitted bank if
 * there is one (copied, drawn, then handed back to the title), else the last
 * frame. */
static void fb_overlay_locked(uint32_t *rgb)
{
    uint32_t regs[0x1000 / 4];
    unsigned bank;
    bool presented = false;

    if (!rgb || !nv2a_hook_pvideo_snapshot(regs)) return;
    if ((regs[NV_PVIDEO_STOP / 4] & 1u) ||
        (s_pvideo_source &&
         regs[(NV_PVIDEO_SIZE_IN + s_pvideo_bank * 4) / 4] == UINT32_MAX)) {
        free(s_pvideo_source);
        s_pvideo_source = NULL;
        if (regs[NV_PVIDEO_STOP / 4] & 1u) return;
    }
    for (bank = 0; bank < 2; ++bank) {
        uint64_t physical = (uint64_t)regs[(NV_PVIDEO_BASE + bank * 4) / 4] +
                            regs[(NV_PVIDEO_OFFSET + bank * 4) / 4];
        unsigned pitch = regs[(NV_PVIDEO_FORMAT + bank * 4) / 4] & NV_PVIDEO_FORMAT_PITCH;
        unsigned height = (regs[(NV_PVIDEO_SIZE_IN + bank * 4) / 4] >> 16) & 0x7ff;
        uint64_t bytes = (uint64_t)pitch * height;
        uintptr_t va;
        MEMORY_BASIC_INFORMATION mapping;
        uint8_t *snapshot;

        if (!(regs[NV_PVIDEO_BUFFER / 4] & (1u << (bank * 4u)))) continue;
        if (!bytes || physical + bytes > 0x04000000u) continue;
        va = (uintptr_t)(0x80000000u + (uint32_t)physical) +
             (uintptr_t)xbox_GetMemoryOffset();
        guest_guard_access((const void *)va, (size_t)bytes, 1);
        if (!VirtualQuery((const void *)va, &mapping, sizeof(mapping)) ||
            mapping.State != MEM_COMMIT ||
            (mapping.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
            bytes > mapping.RegionSize - (size_t)(va - (uintptr_t)mapping.BaseAddress))
            continue;
        snapshot = (uint8_t *)malloc((size_t)bytes);
        if (!snapshot) continue;
        memcpy(snapshot, (const void *)va, (size_t)bytes);
        if (!pvideo_scanout(regs, snapshot, (size_t)bytes, rgb,
                            OVER_W, OVER_H, bank)) {
            free(snapshot);
            continue;
        }
        free(s_pvideo_source);
        s_pvideo_source = snapshot;
        s_pvideo_bytes = (size_t)bytes;
        s_pvideo_bank = bank;
        memcpy(s_pvideo_regs, regs, sizeof(s_pvideo_regs));
        presented = true;
        nv2a_hook_pvideo_consume(bank);
    }
    if (!presented && s_pvideo_source)
        pvideo_scanout(s_pvideo_regs, s_pvideo_source, s_pvideo_bytes, rgb,
                       OVER_W, OVER_H, s_pvideo_bank);
}

void xbox_FramebufferOverlay(uint32_t *rgb)
{
    AcquireSRWLockExclusive(&s_pvideo_lock);
    fb_overlay_locked(rgb);
    ReleaseSRWLockExclusive(&s_pvideo_lock);
}

int xbox_FramebufferOverlayState(void)
{
    uint32_t regs[0x1000 / 4];
    int held, stopped;

    if (!nv2a_hook_pvideo_snapshot(regs))
        return 0;
    AcquireSRWLockShared(&s_pvideo_lock);
    held = s_pvideo_source != NULL;
    ReleaseSRWLockShared(&s_pvideo_lock);
    stopped = regs[NV_PVIDEO_STOP / 4] & 1u;
    if (stopped ? held : (regs[NV_PVIDEO_BUFFER / 4] & 0x11u) != 0)
        return 2;
    return held;
}
