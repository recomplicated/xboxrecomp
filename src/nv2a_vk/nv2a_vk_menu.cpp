// The settings menu (nv2a_vk_menu.h). Messages come on the window's thread and
// are taken on the one that draws, which has the ImGui context.
#include "nv2a_vk_menu.h"
#include "nv2a_vk.h"
#include "nv2a_vk_present.h"
#include "nv2a_vk_settings.h"
#include "nv2a_capture.h"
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

#include "../input/input_focus.h"
#include "../input/keyboard.h"
#include "../input/pad_hold.h"
#include "../input/xinput_xbox.h"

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

std::atomic<int> s_open;        // NV2A_VK_MENU_*; 0: shut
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
    case VK_BACK:   return ImGuiKey_Backspace;      // typing a mod's value
    case VK_DELETE: return ImGuiKey_Delete;
    default:        return ImGuiKey_None;
    }
}

int button(unsigned message)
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

// The Basic tab's settings change only with its Apply button: until then what is
// chosen is a draft. The other tabs' change at once.
const int (&kDrafted)[NV2A_VK_BASIC_ROWS] = nv2a_vk_basic_rows;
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

// A row with a value between two arrows. Left and right, or a click on that side of
// the value, give -1 or 1; A, Enter or a click on its name 1, and *round.
int stepper(const char *name, bool marked, float left, const char *value, bool lower,
            bool higher, bool *round, bool repeat = false)
{
    float wide = ImGui::GetContentRegionAvail().x, arrow = ImGui::GetFontSize();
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
    *round = chosen && !(ImGui::IsMouseReleased(0) && mouse >= at.x + left);
    if (chosen)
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
        return "Always, on this device.";
#endif
    if (which == NV2A_VK_SET_EXACT_DEPTH && !nv2a_vk_exact_depth_can())
        return "Not supported by this graphics card or its driver.";
    if (which == NV2A_VK_SET_TEXTURE_UPSCALE && !nv2a_vk_texture_upscale_can())
        return "There are none yet. Create them in the launcher, under Textures.";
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
            : which == NV2A_VK_SET_FULLSCREEN ? "Always" : "Not supported", false, false, &round);
    ImGui::PopStyleColor(4);
    help_is(unsupported(which), nullptr);
    ImGui::PopID();
}

// A setting's row. On Basic (drafted) a change waits for Apply, elsewhere it is made
// at once.
void setting(int which, float left, bool drafted = true)
{
    const char *forced = nv2a_vk_setting_forced(which);
    int is = shown(which), by;
    bool round;
    char t[64];

    ImGui::PushID(which);
    by = stepper(named(which, forced, t), changed(which), left, label(which, is),
                 next(which, is, -1, false) != is, next(which, is, 1, false) != is, &round,
                 which == NV2A_VK_SET_OVERSCAN);        // 51 steps: held, it goes on
    if (by && drafted)
        draft(which, next(which, is, by, round));
    else if (by)
        nv2a_vk_setting_choose(which, next(which, is, by, round));
    help_is(tip(which), forced);
    ImGui::PopID();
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

const char kCaptureHelp[] =
    "On: " CAPTURE_KEY ", or Capture now, saves frames for nv2a-replay, from the next one, into "
    "%s-<n>.nvcap. The game stops for a moment as a capture starts. Game data: never share "
    "the files.\n"
    "Not kept for the next start.";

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
        ImGui::TextDisabled(CAPTURE_KEY " captures once Frame capture is on.");
        return;
    }
    busy = nv2a_capture_last(name, sizeof name);
    if (action("Capture now", "Saves the frames set above, from the next one.")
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
            ImGui::TextDisabled("* %s is set, and wins at the next start.", s_help.forced);
        ImGui::PopTextWrapPos();
    }
    ImGui::SetCursorPos(at);
    ImGui::Dummy(ImVec2(0.0f, high + ImGui::GetTextLineHeightWithSpacing()));
}

