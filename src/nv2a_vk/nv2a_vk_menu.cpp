// The settings menu (nv2a_vk_menu.h). Messages come on the window's thread and
// are taken on the one that draws, which has the ImGui context.
#include "nv2a_vk_menu.h"
#include "nv2a_vk.h"
#include "nv2a_vk_present.h"
#include "nv2a_vk_settings.h"
#include "nv2a_capture.h"
#include "missing_calls.h"
#include "nv2a_late.h"
#include "nv2a_vk_audio.h"
#include "nv2a_vk_mods.h"
#include "nv2a_vk_rumble.h"
#include "imgui.h"
#include "imgui_internal.h"     // NavInitWindow, SetKeyOwner, RenderArrow
#include <cmath>
#if defined(_WIN32)
#include <windows.h>
#else
#include "platform/xbox_winnt.h"
#endif
#include <atomic>
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "../input/input_focus.h"
#include "../input/keyboard.h"
#include "../input/pad_menu.h"
#include "../input/xinput_xbox.h"
#if defined(__ANDROID__)
extern "C" {
#include "../video/host_window.h"
}
#endif

// The menus are the same everywhere; what opens one and what captures a frame are not.
#if defined(__ANDROID__)
#define MENU_KEY "Back"
#define CAPTURE_KEY "A touch"
#else
#define MENU_KEY "Esc"
#define CAPTURE_KEY "F8"
#endif

