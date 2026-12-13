/*
 * The audio smoke test (src/apu/apu_stats.h) in the menu: its Audio tab,
 * Pause to mark a glitch and F9 to switch the effects. Built with XBOXRECOMP_IMGUI. A program without the
 * APU (the replay tool, the draw test) gets an empty tab.
 */
#ifndef NV2A_VK_AUDIO_H
#define NV2A_VK_AUDIO_H

#ifdef __cplusplus
extern "C" {
#endif

/* The window's thread: Pause marks the last 10 s (xbox_AudioMark). */
void nv2a_vk_audio_mark(void);
/* The window's thread: F9 switches the title's DSP effects on or off, to
 * compare. Returns 0, and does nothing, without the APU. */
int  nv2a_vk_audio_effects_toggle(void);
/* Nonzero while the note that a mark was saved is shown. */
int  nv2a_vk_audio_notice(void);
/* The panel's thread, in its Dear ImGui frame: the note, and the menu's tab. */
void nv2a_vk_audio_notice_draw(void);
void nv2a_vk_audio_tab(void);
/* The panel's thread: the menu's DSP tab, the title's effects as they run. */
void nv2a_vk_audio_dsp_tab(void);

#ifdef __cplusplus
}
#endif
#endif