void basic(float left)
{
    float wrap = ImGui::GetContentRegionAvail().x, high = 0.0f;
    bool any = false;
    int done, count;

    s_help = {};
    for (int which : kDrafted) {
        if (which == NV2A_VK_SET_ALPHA_TEST_AA && !alpha_test_aa_used())
            continue;
        if (which != kDrafted[0] && nv2a_vk_basic_group_starts(which))
            gap();
        if (const char *why = unsupported(which)) {
            setting_unsupported(which, left);
            if (which == kDrafted[0])
                ImGui::SetItemDefaultFocus();
            high = ImMax(high, ImGui::CalcTextSize(why, nullptr, false, wrap).y);
            continue;
        }
        setting(which, left);
        if (which == kDrafted[0])
            ImGui::SetItemDefaultFocus();       // for the keyboard
        any = any || changed(which);
        high = ImMax(high, ImGui::CalcTextSize(tip(which), nullptr, false, wrap).y);
    }
    ImGui::Separator();
    if (action("Apply", "Nothing on this tab changes until then.", any))
        drafts_apply();
    if (action("Cancel", "Back to what is in use. Closing the menu does it too."))
        drafts_drop();
    if (action("Defaults", "This tab's settings as they are with no settings.ini, once applied; an "
                           "environment variable still wins. Fullscreen stays."))
        for (int which : kDrafted)
            if (which != NV2A_VK_SET_FULLSCREEN)        // it stays as it is
                s_draft[which] = { true, true, nv2a_vk_setting_default_is(which) };
    ImGui::Separator();
    if (action("Quit game", "Closes the game. It asks first."))
        ImGui::OpenPopup("quit");
    quit_question();
    ImGui::Separator();
    help_area(high);
    if (nv2a_vk_preparing(&done, &count))
        ImGui::Text("Compiling shaders, %d of %d: the change follows", done, count);
}

// Changed at once: the picture's shape, crop and fit, and its textures; then the panel.
void advanced(float left)
{
    float wrap = ImGui::GetContentRegionAvail().x, high = 0.0f;

    s_help = {};
    for (int which : nv2a_vk_advanced_rows) {
        if (which == NV2A_VK_SET_PANEL)
            gap();
        if (unsupported(which))
            setting_unsupported(which, left);
        else
            setting(which, left, false);
        if (which == nv2a_vk_advanced_rows[0])
            ImGui::SetItemDefaultFocus();       // for the keyboard
        high = ImMax(high, ImGui::CalcTextSize(tip(which), nullptr, false, wrap).y);
    }
    ImGui::Separator();
    if (action("Defaults", "This tab's settings as they are with no settings.ini; an environment "
                           "variable still wins."))
        for (int which : nv2a_vk_advanced_rows)
            nv2a_vk_setting_default(which);
    ImGui::Separator();
    if (action("Developer options", "The F1 menu, for finding faults: sound, rumble, frame capture. "
                                    "By mouse or touch only; the game goes on."))
        nv2a_vk_menu_show(NV2A_VK_MENU_DEBUG);
    ImGui::Separator();
    help_area(high);
}

void late_switch(float left)
{
    static char help[1536];
    bool on = nv2a_late_recording() != 0, round;
    char last[64];
    unsigned files = nv2a_late_files(last, sizeof last);

    snprintf(help, sizeof help, "Saves a text file for each stretch with late frames: what every "
             "step took, and what the game and the render thread were doing. Pause saves the last "
             "ten seconds, late or not. RECOMP_LATE_LOG=1 has it on from the start, also after a "
             "game restarts itself.\nIn %s", nv2a_late_folder());
    ImGui::PushID("late");
    int by = stepper("Late frame files", false, left, on ? "On" : "Off", on, !on, &round);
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
            setting(which, left, false);
        high = ImMax(high, ImGui::CalcTextSize(tip(which), nullptr, false, wrap).y);
    }
    capture_status();
    gap();
    late_switch(left);
    ImGui::Separator();
    help_area(high);
}