namespace {

struct Event { unsigned message; WPARAM w; int x, y; };
enum { WITH_KEYS, WITH_PAD, WITH_TOUCH };

std::atomic<int> s_open;        // NV2A_VK_MENU_*; 0: shut
std::atomic<bool> s_key_used;   // a key was pressed in the window
std::atomic<bool> s_by_pad;     // the next nv2a_vk_menu_show() is a pad's
std::atomic<bool> s_pad_new;    // the pads are the menu's from now on
std::atomic<bool> s_afresh;     // opened: no question is
std::atomic<int> s_with;        // WITH_*: used last, for the hints
float s_rows;                   // Nv2aVkPanel's
float s_side;                   // how wide the settings are, as drawn last
SRWLOCK s_lock = SRWLOCK_INIT;
Event s_events[256];
unsigned s_count;

ImGuiKey key(WPARAM vk)
{
    switch (vk) {
    case VK_UP:     return ImGuiKey_UpArrow;
    case VK_DOWN:   return ImGuiKey_DownArrow;
    case VK_LEFT:   return ImGuiKey_LeftArrow;
    case VK_RIGHT:  return ImGuiKey_RightArrow;
    case VK_RETURN: return ImGuiKey_Enter;
    case VK_SPACE:  return ImGuiKey_Space;
    case VK_TAB:    return ImGuiKey_Tab;
    case VK_PRIOR:  return ImGuiKey_PageUp;
    case VK_NEXT:   return ImGuiKey_PageDown;
    case VK_HOME:   return ImGuiKey_Home;
    case VK_END:    return ImGuiKey_End;
    case 'Q':       return ImGuiKey_Q;              // the settings' own (sheet())
    case 'E':       return ImGuiKey_E;
    default:        return ImGuiKey_None;
    }
}

int mouse_button(unsigned message)
{
    return message == WM_LBUTTONDOWN || message == WM_LBUTTONUP ? 0
         : message == WM_RBUTTONDOWN || message == WM_RBUTTONUP ? 1 : 2;
}

// Labels, tips, value names and the Basic tab's rows are nv2a_vk_settings.c's, which a
// launcher reads too.
const char *label(int which, int value) { return nv2a_vk_setting_value_label(which, value); }
const char *tip(int which) { return nv2a_vk_setting_tip(which); }
bool offered(int which, int value) { return nv2a_vk_setting_offered(which, value) != 0; }

const char *named(int which, const char *forced, char (&t)[64])
{
    snprintf(t, sizeof t, "%s%s", nv2a_vk_setting_label(which), forced ? " *" : "");
    return t;
}

// A change is made at once. One the picture stops for waits until the row is left alone
// for a moment, so that going past values does not make each of them.
const ULONGLONG kSettleMs = 500;
std::atomic<int> s_waiting{ -1 };       // the setting << 16 | its value; -1: none
ULONGLONG s_waiting_since;

bool slow(int which)
{
    return which == NV2A_VK_SET_SCALE || which == NV2A_VK_SET_AA
        || which == NV2A_VK_SET_ALPHA_TEST_AA || which == NV2A_VK_SET_VSYNC;
}

bool waits(int which)
{
    int w = s_waiting;

    return w >= 0 && w >> 16 == which;
}

int shown(int which) { return waits(which) ? s_waiting & 0xFFFF : nv2a_vk_setting_is(which); }

// Any thread: closing the menu does it too.
void settle(void)
{
    int w = s_waiting.exchange(-1);

    if (w >= 0)
        nv2a_vk_setting_choose(w >> 16, w & 0xFFFF);
}

void change(int which, int value)
{
    if (!waits(which))
        settle();
    if (!slow(which)) {
        nv2a_vk_setting_choose(which, value);
        return;
    }
    s_waiting = value == nv2a_vk_setting_is(which) ? -1 : which << 16 | value;
    s_waiting_since = GetTickCount64();
}

// The next value offered that way; at the end the same, or round to the first.
int next(int which, int value, int by, bool round)
{
    int v;

    for (v = value + by; v >= 0 && nv2a_vk_setting_value(which, v); v += by)
        if (offered(which, v))
            return v;
    return round ? next(which, -1, 1, false) : value;
}

// What the row under the mouse, or the selected one, is for: drawn below the rows.
struct Help {
    const char *text, *forced;
    bool restart;       // the game reads it as it starts
} s_help;

void help_is(const char *text, const char *forced, bool restart = false)
{
    bool nav = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;

    if (ImGui::IsItemHovered() || (nav && !s_help.text))
        s_help = { text, forced, restart };
}

const ImVec4 kChanged(1.0f, 0.8f, 0.3f, 1.0f);      // until it is made

// A row, as wide as the window, so that up and down on a pad go
// through them in order. Returns whether it was chosen.
bool row(const char *name, bool marked, ImVec2 *at)
{
    *at = ImGui::GetCursorScreenPos();
    bool chosen = ImGui::Selectable("##row", false, ImGuiSelectableFlags_None,
                                    ImVec2(0.0f, ImGui::GetFrameHeight()));
    const ImVec2 &pad = ImGui::GetStyle().FramePadding;

    ImGui::GetWindowDrawList()->AddText(
        ImVec2(at->x + pad.x, at->y + pad.y),
        marked ? ImGui::GetColorU32(kChanged) : ImGui::GetColorU32(ImGuiCol_Text), name);
    return chosen;
}

// A row with a value between two arrows. Left and right, or a click on that side of
// the value, give -1 or 1; A or Enter 1, and *round. A click on its name gives nothing.
int stepper(const char *name, bool marked, float left, const char *value, bool lower,
            bool higher, bool *round, bool repeat = false)
{
    float wide = ImGui::GetContentRegionAvail().x - ImGui::GetStyle().FramePadding.x, arrow = ImGui::GetFontSize();
    int by = 0;
    ImVec2 at;

    bool chosen = row(name, marked, &at);
    ImGuiID id = ImGui::GetItemID();
    if (ImGui::IsItemFocused()) {
        const ImGuiKey keys[] = { ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight,
                                  ImGuiKey_LeftArrow, ImGuiKey_RightArrow };
        for (int i = 0; i < 4; i++) {
            ImGui::SetKeyOwner(keys[i], id);        // or they move to another row
            if (ImGui::IsKeyPressed(keys[i], repeat ? ImGuiInputFlags_Repeat
                                                    : ImGuiInputFlags_None, id))
                by = i & 1 ? 1 : -1;
        }
    }
    float middle = at.x + (left + wide) * 0.5f, mouse = ImGui::GetMousePos().x;
    *round = chosen && !ImGui::IsMouseReleased(0);
    if (*round || (chosen && mouse >= at.x + left))
        by = *round || mouse >= middle ? 1 : -1;

    ImDrawList *draw = ImGui::GetWindowDrawList();
    float y = at.y + ImGui::GetStyle().FramePadding.y;
    auto color = [](bool on) { return ImGui::GetColorU32(on ? ImGuiCol_Text : ImGuiCol_TextDisabled); };
    ImGui::RenderArrow(draw, ImVec2(at.x + left, y), color(lower), ImGuiDir_Left);
    ImGui::RenderArrow(draw, ImVec2(at.x + wide - arrow, y), color(higher), ImGuiDir_Right);
    draw->AddText(ImVec2(std::round(middle - ImGui::CalcTextSize(value).x * 0.5f), y),
                  marked ? ImGui::GetColorU32(kChanged) : color(true), value);
    return by;
}

// Why a setting can do nothing here, or null.
const char *unsupported(int which)
{
#if defined(__ANDROID__)
    if (which == NV2A_VK_SET_FULLSCREEN)
        return "Always on for this device.";
#endif
    if (which == NV2A_VK_SET_TEXTURE_UPSCALE && !nv2a_vk_texture_upscale_can())
        return "Not created yet. Create them in the launcher's Textures tab.";
    return nullptr;
}

// Its row, gray: it can be gone to, for why, and not changed.
void setting_unsupported(int which, float left)
{
    bool round;

    ImGui::PushID(which);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    const ImGuiCol bars[] = { ImGuiCol_Header, ImGuiCol_HeaderHovered, ImGuiCol_HeaderActive };
    for (ImGuiCol c : bars)
        ImGui::PushStyleColor(c, ImVec4(0.25f, 0.25f, 0.25f, 1.0f));     // selected: readable
    stepper(nv2a_vk_setting_label(which), false, left,
            which == NV2A_VK_SET_TEXTURE_UPSCALE ? "Not created"
            : which == NV2A_VK_SET_FULLSCREEN ? "On" : "Not supported", false, false, &round);
    ImGui::PopStyleColor(4);
    help_is(unsupported(which), nullptr);
    ImGui::PopID();
}

void setting(int which, float left)
{
    const char *forced = nv2a_vk_setting_forced(which);
    int is = shown(which), by;
    bool round;
    char t[64];

    ImGui::PushID(which);
    by = stepper(named(which, forced, t), waits(which), left, label(which, is),
                 next(which, is, -1, false) != is, next(which, is, 1, false) != is, &round,
                 which == NV2A_VK_SET_OVERSCAN);        // 51 steps: held, it goes on
    if (by)
        change(which, next(which, is, by, round));
    help_is(tip(which), forced, which == NV2A_VK_SET_WIDESCREEN);
    ImGui::PopID();
}

bool action(const char *name, const char *help)
{
    ImVec2 at;

    ImGui::PushID(name);
    bool chosen = row(name, false, &at);
    help_is(help, nullptr);
    ImGui::PopID();
    return chosen;
}

bool alpha_test_aa_used(void)
{
    return waits(NV2A_VK_SET_AA) ? shown(NV2A_VK_SET_AA) != 0 : nv2a_vk_samples_is() > 1;
}

void status(void)
{
    static const char *const makers[] = { "NVIDIA GeForce ", "AMD Radeon " };
    const char *card = nv2a_vk_card();
    uint32_t w, h, n = nv2a_vk_picture(&w, &h);
    char t[64] = "";

    for (const char *m : makers)
        if (strncmp(card, m, strlen(m)) == 0)
            card += strlen(m);
    if (n > 1)
        snprintf(t, sizeof t, " | %ux%u drawn at %ux%u", w, h, w * n, h * n);
    else if (n)
        snprintf(t, sizeof t, " | %ux%u", w, h);
    ImGui::TextDisabled("%s%s", card, t);
}

const char kCaptureHelp[] =
    "Saves frames for nv2a-replay. " CAPTURE_KEY " or Capture now starts a capture.\n"
    "Saved to %s-<n>.nvcap. Captures contain game data: do not share them.\n"
    "Resets when you quit the game.";

// Not kept in the settings file, so that F8 does nothing unasked. Returns how high its
// help is.
float capture_switch(float left, float wrap)
{
    static char help[1536];
    bool on = nv2a_capture_on() != 0, round;

    snprintf(help, sizeof help, kCaptureHelp, nv2a_capture_path());
    ImGui::PushID("capture");
    int by = stepper("Frame capture", false, left, on ? "On" : "Off", on, !on, &round);
    if (by && (round || (by > 0) != on)) {
        nv2a_capture_switch(!on);
        nv2a_vk_capture_copyback(!on);
    }
    help_is(help, nullptr);
    ImGui::PopID();
    return ImGui::CalcTextSize(help, nullptr, false, wrap).y;
}

void capture_status(void)
{
    char name[1024];
    const char *base;
    int busy;

    if (!nv2a_capture_on()) {
        ImGui::TextDisabled("Turn on Frame capture to use it.");
        return;
    }
    busy = nv2a_capture_last(name, sizeof name);
    if (action("Capture now", "Starts a capture with the settings above.")
        && !busy)
        nv2a_capture_request();
    base = std::strrchr(name, '\\');
    if (!base || std::strrchr(name, '/') > base)
        base = std::strrchr(name, '/');
    base = base ? base + 1 : name;
    if (busy) {
        ImGui::TextDisabled("Capturing into %s", base);
        return;
    }
    {
        int n = nv2a_capture_frames(), k = nv2a_capture_every(), over = (n - 1) * k + 1;

        ImGui::TextDisabled(CAPTURE_KEY ": %d frame%s over %d (%.1f s at 30 fps, %.1f s at 60)", n,
                            n == 1 ? "" : "s", over, over / 30.0, over / 60.0);
    }
    if (*name)
        ImGui::TextDisabled("Last: %s", base);
}


const ImU32 kGray = IM_COL32(0x3a, 0x3f, 0x45, 255), kRed = IM_COL32(0xb3, 0x2d, 0x2d, 255);

// A button, as high as a row.
bool button(const char *name, float wide, ImU32 color)
{
    ImVec4 is = ImGui::ColorConvertU32ToFloat4(color), lit = is;

    lit.x += 0.1f, lit.y += 0.1f, lit.z += 0.1f;
    ImGui::PushStyleColor(ImGuiCol_Button, is);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, lit);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, lit);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, std::round(ImGui::GetFontSize() * 0.25f));
    bool chosen = ImGui::Button(name, ImVec2(wide, 0.0f));
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);
    return chosen;
}

