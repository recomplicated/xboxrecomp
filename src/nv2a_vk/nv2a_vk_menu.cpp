// The settings menu (nv2a_vk_menu.h). Messages come on the window's thread and
// are taken on the one that draws, which has the ImGui context.
#include "nv2a_vk_menu.h"
#include "nv2a_vk.h"
#include "nv2a_vk_present.h"
#include "nv2a_vk_settings.h"
#include "nv2a_capture.h"
#include "nv2a_vk_audio.h"
#include "nv2a_vk_rumble.h"
#include "imgui.h"
#include "imgui_internal.h"     // NavInitWindow, SetKeyOwner, RenderArrow
#include <cmath>
#include <windows.h>
#include <atomic>
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../input/input_focus.h"
#include "../input/pad_hold.h"
#include "../input/xinput_xbox.h"

extern "C" void xbox_InputSetOverlay(int on);
extern "C" void xbox_InputKeysClear(void);

namespace {

struct Event { unsigned message; WPARAM w; int x, y; };

std::atomic<bool> s_open;
std::atomic<bool> s_key_used;   // a key was pressed in the window
std::atomic<bool> s_by_pad;     // the next nv2a_vk_menu_show() is a pad's
std::atomic<bool> s_pad_new;    // the pads are the menu's from now on
std::atomic<bool> s_draft_drop; // opened: nothing is changed yet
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
    default:        return ImGuiKey_None;
    }
}

int button(unsigned message)
{
    return message == WM_LBUTTONDOWN || message == WM_LBUTTONUP ? 0
         : message == WM_RBUTTONDOWN || message == WM_RBUTTONUP ? 1 : 2;
}

struct Text {
    const char *label, *tip;
    const char *values[7];      // as a player reads them; none: the file's words
};

const Text kText[NV2A_VK_SETTINGS] = {
    { "Internal resolution",
      "How many times as wide and high as the game's own its pictures are drawn.",
      { "Fit the window", "1x", "2x", "3x", "4x" } },
    { "Antialiasing",
      "Of the game's 3D scenes.\n"
      "MSAA: several samples of each pixel, for smooth edges.\n"
      "SSAA: each of them shaded too, for smooth and sharp textures; much slower.",
      { "Off", "MSAA 2x", "MSAA 4x", "MSAA 8x", "SSAA 2x", "SSAA 4x", "SSAA 8x" } },
    { "Cut-out edges",
      "Of leaves, fences and wires cut out of a texture, with MSAA or SSAA.\n"
      "Per pixel: the game's test once for a pixel, as on the console.\n"
      "Alpha to coverage, soft: as many samples as alpha says, so as faint as the texture.\n"
      "Alpha to coverage, sharp: an edge a pixel wide, where the game's test has it.\n"
      "Per sample: the game's test for each sample.",
      { "Per pixel (as the console)", "Alpha to coverage, soft", "Alpha to coverage, sharp",
        "Per sample" } },
    { "Anisotropic filtering",
      "Keeps textures sharp at a slant. Off: as the game asks for.",
      { "Off", "2x", "4x", "8x", "16x" } },
    { "Aspect ratio",
      "Auto: 16:9 when the game set a widescreen mode, else 4:3.",
      { "Auto", "4:3", "16:9" } },
    { "Widescreen",
      "The console's widescreen setting, for games that offer it. From the next start.",
      { "Off", "On" } },
    { "Scaling to the window",
      "How a picture that is not the window's size is fitted to it.",
      { "Nearest", "Linear" } },
    { "Vsync",
      "Mailbox: no tearing, and the display never holds the game up.\n"
      "Fifo: no tearing, and each picture has a refresh of its own. The most even.\n"
      "Adaptive: as fifo, but a late picture is shown at once and may tear.\n"
      "Off: at once, and may tear.",
      { "Mailbox", "Fifo", "Adaptive", "Off" } },
    { "Fullscreen", "F11 or Alt+Enter.", { "Off", "On" } },
    { "Performance panel", "F10 goes round them.", { "Off", "Line", "Frame graph", "All graphs" } },
    { "Capture saves",
      "How many frames F8 saves, from the next flip on, into one file for nv2a-replay.",
      { "1 frame", "10 frames", "30 frames", "60 frames", "120 frames", "240 frames",
        "480 frames" } },
    { "One in every",
      "The gap between the frames saved: 10 frames one in every 30 is 9 seconds of a game "
      "at 30 fps. Each one after a gap starts with the state again.",
      { "Frame", "2nd frame", "5th frame", "10th frame", "30th frame", "60th frame" } },
    { "Frame rate",
      "Each frame is shown for this many screen refreshes, whatever the game asks the "
      "console for: 60 fps runs a game that asks for 30 at up to 60, 30 fps one that asks "
      "for 60 at up to 30. A game that times itself by counting frames then runs fast or "
      "slow.",
      { "As the game asks", "60 fps", "30 fps", "20 fps" } },
    { "Exact depth",
      "Works out depth in double precision, for surfaces so close together that the "
      "graphics card's own precision makes them flicker through each other. Costs GPU time."
      "\nOnly on cards with double precision and fragment shader barycentrics.",
      { "Off", "On" } },
    { "Sharp 2D",
      "At a scale of 2 or more, text, icons and menus drawn one texel to a game pixel look "
      "as at 1x, only larger: sharp, without the faint lines a smoothed edge takes in from "
      "what lies next to it in the game's picture (another letter, another icon).",
      { "Off", "On" } },
    { "Edge smoothing",
      "Of the finished picture, text and menus too, before it is fitted to the window; with "
      "any antialiasing or none. It only sees the pixels: much cheaper than MSAA, but thin "
      "lines still break up and shimmer.\n"
      "FXAA: the cheapest, and softens textures and text a little.\n"
      "SMAA: finds the shape of each edge, and leaves the rest sharper.",
      { "Off", "FXAA", "SMAA" } } };