// The Mods tab (nv2a_vk_mods.h): each mod that is on, and its values, typed or
// stepped with left and right. A value is the game's from when its field is left.
const int kModsShown = 32, kModValues = 16;
struct Typed {
    bool editing;               // changed here, not yet the game's
    double value;
} s_typed[kModsShown][kModValues];

void typed_drop(void)
{
    for (auto &mod : s_typed)
        for (Typed &t : mod)
            t.editing = false;
}

const char *number(char (&t)[32], double v, bool whole)
{
    snprintf(t, sizeof t, whole ? "%.0f" : "%g", v);
    return t;
}

void value_help(char *out, size_t n, const NV2aVkModValue &v)
{
    char game[32], mod[32], low[32], high[32];

    snprintf(out, n, "%s%sGame: %s. Mod: %s. From %s to %s; left and right step it.",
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

void mod_value(const NV2aVkMod &m, int i, Typed &t, float left)
{
    static char help[1024];
    const NV2aVkModValue &v = m.values[i];
    double step = value_step(v);
    char text[1024];
    int by = 0;

    if (!t.editing)
        t.value = m.is[i];
    ImGui::PushID(i);
    ImGui::AlignTextToFramePadding();
    ImGui::Indent();
    ImGui::TextUnformatted(v.name);
    ImGui::Unindent();
    ImGui::SameLine(left);
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputScalar("##value", ImGuiDataType_Double, &t.value, nullptr, nullptr,
                           v.whole ? "%.0f" : "%g"))
        t.editing = true;
    ImGuiID id = ImGui::GetItemID();
    if (ImGui::IsItemFocused() && !ImGui::IsItemActive()) {
        const ImGuiKey keys[] = { ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight,
                                  ImGuiKey_LeftArrow, ImGuiKey_RightArrow };
        for (int k = 0; k < 4; k++) {
            ImGui::SetKeyOwner(keys[k], id);        // or they move to another row
            if (ImGui::IsKeyPressed(keys[k], ImGuiInputFlags_Repeat, id))
                by = k & 1 ? 1 : -1;
        }
    }
    if (by) {
        t.value = (std::round(t.value / step) + by) * step;
        t.editing = true;
    }
    value_help(text, sizeof text, v);
    bool nav = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;
    if (ImGui::IsItemHovered() || (nav && !s_help.text)) {
        snprintf(help, sizeof help, "%s", text);
        s_help = { help, nullptr };
    }
    if (t.editing && !ImGui::IsItemActive()) {
        double x = t.value;

        if (!(x >= v.lowest))               // NaN too
            x = v.lowest;
        if (x > v.highest)
            x = v.highest;
        if (v.whole)
            x = std::round(x);
        t.editing = false;
        if (x != m.is[i] && m.changed)
            m.changed(m.ctx, i, x);
    }
    ImGui::PopID();
}

void mods_tab(float left)
{
    float wrap = ImGui::GetContentRegionAvail().x, high = 0.0f;
    int count = ImMin(nv2a_vk_mods_count(), kModsShown);
    char text[1024];
    ImVec2 at;

    s_help = {};
    for (int k = 0; k < count; k++) {
        const NV2aVkMod &m = *nv2a_vk_mod(k);

        if (k)
            gap();
        ImGui::PushID(k);
        row(m.name, false, &at);
        if (!k)
            ImGui::SetItemDefaultFocus();       // for the keyboard
        help_is(m.help, nullptr);
        if (m.help)
            high = ImMax(high, ImGui::CalcTextSize(m.help, nullptr, false, wrap).y);
        for (int i = 0; i < m.count && i < kModValues; i++) {
            mod_value(m, i, s_typed[k][i], left);
            value_help(text, sizeof text, m.values[i]);
            high = ImMax(high, ImGui::CalcTextSize(text, nullptr, false, wrap).y);
        }
        ImGui::PopID();
    }
    ImGui::Separator();
    ImGui::TextDisabled("Mods are turned on and off in the launcher.");
    help_area(high);
}

// The tabs, in the order they are drawn: the settings', then the other menu's. The
// bumpers go round the settings'; Mods is there only when a mod is on.
enum { TAB_BASIC, TAB_ADVANCED, TAB_MODS, TAB_GLITCHES, TAB_DSP, TAB_RUMBLE,
       TAB_FRAMES, TABS };
int s_tab;              // the open one
bool s_back;            // B: shut the menu after this picture
int s_tab_to = -1;      // a bumper's, until it is open

void bumpers(void)
{
    const int count = nv2a_vk_mods_count() ? TAB_MODS + 1 : TAB_MODS;
    int by = int(ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false))
           - int(ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false));

    // In a list, on a slider being moved or with X held they are not for tabs.
    if (!by || ImGui::IsAnyItemActive() || ImGui::IsKeyDown(ImGuiKey_GamepadFaceLeft)
        || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
        return;
    int at = s_tab_to < 0 ? s_tab : s_tab_to;

    if (at >= count)
        at = 0;
    s_tab_to = (at + by + count) % count;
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

void window(int which)
{
    const ImGuiViewport *view = ImGui::GetMainViewport();
    bool settings = which == NV2A_VK_MENU_SETTINGS;
    float em = ImGui::GetFontSize(), left = em * 11.0f, wide = em * 32.0f;
    bool open = true;

    if (s_draft_drop.exchange(false)) {
        drafts_drop();
        typed_drop();
        ImGui::ClosePopupsOverWindow(nullptr, false);   // of when it was shut
    }
    if (wide > view->Size.x - em)
        wide = view->Size.x - em;
    ImGui::SetNextWindowPos(ImVec2(em, em), ImGuiCond_Once);
    ImGui::SetNextWindowSize(ImVec2(wide, 0.0f));       // as high as what is in it
    ImGui::SetNextWindowBgAlpha(0.9f);
    if (ImGui::Begin(settings ? "Settings (" MENU_KEY ")###settings" : "Developer options (F1)###debug",
                     &open, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse)) {
        status();
        if (settings)
            bumpers();
        if (settings && ImGui::BeginTabBar("tabs")) {
            if (tab("Basic", TAB_BASIC)) {
                basic(left);
                ImGui::EndTabItem();
            }
            if (tab("Advanced", TAB_ADVANCED)) {
                advanced(left);
                ImGui::EndTabItem();
            }
            if (nv2a_vk_mods_count() && tab("Mods", TAB_MODS)) {
                mods_tab(left);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        if (!settings && ImGui::BeginTabBar("tabs")) {
            if (tab("Glitches", TAB_GLITCHES)) {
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
            if (tab("Frames", TAB_FRAMES)) {
                frames_tab(left);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        if (settings && ImGui::IsWindowAppearing())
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
        || !(by == BY_PAD ? xbox_PadHoldMs() && xbox_InputPadUsed() : s_key_used.load()))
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
    // The developer options are the mouse's only.
    const int nav = ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    bool settings = s_open == NV2A_VK_MENU_SETTINGS;
    if (settings)
        io.ConfigFlags |= nav;
    else
        io.ConfigFlags &= ~nav;
#ifdef __ANDROID__
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);   // or a quick tap is lost
#endif
    for (i = 0; i < n; i++) {
        switch (e[i].message) {
        case WM_KEYDOWN:
        case WM_KEYUP:
            if (key(e[i].w) != ImGuiKey_None)
                io.AddKeyEvent(key(e[i].w), e[i].message == WM_KEYDOWN);
            break;
        case WM_CHAR:
            io.AddInputCharacterUTF16((ImWchar16)e[i].w);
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
    if (settings)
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
    if (int which = s_open)
        window(which);
    ImGui::PopStyleVar(5);
    ImGui::PopFont();
}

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
    s_draft_drop = true;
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