// A question over the middle of the screen, the rest darker: what happens, then the way
// back, which is selected, and at the right what does it. B, or a press outside, is the
// way back too. Whether it was answered with `yes`.
bool question(const char *id, const char *title, const char *text, const char *yes, ImU32 color)
{
    const ImGuiViewport *view = ImGui::GetMainViewport();
    float em = ImGui::GetFontSize(), pad = em, wide = ImMin(em * 24.0f, view->Size.x - 2.0f * em);
    bool chosen = false;

    ImGui::SetNextWindowPos(view->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(wide, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, std::round(em * 0.4f));
    if (ImGui::BeginPopup(id)) {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImRect in = ImGui::GetCurrentWindow()->Rect();

        dl->PushClipRectFullScreen();
        dl->AddRectFilled(ImVec2(0.0f, 0.0f), view->Size, IM_COL32(0, 0, 0, 140));
        dl->AddRectFilled(in.Min, in.Max, IM_COL32(0x22, 0x25, 0x29, 255), std::round(em * 0.4f));
        dl->PopClipRect();
        ImGui::PushFont(nullptr, std::round(em * 1.2f));
        ImGui::TextUnformatted(title);
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.0f, std::round(em * 0.4f)));
        ImGui::TextWrapped("%s", text);
        ImGui::Dummy(ImVec2(0.0f, em));
        float half = std::floor((wide - 3.0f * pad) * 0.5f);
        if (button("Go back", half, kGray))
            ImGui::CloseCurrentPopup();
        ImGui::SetItemDefaultFocus();
        ImGui::SameLine(0.0f, pad);
        chosen = button(yes, half, color);
        if (chosen)
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);
    return chosen;
}

// Half a row of space, between a tab's groups.
void gap(void)
{
    float half = std::floor(ImGui::GetFrameHeightWithSpacing() * 0.5f);

    ImGui::Dummy(ImVec2(0.0f, ImMax(half - ImGui::GetStyle().ItemSpacing.y, 0.0f)));
}

// What s_help says, below the rows: as high as the longest of them (high) and a line
// for the variable, so that the window stays as it is.
void help_area(float high)
{
    ImVec2 at = ImGui::GetCursorPos();

    if (s_help.text) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(s_help.text);
        if (s_help.forced)
            ImGui::TextDisabled("* Set by %s. Changes here are not kept.", s_help.forced);
        ImGui::PopTextWrapPos();
    }
    ImGui::SetCursorPos(at);
    ImGui::Dummy(ImVec2(0.0f, high + ImGui::GetTextLineHeightWithSpacing()));
}

void setting_or_why(int which, float left)
{
    if (unsupported(which))
        setting_unsupported(which, left);
    else
        setting(which, left);
}

void basic(float left)
{
    for (int which : nv2a_vk_basic_rows) {
        if (which == NV2A_VK_SET_ALPHA_TEST_AA && !alpha_test_aa_used())
            continue;
        if (which != nv2a_vk_basic_rows[0] && nv2a_vk_basic_group_starts(which))
            gap();
        setting_or_why(which, left);
        if (which == nv2a_vk_basic_rows[0])
            ImGui::SetItemDefaultFocus();       // for the keyboard
    }
}

const char kDeveloperHelp[] = "Opens the debugging tools. Mouse or touch only. Shortcut: F1.";

// The picture's shape, crop and fit, and its textures; then the panel.
void advanced(float left)
{
    for (int which : nv2a_vk_advanced_rows) {
        if (which == NV2A_VK_SET_PANEL)
            gap();
        setting_or_why(which, left);
        if (which == nv2a_vk_advanced_rows[0])
            ImGui::SetItemDefaultFocus();       // for the keyboard
    }
}

void late_switch(float left)
{
    static char help[1536];
    bool on = nv2a_late_recording() != 0, round;
    char last[64];
    unsigned files = nv2a_late_files(last, sizeof last);

    snprintf(help, sizeof help, "Saves a timing log whenever frames are late. Pause saves the last "
             "10 seconds. Set RECOMP_LATE_LOG=1 to log from startup.\nSaved to %s", nv2a_late_folder());
    ImGui::PushID("late");
    int by = stepper("Late frame log", false, left, on ? "On" : "Off", on, !on, &round);
    if (by && (round || (by > 0) != on))
        nv2a_late_record(!on);
    help_is(help, nullptr);
    ImGui::PopID();
    if (files)
        ImGui::TextDisabled("%u saved, last %s", files, last);
}

// The developer options' Frames tab, changed at once: the frame rate override, which a
// player could take for a game's own 60 fps mod, frame capture and late frame files.
void frames_tab(float left)
{
    const int rows[] = { NV2A_VK_SET_FLIP_INTERVAL, NV2A_VK_SET_CAPTURE_FRAMES,
                         NV2A_VK_SET_CAPTURE_EVERY };
    float wrap = ImGui::GetContentRegionAvail().x, high = 0.0f;

    s_help = {};
    for (int which : rows) {
        if (which == NV2A_VK_SET_CAPTURE_FRAMES) {
            gap();
            high = ImMax(high, capture_switch(left, wrap));
        }
        if (which == NV2A_VK_SET_FLIP_INTERVAL || nv2a_capture_on())
            setting(which, left);
        high = ImMax(high, ImGui::CalcTextSize(tip(which), nullptr, false, wrap).y);
    }
    capture_status();
    gap();
    late_switch(left);
    ImGui::Separator();
    help_area(high);
}