const char *label(int which, int value)
{
    const char *t = kText[which].values[0] ? kText[which].values[value] : nullptr;

    return t ? t : nv2a_vk_setting_value(which, value);
}

// Of what was drawn last, under the mouse or chosen with the keyboard.
void tip(int which, const char *forced)
{
    if (!ImGui::BeginItemTooltip())
        return;
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
    ImGui::TextUnformatted(kText[which].tip);
    if (forced)
        ImGui::TextDisabled("* %s is set, and wins at the next start.", forced);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

const char *named(int which, const char *forced, char (&t)[64])
{
    snprintf(t, sizeof t, "%s%s", kText[which].label, forced ? " *" : "");
    return t;
}

// Values the menu does not offer; the file and the environment still take them.
bool offered(int which, int value)
{
    if (which == NV2A_VK_SET_SCALE)
        return value != 0;                      // fit the window
    if (which == NV2A_VK_SET_AA)
        return value != 3 && value != 6;        // MSAA 8x, SSAA 8x
    return true;
}

// The Basic tab's settings change only with its Apply button: until then what is
// chosen is a draft. The other tabs' change at once. In the order of its rows, in
// four groups with a gap before each but the first (basic()): the display, the
// resolution, the smoothing of edges, the detail.
const int kDrafted[] = { NV2A_VK_SET_FULLSCREEN, NV2A_VK_SET_ASPECT, NV2A_VK_SET_WIDESCREEN,
                         NV2A_VK_SET_VSYNC,
                         NV2A_VK_SET_SCALE, NV2A_VK_SET_SHARP_2D,
                         NV2A_VK_SET_AA, NV2A_VK_SET_ALPHA_TEST_AA, NV2A_VK_SET_SMOOTH,
                         NV2A_VK_SET_ANISO, NV2A_VK_SET_EXACT_DEPTH };
struct Draft {
    bool set, to_default;       // to_default: and out of the file
    int value;
} s_draft[NV2A_VK_SETTINGS];

int shown(int which)
{
    return s_draft[which].set ? s_draft[which].value : nv2a_vk_setting_is(which);
}

bool changed(int which) { return shown(which) != nv2a_vk_setting_is(which); }

void draft(int which, int value)
{
    s_draft[which] = { value != nv2a_vk_setting_is(which), false, value };
}

void drafts_drop(void)
{
    for (Draft &d : s_draft)
        d = {};
}

void drafts_apply(void)
{
    for (int which : kDrafted)
        if (s_draft[which].set && s_draft[which].to_default)
            nv2a_vk_setting_default(which);
        else if (s_draft[which].set)
            nv2a_vk_setting_choose(which, s_draft[which].value);
    drafts_drop();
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

// What the row under the mouse, or the selected one, is for: drawn below them all.
struct Help {
    const char *text, *forced;
} s_help;

void help_is(const char *text, const char *forced)
{
    bool nav = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;

    if (ImGui::IsItemHovered() || (nav && !s_help.text))
        s_help = { text, forced };
}

const ImVec4 kChanged(1.0f, 0.8f, 0.3f, 1.0f);      // until it is applied

// A row of the Basic tab, as wide as the window, so that up and down on a pad go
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

// A setting's: its value between two arrows. Left and right, or a click on that
// side of the value, go to the next one; A, Enter or a click on its name go round.
void setting(int which, float left)
{
    const char *forced = nv2a_vk_setting_forced(which);
    int is = shown(which), by = 0;
    float wide = ImGui::GetContentRegionAvail().x, arrow = ImGui::GetFontSize();
    char t[64];
    ImVec2 at;

    ImGui::PushID(which);
    bool chosen = row(named(which, forced, t), changed(which), &at);
    ImGuiID id = ImGui::GetItemID();
    if (ImGui::IsItemFocused()) {
        const ImGuiKey keys[] = { ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight,
                                  ImGuiKey_LeftArrow, ImGuiKey_RightArrow };
        for (int i = 0; i < 4; i++) {
            ImGui::SetKeyOwner(keys[i], id);        // or they move to another row
            if (ImGui::IsKeyPressed(keys[i], ImGuiInputFlags_None, id))
                by = i & 1 ? 1 : -1;
        }
    }
    float middle = at.x + (left + wide) * 0.5f, mouse = ImGui::GetMousePos().x;
    bool round = chosen && !(ImGui::IsMouseReleased(0) && mouse >= at.x + left);
    if (chosen)
        by = round || mouse >= middle ? 1 : -1;
    if (by)
        draft(which, next(which, is, by, round));
    help_is(kText[which].tip, forced);
    ImGui::PopID();

    ImDrawList *draw = ImGui::GetWindowDrawList();
    const char *value = label(which, is);
    float y = at.y + ImGui::GetStyle().FramePadding.y;
    auto color = [](bool on) { return ImGui::GetColorU32(on ? ImGuiCol_Text : ImGuiCol_TextDisabled); };
    ImGui::RenderArrow(draw, ImVec2(at.x + left, y), color(next(which, is, -1, false) != is),
                       ImGuiDir_Left);
    ImGui::RenderArrow(draw, ImVec2(at.x + wide - arrow, y),
                       color(next(which, is, 1, false) != is), ImGuiDir_Right);
    draw->AddText(ImVec2(std::round(middle - ImGui::CalcTextSize(value).x * 0.5f), y),
                  changed(which) ? ImGui::GetColorU32(kChanged) : color(true), value);
}

bool action(const char *name, const char *help, bool marked = false)
{
    ImVec2 at;

    ImGui::PushID(name);
    bool chosen = row(name, marked, &at);
    help_is(help, nullptr);
    ImGui::PopID();
    return chosen;
}

// A row of two(): what it is on the left, what it can be in the rest.
void choice(int which, bool first = false)
{
    const char *forced = nv2a_vk_setting_forced(which);
    int is = nv2a_vk_setting_is(which), v;
    char t[64];

    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(named(which, forced, t));
    tip(which, forced);
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::PushID(which);
    bool list = ImGui::BeginCombo("##list", label(which, is));
    if (first && !list)
        ImGui::SetItemDefaultFocus();           // for the keyboard
    if (list) {
        for (v = 0; nv2a_vk_setting_value(which, v); v++) {
            if (!offered(which, v))
                continue;
            if (ImGui::Selectable(label(which, v), v == is))
                nv2a_vk_setting_choose(which, v);
            if (v == is)
                ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    } else {
        tip(which, forced);
    }
    ImGui::PopID();
}

bool two(const char *name, float left)
{
    if (!ImGui::BeginTable(name, 2))
        return false;
    ImGui::TableSetupColumn("what", ImGuiTableColumnFlags_WidthFixed, left);
    ImGui::TableSetupColumn("is", ImGuiTableColumnFlags_WidthStretch);
    return true;
}

bool alpha_test_aa_used(void)
{
    return s_draft[NV2A_VK_SET_AA].set ? s_draft[NV2A_VK_SET_AA].value != 0
                                       : nv2a_vk_samples_is() > 1;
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

// Not kept in the settings file: on, it slows the game (copy-back always).
void capture_switch(void)
{
    bool on = nv2a_capture_on() != 0;

    if (ImGui::Checkbox("Frame capture", &on)) {
        nv2a_capture_switch(on);
        nv2a_vk_capture_copyback(on);
    }
    if (ImGui::BeginItemTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
        ImGui::TextUnformatted(
            "On: F8 saves frames for nv2a-replay, from the next one, into\n");
        ImGui::TextDisabled("%s-<n>.nvcap", nv2a_capture_path());
        ImGui::TextUnformatted(
            "What the GPU draws is copied back to the game's memory at each flip while it "
            "is on, which is slower; a picture drawn before it was switched on, and not "
            "since, is not in the capture. Game data: never share the files.\n"
            "Not kept for the next start.");
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void capture_status(void)
{
    char name[1024];
    const char *base;
    int busy;

    if (!nv2a_capture_on()) {
        ImGui::TextDisabled("F8 captures once Frame capture is on.");
        return;
    }
    busy = nv2a_capture_last(name, sizeof name);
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

        ImGui::TextDisabled("F8: %d frame%s over %d (%.1f s at 30 fps, %.1f s at 60)", n,
                            n == 1 ? "" : "s", over, over / 30.0, over / 60.0);
    }
    if (*name)
        ImGui::TextDisabled("Last: %s", base);
}

// A tab's settings for its Defaults button; fullscreen stays as it is.
const int kBasic[] = { NV2A_VK_SET_SCALE, NV2A_VK_SET_SHARP_2D, NV2A_VK_SET_AA,
                       NV2A_VK_SET_ALPHA_TEST_AA, NV2A_VK_SET_SMOOTH, NV2A_VK_SET_ANISO,
                       NV2A_VK_SET_EXACT_DEPTH, NV2A_VK_SET_VSYNC, NV2A_VK_SET_ASPECT,
                       NV2A_VK_SET_WIDESCREEN, -1 };
const int kAdvanced[] = { NV2A_VK_SET_FILTER, NV2A_VK_SET_FLIP_INTERVAL, NV2A_VK_SET_PANEL,
                          NV2A_VK_SET_CAPTURE_FRAMES, NV2A_VK_SET_CAPTURE_EVERY, -1 };

// Over the middle, on the answer that changes nothing. B shuts it too.
void quit_question(void)
{
    const ImGuiViewport *view = ImGui::GetMainViewport();
    ImVec2 at;

    ImGui::SetNextWindowPos(view->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(ImGui::GetFontSize() * 18.0f, 0.0f));
    if (!ImGui::BeginPopup("quit"))
        return;
    ImGui::TextWrapped("Quit the game? Anything it has not saved is lost.");
    ImGui::Separator();
    ImGui::PushID("no");
    row("Back to the menu", false, &at);
    ImGui::SetItemDefaultFocus();
    ImGui::PopID();
    ImGui::PushID("yes");
    if (row("Quit game", false, &at))
        nv2a_vk_present_close();
    ImGui::PopID();
    ImGui::EndPopup();
}

// Half a row of space, between Basic's groups.
void gap(void)
{
    float half = std::floor(ImGui::GetFrameHeightWithSpacing() * 0.5f);

    ImGui::Dummy(ImVec2(0.0f, ImMax(half - ImGui::GetStyle().ItemSpacing.y, 0.0f)));
}

void basic(float left)
{
    float wrap = ImGui::GetContentRegionAvail().x, high = 0.0f;
    bool any = false;
    int done, count;

    s_help = {};
    for (int which : kDrafted) {
        if ((which == NV2A_VK_SET_ALPHA_TEST_AA && !alpha_test_aa_used())
            || (which == NV2A_VK_SET_EXACT_DEPTH && !nv2a_vk_exact_depth_can()))
            continue;
        if (which == NV2A_VK_SET_SCALE || which == NV2A_VK_SET_AA || which == NV2A_VK_SET_ANISO)
            gap();
        setting(which, left);
        if (which == kDrafted[0])
            ImGui::SetItemDefaultFocus();       // for the keyboard
        any = any || changed(which);
        high = ImMax(high, ImGui::CalcTextSize(kText[which].tip, nullptr, false, wrap).y);
    }
    ImGui::Separator();
    if (action("Apply", "Nothing on this tab changes until then.", any))
        drafts_apply();
    if (action("Cancel", "Back to what is in use. Closing the menu does it too."))
        drafts_drop();
    if (action("Defaults", "This tab's settings as they are with no nv2a.ini, once applied; an "
                           "environment variable still wins. Fullscreen stays."))
        for (const int *which = kBasic; *which >= 0; which++)
            s_draft[*which] = { true, true, nv2a_vk_setting_default_is(*which) };
    ImGui::Separator();
    if (action("Quit game", "Closes the game. It asks first."))
        ImGui::OpenPopup("quit");
    quit_question();
    ImGui::Separator();

    // As high as the longest, and a line for the variable: the window stays as it is.
    ImVec2 at = ImGui::GetCursorPos();
    if (s_help.text) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(s_help.text);
        if (s_help.forced)
            ImGui::TextDisabled("* %s is set, and wins at the next start.", s_help.forced);
        ImGui::PopTextWrapPos();
    }
    ImGui::SetCursorPos(at);
    ImGui::Dummy(ImVec2(0.0f, high + ImGui::GetTextLineHeightWithSpacing()));
    if (nv2a_vk_preparing(&done, &count))
        ImGui::Text("Compiling shaders, %d of %d: the change follows", done, count);
}

void defaults(const int *which)
{
    if (ImGui::Button("Defaults"))
        for (; *which >= 0; which++)
            nv2a_vk_setting_default(*which);
    if (ImGui::BeginItemTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
        ImGui::TextUnformatted("This tab's settings as they are with no nv2a.ini; an "
                               "environment variable still wins. Fullscreen stays.");
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

// The tabs, in the order they are drawn; the bumpers go round them.
enum { TAB_BASIC, TAB_ADVANCED, TAB_AUDIO, TAB_DSP, TAB_RUMBLE, TABS };
int s_tab;              // the open one
bool s_back;            // B: shut the menu after this picture
int s_tab_to = -1;      // a bumper's, until it is open

void bumpers(void)
{
    int by = int(ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false))
           - int(ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false));

    // In a list, on a slider being moved or with X held they are not for tabs.
    if (!by || ImGui::IsAnyItemActive() || ImGui::IsKeyDown(ImGuiKey_GamepadFaceLeft)
        || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
        return;
    s_tab_to = ((s_tab_to < 0 ? s_tab : s_tab_to) + by + TABS) % TABS;
}

bool tab(const char *name, int which)
{
    if (!ImGui::BeginTabItem(name, nullptr,
                             which == s_tab_to ? ImGuiTabItemFlags_SetSelected : 0))
        return false;
    s_tab = which;
    if (which == s_tab_to) {
        s_tab_to = -1;
        ImGui::FocusWindow(ImGui::GetCurrentWindow());
        ImGui::GetCurrentContext()->NavLayer = ImGuiNavLayer_Main;  // not the title bar
        ImGui::NavInitWindow(ImGui::GetCurrentWindow(), true);      // on its first row
        ImGui::SetNavCursorVisible(true);
    }
    return true;
}

void window(void)
{
    const ImGuiViewport *view = ImGui::GetMainViewport();
    float em = ImGui::GetFontSize(), left = em * 11.0f, wide = em * 32.0f;
    bool open = true;

    if (s_draft_drop.exchange(false)) {
        drafts_drop();
        ImGui::ClosePopupsOverWindow(nullptr, false);   // of when it was shut
    }
    if (wide > view->Size.x - em)
        wide = view->Size.x - em;
    ImGui::SetNextWindowPos(ImVec2(em, em), ImGuiCond_Once);
    ImGui::SetNextWindowSize(ImVec2(wide, 0.0f));       // as high as what is in it
    ImGui::SetNextWindowBgAlpha(0.9f);
    if (ImGui::Begin("Settings (F1)###settings", &open,
                     ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse)) {
        status();
        bumpers();
        if (ImGui::BeginTabBar("tabs")) {
            if (tab("Basic", TAB_BASIC)) {
                basic(left);
                ImGui::EndTabItem();
            }
            if (tab("Advanced", TAB_ADVANCED)) {
                if (two("rows", left)) {
                    choice(NV2A_VK_SET_FILTER, true);
                    choice(NV2A_VK_SET_FLIP_INTERVAL);
                    choice(NV2A_VK_SET_PANEL);
                    ImGui::EndTable();
                }
                ImGui::Separator();
                capture_switch();
                if (nv2a_capture_on() && two("capture", left)) {
                    choice(NV2A_VK_SET_CAPTURE_FRAMES);
                    choice(NV2A_VK_SET_CAPTURE_EVERY);
                    ImGui::EndTable();
                }
                capture_status();
                ImGui::Spacing();
                defaults(kAdvanced);
                ImGui::EndTabItem();
            }
            if (tab("Audio", TAB_AUDIO)) {
                nv2a_vk_audio_tab();
                ImGui::EndTabItem();
            }
            if (tab("DSP", TAB_DSP)) {
                nv2a_vk_audio_dsp_tab();
                ImGui::EndTabItem();
            }
            if (tab("Rumble", TAB_RUMBLE)) {
                nv2a_vk_rumble_tab();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        if (ImGui::IsWindowAppearing())
            ImGui::SetNavCursorVisible(true);
    }
    ImGui::End();
    if (!open || s_back)
        nv2a_vk_menu_show(0);
    s_back = false;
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

// B: back, else the Basic tab's Cancel if it is open and changed, else the menu is
// shut. Returns whether it is Dear ImGui's, until it is let go.
bool back(bool held)
{
    static bool was, theirs;

    if (held && !was) {
        theirs = inside();
        if (!theirs) {
            bool any = false;
            for (int which : kDrafted)
                any = any || changed(which);
            if (s_tab == TAB_BASIC && any)
                drafts_drop();
            else
                s_back = true;
        }
    }
    was = held;
    return held && theirs;
}

// The pads, as Dear ImGui's own navigation has them: A chooses, B goes back(). The
// left stick moves too; Dear ImGui would scroll with it, and the window fits.
void pads(ImGuiIO &io)
{
    const int kStick = 16000;
    bool shut = s_pad_new.exchange(false) || !xbox_InputFocused();
    XBOX_GAMEPAD p = {};

    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    if (xbox_InputMenuPad(&p, shut))
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    else
        io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;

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
    analog(ImGuiKey_GamepadL1, XBOX_BUTTON_BLACK);      // the bumpers (xinput_device.c)
    analog(ImGuiKey_GamepadR1, XBOX_BUTTON_WHITE);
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

    if (told < 0)
        told = GetEnvironmentVariableA(kTold, t, sizeof t) ? atoi(t) : 0;
    if (nv2a_vk_setting_is(NV2A_VK_SET_MENU_OPENED) >= by || (told & by)
        || !(by == BY_PAD ? xbox_PadHoldMs() && xbox_InputPadUsed() : s_key_used.load()))
        return false;
    told |= by;
    snprintf(t, sizeof t, "%d", told);
    SetEnvironmentVariableA(kTold, t);
    return true;
}

// The button's sign on newer pads, which have no word on it: two windows.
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
    return s_telling || xbox_PadHoldProgress(now);
}

void nv2a_vk_menu_hint_draw(void)
{
    const ImGuiViewport *view = ImGui::GetMainViewport();
    bool away = !xbox_InputFocused();
    unsigned held = away ? 0 : xbox_PadHoldProgress(GetTickCount64());

    if (!away && !held && !s_telling)
        return;
    ImGui::PushFont(nullptr, std::round(ImGui::GetStyle().FontSizeBase * 1.6f));
    float em = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(std::round(em * 0.8f), std::round(em * 0.5f)));
    ImGui::SetNextWindowPos(ImVec2(view->Size.x * 0.5f, view->Size.y - em * 2.0f), ImGuiCond_Always,
                            ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.85f);
    // A window each: one is as large as what was in it last.
    const char *name = away ? "###hint-away" : held ? "###hint-held"
                     : s_telling == BY_PAD ? "###hint-pad" : "###hint-key";
    if (ImGui::Begin(name, nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs
                     | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing
                     | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings)) {
        if (away) {
            ImGui::TextUnformatted("Click the window to use the controller");
        } else if (held) {
            const char *t = s_open ? "Keep holding to close settings" : "Keep holding for settings";
            ImGui::TextUnformatted(t);
            ImGui::ProgressBar(float(held) / 1000.0f,
                               ImVec2(ImGui::CalcTextSize(t).x, std::round(em * 0.3f)), "");
        } else if (s_telling == BY_PAD) {
            ImGui::TextUnformatted("Hold");
            ImGui::SameLine();
            view_sign();
            ImGui::SameLine();
            ImGui::TextUnformatted("Back / View for settings");
        } else {
            ImGui::TextUnformatted("Press F1 for settings");
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopFont();
}

void nv2a_vk_menu_by_pad(void) { s_by_pad = true; }

void nv2a_vk_menu_input(void)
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
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    for (i = 0; i < n; i++) {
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
                io.AddMouseButtonEvent(button(e[i].message), e[i].message == WM_LBUTTONDOWN
                                       || e[i].message == WM_RBUTTONDOWN
                                       || e[i].message == WM_MBUTTONDOWN);
            break;
        }
    }
    pads(io);
}

void nv2a_vk_menu_draw(void)
{
    const ImGuiStyle &style = ImGui::GetStyle();

    ImGui::PushFont(nullptr, std::round(style.FontSizeBase * kLarger));
    padding(ImGuiStyleVar_WindowPadding, style.WindowPadding);
    padding(ImGuiStyleVar_FramePadding, style.FramePadding);
    padding(ImGuiStyleVar_ItemSpacing, style.ItemSpacing);
    padding(ImGuiStyleVar_ItemInnerSpacing, style.ItemInnerSpacing);
    padding(ImGuiStyleVar_CellPadding, style.CellPadding);
    window();
    ImGui::PopStyleVar(5);
    ImGui::PopFont();
}

int nv2a_vk_menu_open(void) { return s_open; }

void nv2a_vk_menu_show(int on)
{
    int by = s_by_pad.exchange(false) ? BY_PAD : BY_KEY;

    if (s_open.exchange(on != 0) == (on != 0))
        return;
    if (on && nv2a_vk_setting_is(NV2A_VK_SET_MENU_OPENED) < by)
        nv2a_vk_setting_choose(NV2A_VK_SET_MENU_OPENED, by);
    s_pad_new = true;
    s_draft_drop = true;
    xbox_InputSetOverlay(on);
    if (!on) {
        nv2a_vk_rumble_closed();
        return;
    }
    xbox_InputKeysClear();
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
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) {
            nv2a_vk_menu_show(0);
            return 1;
        }
        break;
    case WM_KEYUP: case WM_MOUSEMOVE: case WM_MOUSEWHEEL: case WM_KILLFOCUS:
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
