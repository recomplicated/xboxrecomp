/*
 * The performance panel (nv2a_perf.h) over the picture in the Vulkan window,
 * drawn with Dear ImGui. Built with XBOXRECOMP_IMGUI. F10 goes round its modes,
 * and RECOMP_NV2A_VK_PANEL=off|line|graph|full starts in one of them.
 */
#ifndef NV2A_VK_PANEL_H
#define NV2A_VK_PANEL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
#include "nv2a_vk_api.h"

enum {
    NV2A_VK_PANEL_OFF = 0, NV2A_VK_PANEL_LINE, NV2A_VK_PANEL_GRAPH, NV2A_VK_PANEL_FULL,
    NV2A_VK_PANEL_MODES
};

int  nv2a_vk_panel_mode(void);          /* from any thread, as the next */
void nv2a_vk_panel_set(int mode);
void nv2a_vk_panel_next(void);          /* F10 */

/* Whether the note that shaders are being compiled is shown, at the top left: after a
 * moment of it, and then for a second at least. The window's drawing thread. */
int nv2a_vk_compile_notice(void);

/* How often its numbers are summed and it is drawn again with no new picture:
 * RECOMP_NV2A_VK_PANEL_MS, 500 if not set (tests go faster). */
unsigned nv2a_vk_panel_ms(void);

/* The rest is nv2a_vk_present.c's thread's. */
typedef struct {
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice dev;
    uint32_t family;
    VkQueue queue;                      /* a new glyph waits for it, locked */
    VkFormat format;
    uint32_t in_flight;                 /* draws the GPU is not past, at most */
    float scale;                        /* the screen's scaling, 1 for 100% */
    float rows;                         /* a handheld or a tablet: how many rows a finger can
                                         * hit the screen is high; 0: a desktop */
} Nv2aVkPanel;

/* Records it into a rendering of this size in pixels, and the menu. */
void nv2a_vk_panel_draw(const Nv2aVkPanel *p, VkCommandBuffer cmd, uint32_t w, uint32_t h);
/* Once the GPU is past every draw. */
void nv2a_vk_panel_stop(void);

#ifdef __cplusplus
}
#endif
#endif