// The Calls tab: calls the game made to code that has no function (missing_calls.h).
void calls_tab(void)
{
    MissingCall calls[64];
    int n = xbox_MissingCalls(calls, 64);

    ImGui::TextWrapped("Calls to missing functions. The game goes on without them, "
                       "and something may be missing or crash later.");
    if (n && ImGui::BeginTable("calls", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn("Address");
        ImGui::TableSetupColumn("Calls");
        ImGui::TableHeadersRow();
        for (int i = n - 1; i >= 0 && i >= n - 16; i--) {       // the latest first
            ImGui::TableNextColumn();
            ImGui::Text("0x%08X", calls[i].va);
            ImGui::TableNextColumn();
            ImGui::Text("%llu", (unsigned long long)calls[i].calls);
        }
        ImGui::EndTable();
    }
    if (n)
        ImGui::TextDisabled("%d in this run", n);
    else
        ImGui::TextDisabled("None in this run");
    ImGui::Separator();
    ImGui::TextWrapped("Saved to %s", xbox_MissingCallsFile());
}

// The Mods tab (nv2a_vk_mods.h): each mod that is on, and its values.
const char *number(char (&t)[32], double v, bool whole)
{
    snprintf(t, sizeof t, whole ? "%.0f" : "%g", v);
    return t;
}

void value_help(char *out, size_t n, const NV2aVkModValue &v)
{
    char game[32], mod[32], low[32], high[32];

    snprintf(out, n, "%s%sOriginal: %s. Default: %s. Range: %s to %s.",
             v.help ? v.help : "", v.help ? "\n" : "", number(game, v.game, v.whole),
             number(mod, v.mod, v.whole), number(low, v.lowest, v.whole),
             number(high, v.highest, v.whole));
}

// A step a tenth of the range or less: 1 for whole numbers, else a power of ten.
double value_step(const NV2aVkModValue &v)
{
    double range = v.highest - v.lowest;

    if (v.whole || !(range > 0.0))
        return 1.0;
    return std::pow(10.0, std::floor(std::log10(range / 10.0)));
}

void mod_value(const NV2aVkMod &m, int i, float left)
{
    static char help[1024];
    const NV2aVkModValue &v = m.values[i];
    double step = value_step(v), x;
    char value[32];
    bool round;

    ImGui::PushID(i);
    int by = stepper(v.name, false, left, number(value, m.is[i], v.whole), m.is[i] > v.lowest,
                     m.is[i] < v.highest, &round, true);
    x = ImClamp((std::round(m.is[i] / step) + by) * step, v.lowest, v.highest);
    if (by && x != m.is[i] && m.changed)
        m.changed(m.ctx, i, x);
    if (ImGui::IsItemHovered() || ImGui::IsItemFocused()) {
        value_help(help, sizeof help, v);
        help_is(help, nullptr);
    }
    ImGui::PopID();
}

void mods_tab(float left)
{
    ImVec2 at;

    for (int k = 0; k < nv2a_vk_mods_count(); k++) {
        const NV2aVkMod &m = *nv2a_vk_mod(k);

        if (k)
            gap();
        ImGui::PushID(k);
        row(m.name, false, &at);
        if (!k)
            ImGui::SetItemDefaultFocus();       // for the keyboard
        help_is(m.help, nullptr);
        for (int i = 0; i < m.count; i++)
            mod_value(m, i, left);
        ImGui::PopID();
    }
    gap();
    ImGui::SetCursorPosX(ImGui::GetStyle().FramePadding.x);
    ImGui::TextDisabled("Turn mods on or off in the launcher.");
}

// The settings: a sheet down the left side, the same on every screen, only larger on
// a handheld. The tabs, the rows, what the chosen one is for, and three buttons.
enum { TAB_BASIC, TAB_ADVANCED, TAB_MODS };
enum { ASK_DEFAULTS = 1, ASK_QUIT };
const ImU32 kDimInk = IM_COL32(0xa8, 0xae, 0xb4, 255);
int s_tab;              // the open one
bool s_back;            // B or the cross: shut it after this picture
int s_ask;              // a question to open

bool asking(void)
{
    return ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
}

// A button's or a key's sign, "<" and ">" for the arrows. Returns how wide it is.
float sign(ImVec2 at, float high, const char *name, bool draw)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float em = ImGui::GetFontSize(), size = std::round(em * 0.75f), box = std::round(em * 1.15f);
    bool arrow = *name == '<' || *name == '>';
    ImVec2 text = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, name);
    float wide = std::round(ImMax(box, arrow ? 0.0f : text.x + em * 0.6f));

    if (!draw)
        return wide;
    at.y = std::round(at.y + (high - box) * 0.5f);
    dl->AddRect(at, ImVec2(at.x + wide, at.y + box), kDimInk, em * 0.2f, 0, ImMax(1.0f, em / 18.0f));
    if (arrow)
        ImGui::RenderArrow(dl, ImVec2(at.x + (wide - size) * 0.5f, at.y + (box - size) * 0.5f),
                           kDimInk, *name == '<' ? ImGuiDir_Left : ImGuiDir_Right, size / em);
    else
        dl->AddText(ImGui::GetFont(), size, ImVec2(std::round(at.x + (wide - text.x) * 0.5f),
                    std::round(at.y + (box - text.y) * 0.5f)), kDimInk, name);
    return wide;
}

// A word to press, for the mouse and a finger only.
bool word(const char *name, float wide, float high, bool on)
{
    ImVec2 at = ImGui::GetCursorScreenPos(), text = ImGui::CalcTextSize(name);
    bool chosen = ImGui::InvisibleButton(name, ImVec2(wide, high));

    ImGui::GetWindowDrawList()->AddText(
        ImVec2(std::round(at.x + (wide - text.x) * 0.5f), std::round(at.y + (high - text.y) * 0.5f)),
        on || ImGui::IsItemHovered() ? ImGui::GetColorU32(ImGuiCol_Text) : kDimInk, name);
    return chosen;
}

// What a button does, at the bottom; the mouse can press it.
bool hint(const char *button, const char *more, const char *does, float high)
{
    float em = ImGui::GetFontSize(), wide = 0.0f, space = std::round(em * 0.35f);
    ImVec2 at = ImGui::GetCursorScreenPos();

    for (const char *b : { button, more })
        if (b)
            wide += sign(ImVec2(at.x + wide, at.y), high, b, true) + space;
    ImGui::Dummy(ImVec2(ImMax(wide, 1.0f), high));
    ImGui::SameLine(0.0f, 0.0f);
    bool chosen = word(does, ImGui::CalcTextSize(does).x, high, false);
    ImGui::SameLine(0.0f, em);
    return chosen;
}

// The tab to go to by the bumpers, Q or E, round the ends; -1: none.
int tab_asked(int tabs)
{
    int by = int(ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false))
           - int(ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false));

    if (!by || ImGui::IsAnyItemActive() || ImGui::IsKeyDown(ImGuiKey_GamepadFaceLeft) || asking())
        return -1;
    return (s_tab + by + tabs) % tabs;
}

// The highest of the texts on what a tab's rows are for, so that the rows stay as they are.
float help_high(float wrap)
{
    float high = 0.0f;
    bool forced = false;
    auto text = [&](const char *t) {
        if (t)
            high = ImMax(high, ImGui::CalcTextSize(t, nullptr, false, wrap).y);
    };
    auto of = [&](int which) {
        text(unsupported(which) ? unsupported(which) : tip(which));
        forced = forced || nv2a_vk_setting_forced(which);
    };

    if (s_tab == TAB_BASIC)
        for (int which : nv2a_vk_basic_rows)
            of(which);
    if (s_tab == TAB_ADVANCED) {
        for (int which : nv2a_vk_advanced_rows)
            of(which);
        text(kDeveloperHelp);
    }
    for (int k = 0; s_tab == TAB_MODS && k < nv2a_vk_mods_count(); k++) {
        const NV2aVkMod &m = *nv2a_vk_mod(k);
        char t[1024];

        text(m.help);
        for (int i = 0; i < m.count; i++) {
            value_help(t, sizeof t, m.values[i]);
            text(t);
        }
    }
    return high + (forced ? ImGui::GetTextLineHeightWithSpacing() : 0.0f);
}

// A finger, or the mouse held, moves the rows, and is then no press on one.
void drag_scrolls(void)
{
    static bool on;
    const ImGuiIO &io = ImGui::GetIO();
    ImGuiWindow *w = ImGui::GetCurrentWindow();

    if (!ImGui::IsMouseDown(0)) {
        on = false;
        return;
    }
    if (!on && w->InnerRect.Contains(io.MouseClickedPos[0]) && !asking()
        && std::fabs(io.MousePos.y - io.MouseClickedPos[0].y) > ImGui::GetFontSize() * 0.6f) {
        on = true;
        ImGui::ClearActiveID();
    }
    if (on)
        ImGui::SetScrollY(w->Scroll.y - io.MouseDelta.y);
}

void questions(void)
{
    const bool basic = s_tab == TAB_BASIC;

    if (s_ask)
        ImGui::OpenPopup(s_ask == ASK_QUIT ? "quit" : "defaults");
    s_ask = 0;
    if (question("quit", "Quit game?", "Unsaved progress will be lost.", "Quit game", kRed))
        nv2a_vk_present_close();
    if (!question("defaults", basic ? "Reset Basic settings?" : "Reset Advanced settings?",
                  basic ? "Everything in this tab except Fullscreen will return to its default."
                        : "Everything in this tab will return to its default.", "Reset", kRed))
        return;
    s_waiting = -1;
    if (basic) {
        for (int which : nv2a_vk_basic_rows)
            if (which != NV2A_VK_SET_FULLSCREEN)
                nv2a_vk_setting_default(which);
    } else {
        for (int which : nv2a_vk_advanced_rows)
            nv2a_vk_setting_default(which);
    }
}

// Whose buttons the hints show: a finger has none, but beside a pad they are the pad's.
int hints_for(void)
{
    bool pad = (ImGui::GetIO().BackendFlags & ImGuiBackendFlags_HasGamepad) != 0;

#if defined(__ANDROID__)
    pad = pad || xbox_AndroidPadThere();
#endif
    return s_with == WITH_TOUCH && pad ? WITH_PAD : s_with.load();
}

void tabs_line(int tabs, float high, float pad, int *go)
{
    static const char *const kTabs[] = { "Basic", "Advanced", "Mods" };
    static const char *const kSigns[][2] = { { "Q", "E" }, { "LB", "RB" }, { "LB", "RB" } };
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float em = ImGui::GetFontSize(), wide = sign(ImVec2(), high, "LB", false);
    const int with = hints_for();
    ImVec2 end = ImGui::GetCursorScreenPos();

    for (int i = -1; i <= tabs; i++) {          // as wide without the signs
        if (i < 0 || i == tabs) {
            ImVec2 at = ImGui::GetCursorScreenPos();
            if (with != WITH_TOUCH)
                sign(ImVec2(at.x + pad, at.y), high, kSigns[with][i < 0 ? 0 : 1], true);
            ImGui::Dummy(ImVec2(pad + wide, high));
        } else {
            ImVec2 at = ImGui::GetCursorScreenPos();
            float w = std::round(ImGui::CalcTextSize(kTabs[i]).x + em * 1.4f);
            bool on = i == (*go < 0 ? s_tab : *go);
            if (word(kTabs[i], w, high, on))
                *go = i;
            if (on)
                dl->AddRectFilled(ImVec2(at.x + em * 0.4f, at.y + high - std::round(em * 0.16f)),
                                  ImVec2(at.x + w - em * 0.4f, at.y + high),
                                  ImGui::GetColorU32(ImGuiCol_NavCursor));
        }
        ImGui::SameLine(0.0f, 0.0f);
    }
    ImGui::SetCursorScreenPos(ImVec2(end.x + s_side - high * 1.2f, end.y));
    ImVec2 at = ImGui::GetCursorScreenPos();
    if (ImGui::InvisibleButton("close", ImVec2(high * 1.2f, high)))
        s_back = true;
    ImU32 ink = ImGui::IsItemHovered() ? ImGui::GetColorU32(ImGuiCol_Text) : kDimInk;
    float half = std::round(em * 0.32f), line = ImMax(1.0f, em / 12.0f);
    at = ImVec2(std::round(at.x + high * 0.6f), std::round(at.y + high * 0.5f));
    dl->AddLine(ImVec2(at.x - half, at.y - half), ImVec2(at.x + half, at.y + half), ink, line);
    dl->AddLine(ImVec2(at.x - half, at.y + half), ImVec2(at.x + half, at.y - half), ink, line);
    dl->AddLine(ImVec2(end.x, end.y + high), ImVec2(end.x + s_side, end.y + high),
                ImGui::GetColorU32(ImGuiCol_Separator));
}

void help_lines(void)
{
    int done, count;

    ImGui::PushTextWrapPos(0.0f);
    if (nv2a_vk_preparing(&done, &count))
        ImGui::TextColored(kChanged, "Compiling shaders... %d of %d", done, count);
    else if (s_help.text)
        ImGui::TextUnformatted(s_help.text);
    if (s_help.text && s_help.restart)
        ImGui::TextUnformatted("Requires a restart.");
    if (s_help.text && s_help.forced)
        ImGui::TextDisabled("* Set by %s. Changes here are not kept.", s_help.forced);
    ImGui::PopTextWrapPos();
}

// The defaults and Quit game are in the same place on every tab.
void buttons(float y, float pad)
{
    float wide = std::floor((s_side - 4.0f * pad) / 3.0f);
    auto at = [&](int n) {
        ImGui::SetCursorPos(ImVec2(pad + float(n) * (wide + pad), y + std::round(pad * 0.5f)));
    };

    if (s_tab != TAB_MODS) {
        at(0);
        if (button("Defaults", wide, kGray))
            s_ask = ASK_DEFAULTS;
        help_is("Resets the settings in this tab.", nullptr);
    }
    if (s_tab == TAB_ADVANCED) {
        at(1);
        if (button("Developer options", wide, kGray))
            nv2a_vk_menu_show(NV2A_VK_MENU_DEBUG);
        help_is(kDeveloperHelp, nullptr);
    }
    at(2);
    if (button("Quit game", wide, kGray))
        s_ask = ASK_QUIT;
    help_is("Closes the game.", nullptr);
}

void sheet(void)
{
    const ImVec2 all = ImGui::GetMainViewport()->Size;
    const int tabs = nv2a_vk_mods_count() ? 3 : 2;
    float em, high, pad, help, bar, foot;
    int go = -1;

    if (s_rows > 0.0f) {
        high = std::floor(all.y / s_rows);
        em = high * 0.38f;
    } else {
        em = ImGui::GetStyle().FontSizeBase * 1.25f;
        high = std::round(em * 1.75f);
    }
    em = std::round(ImMin(em, all.x / 27.0f));
    pad = std::round(em * 0.7f);
    s_side = ImMin(em * 27.0f, all.x);
    if (s_afresh.exchange(false)) {
        ImGui::ClosePopupsOverWindow(nullptr, false);   // of when it was shut
        s_ask = 0;
    }
    if (s_waiting >= 0 && GetTickCount64() - s_waiting_since >= kSettleMs)
        settle();
    if (s_tab >= tabs)
        s_tab = TAB_BASIC;

    ImGui::PushFont(nullptr, em);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(pad, std::floor((high - em) * 0.5f)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(pad, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::round(em * 0.4f));
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(s_side, all.y));
    ImGui::SetNextWindowBgAlpha(0.9f);
    ImGui::Begin("###settings", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
                 | ImGuiWindowFlags_NoSavedSettings);
    if (ImGui::IsWindowAppearing())
        go = s_tab;
    if (int to = tab_asked(tabs); to >= 0)
        go = to;
    // The pad goes through the rows and the buttons: the tabs are the bumpers'.
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    tabs_line(tabs, high, pad, &go);
    ImGui::PopItemFlag();
    if (go >= 0 && go != s_tab)
        settle();
    if (go >= 0)
        s_tab = go;
    ImGui::PushFont(nullptr, std::round(em * 0.85f));
    help = ImMin(help_high(s_side - 2.0f * pad) + pad, all.y * 0.4f);
    ImGui::PopFont();
    foot = std::round(em * 1.5f);
    bar = high + pad;

    ImGui::SetCursorPos(ImVec2(0.0f, high + 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, std::round(pad * 0.5f)));
    ImGui::BeginChild("rows", ImVec2(s_side, all.y - high - 1.0f - help - bar - foot),
                      ImGuiChildFlags_NavFlattened | ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar();
    if (go >= 0) {
        ImGui::SetScrollY(0.0f);
        ImGui::FocusWindow(ImGui::GetCurrentWindow());
        ImGui::GetCurrentContext()->NavLayer = ImGuiNavLayer_Main;
        ImGui::NavInitWindow(ImGui::GetCurrentWindow(), true);      // on its first row
        ImGui::SetNavCursorVisible(true);
    }
    s_help = {};
    if (s_tab == TAB_BASIC)
        basic(em * 13.0f);
    else if (s_tab == TAB_ADVANCED)
        advanced(em * 13.0f);
    else
        mods_tab(em * 13.0f);
    questions();
    drag_scrolls();
    ImGui::EndChild();

    ImGui::PushFont(nullptr, std::round(em * 0.9f));
    buttons(all.y - foot - bar, pad);
    ImGui::PopFont();

    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    ImGui::PushFont(nullptr, std::round(em * 0.85f));
    ImGui::SetCursorPos(ImVec2(0.0f, all.y - help - bar - foot));
    ImGui::Separator();
    ImGui::SetCursorPos(ImVec2(0.0f, all.y - help - bar - foot + std::round(pad * 0.5f)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, 0.0f));
    ImGui::BeginChild("help", ImVec2(s_side, help - std::round(pad * 0.5f)),
                      ImGuiChildFlags_NavFlattened | ImGuiChildFlags_AlwaysUseWindowPadding);
    help_lines();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    if (const int with = hints_for(); with != WITH_TOUCH) {
        const bool pads = with == WITH_PAD;

        ImGui::SetCursorPos(ImVec2(pad, all.y - foot));
        hint("<", ">", "Change", foot);
        hint(pads ? "A" : "Enter", nullptr, "Select", foot);
        if (hint(pads ? "B" : MENU_KEY, nullptr, "Close", foot))
            s_back = true;
    }
    ImGui::PopFont();
    ImGui::PopItemFlag();
    ImGui::End();
    ImGui::PopStyleVar(6);
    ImGui::PopFont();
    if (s_back)
        nv2a_vk_menu_show(0);
    s_back = false;
}

void developer(void)
{
    const ImGuiViewport *view = ImGui::GetMainViewport();
    float em = ImGui::GetFontSize(), left = em * 11.0f, wide = em * 32.0f;
    bool open = true;

    if (wide > view->Size.x - em)
        wide = view->Size.x - em;
    ImGui::SetNextWindowPos(ImVec2(em, em), ImGuiCond_Once);
    ImGui::SetNextWindowSize(ImVec2(wide, 0.0f));       // as high as what is in it
    ImGui::SetNextWindowBgAlpha(0.9f);
    if (ImGui::Begin("Developer options (F1)###debug", &open,
                     ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse)) {
        status();
        if (ImGui::BeginTabBar("tabs")) {
            if (ImGui::BeginTabItem("Glitches")) {
                nv2a_vk_audio_tab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("DSP")) {
                nv2a_vk_audio_dsp_tab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Rumble")) {
                nv2a_vk_rumble_tab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Frames")) {
                frames_tab(left);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Calls")) {
                calls_tab();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::End();
    if (!open)
        nv2a_vk_menu_show(0);
}

// Whether B has something to go back from in Dear ImGui (NavUpdateCancelRequest):
// a held item, the title bar, a part of the window, a list or a question.
bool inside(void)
{
    const ImGuiContext &g = *ImGui::GetCurrentContext();
    const ImGuiWindow *w = g.NavWindow;

    return g.ActiveId || g.NavLayer != ImGuiNavLayer_Main || g.OpenPopupStack.Size
        || (w && w != w->RootWindow && w->RootWindowForNav->ParentWindow);
}

// B: back, else the menu is shut. Returns whether it is Dear ImGui's, until it is let go.
bool back(bool held)
{
    static bool was, theirs;

    if (held && !was) {
        theirs = inside();
        s_back = !theirs;
    }
    was = held;
    return held && theirs;
}

// The pads, as Dear ImGui's own navigation has them: A chooses, B goes back(). The
// left stick moves too; Dear ImGui would scroll with it.
void pads(ImGuiIO &io)
{
    const int kStick = 16000;
    bool shut = s_pad_new.exchange(false) || !xbox_InputFocused();
    XBOX_GAMEPAD p = {};

    if (xbox_InputMenuPad(&p, shut))
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    else
        io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;

    bool used = p.wButtons || abs(p.sThumbLX) > kStick || abs(p.sThumbLY) > kStick;
    for (int which = XBOX_BUTTON_A; which <= XBOX_BUTTON_WHITE; which++)
        used = used || p.bAnalogButtons[which] >= XBOX_ANALOG_BUTTON_THRESHOLD;
    if (used && s_with == WITH_TOUCH)
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);        // the finger is not on that row any more
    if (used)
        s_with = WITH_PAD;

    auto digital = [&](ImGuiKey k, int bit, bool stick = false) {
        io.AddKeyEvent(k, (p.wButtons & bit) != 0 || stick);
    };
    auto analog = [&](ImGuiKey k, int which) {
        io.AddKeyEvent(k, p.bAnalogButtons[which] >= XBOX_ANALOG_BUTTON_THRESHOLD);
    };
    digital(ImGuiKey_GamepadDpadUp, XBOX_GAMEPAD_DPAD_UP, p.sThumbLY > kStick);
    digital(ImGuiKey_GamepadDpadDown, XBOX_GAMEPAD_DPAD_DOWN, p.sThumbLY < -kStick);
    digital(ImGuiKey_GamepadDpadLeft, XBOX_GAMEPAD_DPAD_LEFT, p.sThumbLX < -kStick);
    digital(ImGuiKey_GamepadDpadRight, XBOX_GAMEPAD_DPAD_RIGHT, p.sThumbLX > kStick);
    analog(ImGuiKey_GamepadFaceDown, XBOX_BUTTON_A);
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight,
                   back(p.bAnalogButtons[XBOX_BUTTON_B] >= XBOX_ANALOG_BUTTON_THRESHOLD));
    analog(ImGuiKey_GamepadFaceLeft, XBOX_BUTTON_X);
    analog(ImGuiKey_GamepadFaceUp, XBOX_BUTTON_Y);
    analog(ImGuiKey_GamepadL1, XBOX_BUTTON_WHITE);      // the bumpers (xinput_device.c)
    analog(ImGuiKey_GamepadR1, XBOX_BUTTON_BLACK);
}

// The panel's text times this, and what is around it.
const float kLarger = 1.25f;

void padding(ImGuiStyleVar var, const ImVec2 &is)
{
    ImGui::PushStyleVar(var, ImVec2(std::round(is.x * kLarger), std::round(is.y * kLarger)));
}

// The hint: what has been told, and what is.
enum { BY_KEY = 1, BY_PAD = 2 };        // as NV2A_VK_SET_MENU_OPENED
const char kTold[] = "RECOMP_MENU_TOLD";        // a title that starts itself again is told once
const ULONGLONG kToldMs = 6000;
int s_telling;
ULONGLONG s_told_at;

// Whether to tell of this way now: once, when it can be used and never was.
bool tell(int by)
{
    static int told = -1;
    char t[8] = "";

#if defined(_WIN32)
    if (told < 0)
        told = GetEnvironmentVariableA(kTold, t, sizeof t) ? atoi(t) : 0;
#else
    if (told < 0)
        told = getenv(kTold) ? atoi(getenv(kTold)) : 0;
#endif
    if (nv2a_vk_setting_is(NV2A_VK_SET_MENU_OPENED) >= by || (told & by)
        || !(by == BY_PAD ? xbox_PadMenuOn() && xbox_InputPadUsed() : s_key_used.load()))
        return false;
    told |= by;
    snprintf(t, sizeof t, "%d", told);
#if defined(_WIN32)
    SetEnvironmentVariableA(kTold, t);
#else
    setenv(kTold, t, 1);
#endif
    return true;
}

// The buttons' signs on newer pads, which have no word on them. Back / View: two windows.
void view_sign(void)
{
    float em = ImGui::GetFontSize(), a = std::round(em * 0.5f), by = std::round(em * 0.22f);
    float line = std::round(em * 0.09f);
    ImVec2 at = ImGui::GetCursorScreenPos();
    ImDrawList *draw = ImGui::GetWindowDrawList();
    ImU32 ink = ImGui::GetColorU32(ImGuiCol_Text);

    at.y = std::round(at.y + (ImGui::GetTextLineHeight() - a - by) * 0.5f);
    draw->AddRect(at, ImVec2(at.x + a, at.y + a), ink, 0.0f, 0, line);
    at = ImVec2(at.x + by, at.y + by);
    draw->AddRectFilled(at, ImVec2(at.x + a, at.y + a), ink);
    ImGui::Dummy(ImVec2(a + by, ImGui::GetTextLineHeight()));
}

// Start / Menu: three lines.
void menu_sign(void)
{
    float em = ImGui::GetFontSize(), w = std::round(em * 0.68f), step = std::round(em * 0.24f);
    float line = std::round(em * 0.09f);
    ImVec2 at = ImGui::GetCursorScreenPos();
    ImU32 ink = ImGui::GetColorU32(ImGuiCol_Text);

    at.y = std::round(at.y + (ImGui::GetTextLineHeight() - 2 * step - line) * 0.5f);
    for (int i = 0; i < 3; i++, at.y += step)
        ImGui::GetWindowDrawList()->AddRectFilled(at, ImVec2(at.x + w, at.y + line), ink);
    ImGui::Dummy(ImVec2(w, ImGui::GetTextLineHeight()));
}

}  // namespace

int nv2a_vk_menu_hint(void)
{
    ULONGLONG now = GetTickCount64();

    if (!xbox_InputFocused())
        return nv2a_vk_settings_kept() && xbox_InputPadIgnored();
    if (s_open || now - s_told_at >= kToldMs
        || nv2a_vk_setting_is(NV2A_VK_SET_MENU_OPENED) >= s_telling)
        s_telling = 0;
    if (!s_open && !s_telling && nv2a_vk_settings_kept()) {
        s_telling = tell(BY_PAD) ? BY_PAD : tell(BY_KEY) ? BY_KEY : 0;
        s_told_at = now;
    }
    return s_telling;
}

void nv2a_vk_menu_hint_draw(void)
{
    const ImGuiViewport *view = ImGui::GetMainViewport();
    bool away = !xbox_InputFocused();

    if (!away && !s_telling)
        return;
    ImGui::PushFont(nullptr, std::round(ImGui::GetStyle().FontSizeBase * 1.6f));
    float em = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(std::round(em * 0.8f), std::round(em * 0.5f)));
    ImGui::SetNextWindowPos(ImVec2(view->Size.x * 0.5f, view->Size.y - em * 2.0f), ImGuiCond_Always,
                            ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.85f);
    // A window each: one is as large as what was in it last.
    const char *name = away ? "###hint-away"
                     : s_telling == BY_PAD ? "###hint-pad" : "###hint-key";
    if (ImGui::Begin(name, nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs
                     | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing
                     | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings)) {
        if (away) {
            ImGui::TextUnformatted("Click the window to use the controller");
        } else if (s_telling == BY_PAD) {
            ImGui::TextUnformatted("Press");
            ImGui::SameLine();
            view_sign();
            ImGui::SameLine();
            ImGui::TextUnformatted("+");
            ImGui::SameLine();
            menu_sign();
            ImGui::SameLine();
            ImGui::TextUnformatted("(Back + Start) for settings");
        } else {
            ImGui::TextUnformatted("Press " MENU_KEY " for settings");
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopFont();
}

int nv2a_vk_capture_hint(void)
{
#ifdef __ANDROID__
    return nv2a_capture_on() && !s_open;
#else
    return 0;
#endif
}

int nv2a_vk_capture_touch(void)
{
    char name[1024];

    if (!nv2a_vk_capture_hint())
        return 0;
    if (!nv2a_capture_last(name, sizeof name))
        nv2a_capture_request();
    return 1;
}

void nv2a_vk_capture_hint_draw(void)
{
    const ImGuiViewport *view = ImGui::GetMainViewport();
    char name[1024];
    int busy = nv2a_capture_last(name, sizeof name);
    const char *base = std::strrchr(name, '/');

    base = base ? base + 1 : name;
    ImGui::SetNextWindowPos(ImVec2(view->Size.x * 0.5f, 0.0f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    if (ImGui::Begin("###capture-hint", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs
                     | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing
                     | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings)) {
        if (busy)
            ImGui::Text("Capturing into %s", base);
        else if (*base)
            ImGui::Text("Touch the screen to capture. Saved: %s", base);
        else
            ImGui::TextUnformatted("Touch the screen to capture");
    }
    ImGui::End();
}

void nv2a_vk_menu_by_pad(void) { s_by_pad = true; }

void nv2a_vk_menu_input(float rows)
{
    ImGuiIO &io = ImGui::GetIO();
    Event e[256];
    unsigned n, i;

    AcquireSRWLockExclusive(&s_lock);
    n = s_count;
    for (i = 0; i < n; i++)
        e[i] = s_events[i];
    s_count = 0;
    ReleaseSRWLockExclusive(&s_lock);
    // The developer options are the mouse's only.
    const int nav = ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    bool settings = s_open == NV2A_VK_MENU_SETTINGS;
    if (settings)
        io.ConfigFlags |= nav;
    else
        io.ConfigFlags &= ~nav;
    s_rows = rows;
    if (rows > 0.0f)
        io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);   // or a quick tap is lost
    for (i = 0; i < n; i++) {
        if (e[i].message == WM_KEYDOWN)
            s_with = WITH_KEYS;
        else if (e[i].message == WM_LBUTTONDOWN && rows > 0.0f)
            s_with = WITH_TOUCH;
        switch (e[i].message) {
        case WM_KEYDOWN:
        case WM_KEYUP:
            if (key(e[i].w) != ImGuiKey_None)
                io.AddKeyEvent(key(e[i].w), e[i].message == WM_KEYDOWN);
            break;
        case WM_MOUSEWHEEL:
            io.AddMouseWheelEvent(0.0f, float(GET_WHEEL_DELTA_WPARAM(e[i].w)) / WHEEL_DELTA);
            break;
        case WM_KILLFOCUS:
            io.ClearInputKeys();
            io.ClearInputMouse();
            break;
        default:
            io.AddMousePosEvent(float(e[i].x), float(e[i].y));
            if (e[i].message != WM_MOUSEMOVE)
                io.AddMouseButtonEvent(mouse_button(e[i].message), e[i].message == WM_LBUTTONDOWN
                                       || e[i].message == WM_RBUTTONDOWN
                                       || e[i].message == WM_MBUTTONDOWN);
            break;
        }
    }
    if (settings)
        pads(io);
}

void nv2a_vk_menu_draw(void)
{
    const ImGuiStyle &style = ImGui::GetStyle();

    if (s_open == NV2A_VK_MENU_SETTINGS)
        sheet();
    if (s_open != NV2A_VK_MENU_DEBUG)
        return;
    ImGui::PushFont(nullptr, std::round(style.FontSizeBase * kLarger));
    padding(ImGuiStyleVar_WindowPadding, style.WindowPadding);
    padding(ImGuiStyleVar_FramePadding, style.FramePadding);
    padding(ImGuiStyleVar_ItemSpacing, style.ItemSpacing);
    padding(ImGuiStyleVar_ItemInnerSpacing, style.ItemInnerSpacing);
    padding(ImGuiStyleVar_CellPadding, style.CellPadding);
    developer();
    ImGui::PopStyleVar(5);
    ImGui::PopFont();
}

float nv2a_vk_menu_side(void) { return s_open == NV2A_VK_MENU_SETTINGS ? s_side : 0.0f; }

int nv2a_vk_menu_open(void) { return s_open; }

void nv2a_vk_menu_show(int which)
{
    int by = s_by_pad.exchange(false) ? BY_PAD : BY_KEY, was;

    if (which != NV2A_VK_MENU_SETTINGS && which != NV2A_VK_MENU_DEBUG)
        which = 0;
    was = s_open.exchange(which);
    if (was == which)
        return;
    if (which == NV2A_VK_MENU_SETTINGS && nv2a_vk_setting_is(NV2A_VK_SET_MENU_OPENED) < by)
        nv2a_vk_setting_choose(NV2A_VK_SET_MENU_OPENED, by);
    s_pad_new = true;
    s_afresh = true;
    settle();
#if defined(__ANDROID__)
    s_with = by == BY_PAD ? WITH_PAD : WITH_TOUCH;
#else
    s_with = by == BY_PAD ? WITH_PAD : WITH_KEYS;
#endif
    if (was == NV2A_VK_MENU_DEBUG)
        nv2a_vk_rumble_closed();
    xbox_InputSetOverlay(which == NV2A_VK_MENU_SETTINGS ? XBOX_OVERLAY_ALL
                         : which ? XBOX_OVERLAY_MOUSE : 0);
    if (!which)
        return;
    if (which == NV2A_VK_MENU_SETTINGS)
        xbox_InputKeysClear();          // their releases go to the menu
    AcquireSRWLockExclusive(&s_lock);
    s_count = 0;
    s_events[s_count++] = { WM_KILLFOCUS, 0, 0, 0 };    // nothing is held
    ReleaseSRWLockExclusive(&s_lock);
}

int nv2a_vk_menu_message(unsigned message, uintptr_t w, intptr_t l)
{
    Event e = { message, WPARAM(w), int(short(LOWORD(l))), int(short(HIWORD(l))) };

    if (!s_open) {
        s_key_used = s_key_used || message == WM_KEYDOWN;
        return 0;
    }
    switch (message) {
    case WM_KEYDOWN: case WM_KEYUP: case WM_CHAR:
        if (s_open != NV2A_VK_MENU_SETTINGS)
            return 0;                   // the title's
        break;
    case WM_MOUSEMOVE: case WM_MOUSEWHEEL: case WM_KILLFOCUS:
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        break;
    default:
        return 0;
    }
    AcquireSRWLockExclusive(&s_lock);
    if (message == WM_MOUSEMOVE && s_count && s_events[s_count - 1].message == WM_MOUSEMOVE)
        s_count--;
    if (s_count < 256)
        s_events[s_count++] = e;
    ReleaseSRWLockExclusive(&s_lock);
    return message != WM_KILLFOCUS;
}
