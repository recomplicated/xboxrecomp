/*
 * The audio smoke test's Glitches tab (nv2a_vk_audio.h). It only reads: totals,
 * the device queue and the event ring, through the xbox_Audio* calls; the
 * events it keeps are copied on the panel's thread while it is drawn.
 */
#include "nv2a_vk_standin.h"
#include "nv2a_vk_audio.h"
#include "imgui.h"
#if defined(_WIN32)
#include <windows.h>
#else
#include "platform/xbox_winnt.h"
#endif
#include <atomic>
#include <cstdint>
#include <cstdio>

/* src/apu/apu_stats.h, the read side */
extern "C" {
struct XboxAudioEvent { int64_t t_us; int32_t kind; int32_t value; };
int64_t     xbox_AudioNowUs(void);
int         xbox_AudioStatKinds(void);
const char *xbox_AudioStatName(int kind);
const char *xbox_AudioStatHint(int kind);
int         xbox_AudioStatCategory(int kind);
uint32_t    xbox_AudioStatTotal(int kind);
int         xbox_AudioCategories(void);
const char *xbox_AudioCategoryName(int cat);
const char *xbox_AudioCategoryHint(int cat);
int         xbox_AudioQueueMin(void);
int         xbox_AudioQueueHigh(void);
int         xbox_AudioEvents(XboxAudioEvent *out, int max, uint32_t *cursor);
void        xbox_AudioMark(void);
int         xbox_AudioMarkFile(char *buf, int size);
int         xbox_AudioEventText(const XboxAudioEvent *e, char *buf, int size);
int         xbox_AudioEffects(void);        /* src/apu/apu_gp.h, the A/B switch */
void        xbox_AudioEffectsSet(int on);
struct XboxAudioFx {                        /* src/apu/apu_gp.h, the effects */
    uint32_t at, words, delay_bytes, flags;
    int ins, outs, in[8], out[8], changed, updates;
};
const char *xbox_AudioFxChain(void);
int         xbox_AudioFxCount(void);
int         xbox_AudioFxGet(int k, XboxAudioFx *fx);
int         xbox_AudioFxState(int k, uint32_t *words, uint8_t *changed, int max);
int         xbox_AudioFxUpdates(int64_t *ms_ago);
void        xbox_AudioFxLevels(float in_db[32], float out_db[32]);
int         xbox_AudioOutput(float stereo_db[2]);
unsigned    xbox_AudioSetting(void);        /* src/kernel/kernel_xbox.c, XC_AUDIO */
}

/* Without the APU linked in, these stand in: no kinds, no events. */
#define NONE(ret, name, args, value) \
    extern "C" ret name##_none args { return value; } \
    NV2A_VK_STANDIN(ret, name, args)
NONE(int64_t, xbox_AudioNowUs, (void), 0)
NONE(int, xbox_AudioStatKinds, (void), 0)
NONE(const char *, xbox_AudioStatName, (int), "")
NONE(const char *, xbox_AudioStatHint, (int), "")
NONE(int, xbox_AudioStatCategory, (int), 0)
NONE(uint32_t, xbox_AudioStatTotal, (int), 0)
NONE(int, xbox_AudioCategories, (void), 0)
NONE(const char *, xbox_AudioCategoryName, (int), "")
NONE(const char *, xbox_AudioCategoryHint, (int), "")
NONE(int, xbox_AudioQueueMin, (void), -1)
NONE(int, xbox_AudioQueueHigh, (void), 0)
NONE(int, xbox_AudioEvents, (XboxAudioEvent *, int, uint32_t *), 0)
NONE(int, xbox_AudioEventText, (const XboxAudioEvent *, char *buf, int size),
     (size > 0 ? (buf[0] = 0) : 0))
NONE(int, xbox_AudioMarkFile, (char *, int), 0)
NONE(int, xbox_AudioEffects, (void), -1)
extern "C" void xbox_AudioEffectsSet_none(int) {}
NV2A_VK_STANDIN(void, xbox_AudioEffectsSet, (int))
NONE(const char *, xbox_AudioFxChain, (void), nullptr)
NONE(int, xbox_AudioFxCount, (void), 0)
NONE(int, xbox_AudioFxGet, (int, XboxAudioFx *), 0)
NONE(int, xbox_AudioFxState, (int, uint32_t *, uint8_t *, int), 0)
NONE(int, xbox_AudioFxUpdates, (int64_t *), 0)
extern "C" void xbox_AudioFxLevels_none(float *, float *) {}
NV2A_VK_STANDIN(void, xbox_AudioFxLevels, (float *, float *))
NONE(int, xbox_AudioOutput, (float *), 2)
NONE(unsigned, xbox_AudioSetting, (void), 0)
extern "C" void xbox_AudioMark_none(void) {}
NV2A_VK_STANDIN(void, xbox_AudioMark, (void))
#undef NONE

namespace {

/* apu_stats.h's categories, by number */
enum { CAT_HOST, CAT_TIMING, CAT_TITLE, CAT_STREAM, CAT_SIGNAL, CAT_MARK, CATS };

const ImVec4 kClean(0.45f, 0.85f, 0.45f, 1.0f);
const ImVec4 kCause(1.0f, 0.75f, 0.3f, 1.0f);
const ImVec4 kHeard(1.0f, 0.45f, 0.4f, 1.0f);
const ImVec4 kMark(0.6f, 0.75f, 1.0f, 1.0f);

/* red for what is heard, amber for what may cause it */
const ImVec4 &colour(int c)
{
    return c == CAT_MARK ? kMark : c == CAT_SIGNAL || c == CAT_HOST ? kHeard : kCause;
}

std::atomic<uint64_t> s_marked_at;              // GetTickCount64 of the last Pause

/* The events read so far, the last HISTORY of them (panel thread). */
const unsigned HISTORY = 8192;
XboxAudioEvent s_ev[HISTORY];
unsigned s_n;                                   // read in all; s_ev[i % HISTORY]
uint32_t s_cursor;
int s_window;                                   // 0 the last minute, 1 the last mark, 2 the run

void pull(void)
{
    XboxAudioEvent got[256];
    int n;

    while ((n = xbox_AudioEvents(got, 256, &s_cursor)) > 0)
        for (int i = 0; i < n; i++)
            s_ev[s_n++ % HISTORY] = got[i];
}

const XboxAudioEvent &ev(unsigned i) { return s_ev[i % HISTORY]; }
unsigned first(void) { return s_n > HISTORY ? s_n - HISTORY : 0; }

/* the last mark's time, 0 none */
int64_t last_mark(void)
{
    for (unsigned i = s_n; i-- > first();)
        if (xbox_AudioStatCategory(ev(i).kind) == CAT_MARK)
            return ev(i).t_us;
    return 0;
}

/* The span the tab looks at: [from, to]; false, nothing to look at. */
bool span(int64_t now, int64_t *from, int64_t *to)
{
    int64_t m;

    switch (s_window) {
    case 0:
        *from = now - 60000000;
        *to = now;
        return true;
    case 1:
        if (!(m = last_mark()))
            return false;
        *from = m - 10000000;                   // what the mark's WAV holds
        *to = m + 1000000;
        return true;
    default:
        *from = s_n ? ev(first()).t_us : now;
        *to = now;
        return true;
    }
}

void tip(const char *text)
{
    if (*text && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)
        && ImGui::BeginTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

/* How often each kind fired in the span; the whole run from the totals. */
const int KINDS = 32;
unsigned s_count[KINDS];

void count(int64_t from, int64_t to, bool whole)
{
    for (int k = 0; k < KINDS; k++)
        s_count[k] = whole && k < xbox_AudioStatKinds() ? xbox_AudioStatTotal(k) : 0;
    for (unsigned i = first(); i < s_n && !whole; i++)
        if (ev(i).t_us >= from && ev(i).t_us <= to && ev(i).kind >= 0 && ev(i).kind < KINDS)
            s_count[ev(i).kind]++;
}

void times(unsigned n, const ImVec4 &fired)
{
    if (n)
        ImGui::TextColored(fired, "%u", n);
    else
        ImGui::TextColored(kClean, "clean");
}

/* A row per category, which opens to its kinds. */
void tally(const char *id, const int *cats, int n)
{
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingFixedFit))
        return;
    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 11.0f);
    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch);
    for (int i = 0; i < n; i++) {
        int c = cats[i], kinds = xbox_AudioStatKinds();
        unsigned sum = 0;
        for (int k = 0; k < kinds && k < KINDS; k++)
            if (xbox_AudioStatCategory(k) == c)
                sum += s_count[k];
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        bool open = ImGui::TreeNodeEx(xbox_AudioCategoryName(c), ImGuiTreeNodeFlags_SpanAvailWidth);
        tip(xbox_AudioCategoryHint(c));
        ImGui::TableNextColumn();
        times(sum, colour(c));
        if (!open)
            continue;
        for (int k = 0; k < kinds && k < KINDS; k++) {
            if (xbox_AudioStatCategory(k) != c)
                continue;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(xbox_AudioStatName(k));
            tip(xbox_AudioStatHint(k));
            ImGui::TableNextColumn();
            times(s_count[k], colour(c));
        }
        ImGui::TreePop();
    }
    ImGui::EndTable();
}

/* A row per category, a tick per event, over [from, to]. */
void timeline(int64_t from, int64_t to)
{
    float em = ImGui::GetFontSize(), row = em * 0.9f, label = em * 7.0f;
    float wide = ImGui::GetContentRegionAvail().x - label;
    int cats = xbox_AudioCategories();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 at = ImGui::GetCursorScreenPos();
    ImU32 line = ImGui::GetColorU32(ImGuiCol_Separator), text = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    double per = to > from ? wide / double(to - from) : 0.0;

    if (cats > CATS)
        cats = CATS;
    if (wide < em * 4.0f || !cats)
        return;
    ImGui::Dummy(ImVec2(label + wide, row * cats + em));
    for (int c = 0; c < cats; c++) {
        float y = at.y + row * c;
        dl->AddText(ImGui::GetFont(), em * 0.75f, ImVec2(at.x, y), text, xbox_AudioCategoryName(c));
        dl->AddLine(ImVec2(at.x + label, y + row * 0.5f), ImVec2(at.x + label + wide, y + row * 0.5f),
                    line);
    }
    for (unsigned i = first(); i < s_n; i++) {
        const XboxAudioEvent &e = ev(i);
        int c = xbox_AudioStatCategory(e.kind);
        if (e.t_us < from || e.t_us > to || c < 0 || c >= cats)
            continue;
        float x = at.x + label + float((e.t_us - from) * per), y = at.y + row * c;
        dl->AddRectFilled(ImVec2(x - 1.0f, y + 1.0f), ImVec2(x + 1.0f, y + row - 1.0f),
                          ImGui::GetColorU32(colour(c)));
    }
    char ends[32];
    snprintf(ends, sizeof ends, "%.0f s", (to - from) / 1e6);
    dl->AddText(ImGui::GetFont(), em * 0.75f, ImVec2(at.x + label, at.y + row * cats), text, ends);
    dl->AddText(ImGui::GetFont(), em * 0.75f,
                ImVec2(at.x + label + wide - ImGui::CalcTextSize("now").x * 0.75f, at.y + row * cats),
                text, s_window == 1 ? "mark +1 s" : "now");
}

/* The latest events in the span, newest first. */
void latest(int64_t from, int64_t to, int64_t now)
{
    const int SHOWN = 10;
    int shown = 0;

    if (!ImGui::BeginTable("latest", 3, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg))
        return;
    ImGui::TableSetupColumn("ago", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 4.0f);
    ImGui::TableSetupColumn("kind", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 6.5f);
    ImGui::TableSetupColumn("what", ImGuiTableColumnFlags_WidthStretch);
    for (unsigned i = s_n; i-- > first() && shown < SHOWN;) {
        const XboxAudioEvent &e = ev(i);
        char what[160];
        if (e.t_us < from || e.t_us > to)
            continue;
        shown++;
        xbox_AudioEventText(&e, what, sizeof what);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text("%.1f s", (now - e.t_us) / 1e6);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(xbox_AudioStatName(e.kind));
        tip(xbox_AudioStatHint(e.kind));
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(what);
    }
    ImGui::EndTable();
    if (!shown)
        ImGui::TextDisabled("No events.");
}

/* The sound ahead of the device: under one of its buffers (512 samples by
 * default) it is about to run out. */
void buffered(void)
{
    int lo = xbox_AudioQueueMin(), hi = xbox_AudioQueueHigh();

    if (lo < 0) {
        ImGui::TextDisabled("Sound buffered: nothing played yet");
        return;
    }
    ImGui::Text("Sound buffered: up to %.0f ms, lowest", hi / 48.0);
    tip("Sound already made and waiting for the device. The lowest is of the last second; at 0 the "
        "device runs dry and you hear a gap.");
    ImGui::SameLine();
    ImGui::TextColored(lo < 512 ? kCause : kClean, "%.0f ms", lo / 48.0);
}

/* The DSP tab. Mixbin roles are DirectSound's: 6-9 feed the crosstalk
 * effect, 10 the I3DL2 reverb, 11 on are free sends. */
void bin_name(int b, char *buf, size_t size)
{
    static const char *const kBins[11] = {
        "front L", "front R", "center", "LFE", "back L", "back R",
        "crosstalk FL", "crosstalk FR", "crosstalk BL", "crosstalk BR", "reverb send" };
    if (b >= 0 && b < 11)
        snprintf(buf, size, "%d %s", b, kBins[b]);
    else
        snprintf(buf, size, "%d send", b);
}

void level(float db)
{
    if (db < -120.0f)
        ImGui::TextDisabled("silent");
    else
        ImGui::Text("%.1f dB", db);
}

void bins_line(const char *what, const int *bins, int n, const float *db)
{
    char name[32];
    ImGui::TextDisabled("%s", what);
    for (int i = 0; i < n; i++) {
        bin_name(bins[i], name, sizeof name);
        ImGui::SameLine();
        if (db[bins[i]] < -120.0f)
            ImGui::TextDisabled("%s (silent)%s", name, i + 1 < n ? "," : "");
        else
            ImGui::Text("%s (%.0f dB)%s", name, db[bins[i]], i + 1 < n ? "," : "");
    }
}

void state_words(int k)
{
    static uint32_t words[4096];
    static uint8_t changed[4096];
    int n = xbox_AudioFxState(k, words, changed, 4096);
    XboxAudioFx fx;

    xbox_AudioFxGet(k, &fx);
    for (int i = 0; i < n; i += 8) {
        ImGui::TextDisabled("X:$%04X", fx.at + i);
        for (int j = i; j < i + 8 && j < n; j++) {
            ImGui::SameLine();
            if (changed[j])
                ImGui::TextColored(kCause, "%06X", words[j]);
            else
                ImGui::Text("%06X", words[j]);
        }
    }
}

/* XC_AUDIO's word, by the dashboard's names */
const char *setting_name(unsigned flags)
{
    if (flags & 0x10000)
        return "Dolby Digital";
    if (flags & 0x20000)
        return "DTS";
    return (flags & 0xFFFF) == 2 ? "Dolby Surround" : (flags & 0xFFFF) == 1 ? "mono" : "stereo";
}

} // namespace

void nv2a_vk_audio_dsp_tab(void)
{
    int fx = xbox_AudioEffects(), n;
    const char *chain = xbox_AudioFxChain();
    float in[32], out[32], heard[2] = { -150.0f, -150.0f };
    int64_t ago;
    int uploads;
    bool six = xbox_AudioOutput(heard) == 6;

    if (fx < 0) {
        ImGui::TextDisabled("No audio in this program.");
        return;
    }
    ImGui::Text("Console setting: %s, %s", setting_name(xbox_AudioSetting()), six ? "6ch" : "2ch");
    tip(six ? "The game reads this setting; Windows gets six channels. They are the speakers below, "
              "untouched; Windows folds them if its device has fewer."
            : "The game reads this setting; Windows gets two channels. Left is front L plus center "
              "and back L, 3 dB lower; right the same with the R ones. "
              "The LFE is left out, as in DirectSound's stereo program.");
    {
        bool on = fx > 0;
        if (ImGui::Checkbox("DSP effects", &on))
            xbox_AudioEffectsSet(on);
        tip("Hear the speakers after the DSP, or only what is sent to them directly, to compare. "
            "The effects keep running either way, so the switch is instant.");
    }
    if (!chain) {
        ImGui::TextDisabled("No effects loaded: the title has not uploaded any yet, or its code "
                            "matched no translated chain (the log says which).");
        if (six)
            ImGui::TextDisabled("Until then all sound is on front L and front R.");
        return;
    }
    ImGui::Text("Chain: %s", chain);
    tip("The title's effects image, translated to C at regen time and matched by its code.");
    uploads = xbox_AudioFxUpdates(&ago);
    if (ago >= 0)
        ImGui::Text("Settings uploads from the game: %d, the last %.1f s ago", uploads, ago / 1000.0);
    else
        ImGui::Text("Settings uploads from the game: none");
    tip("DirectSound uploads an effect's state when the game changes it, e.g. the reverb's "
        "room when the player walks into another space.");
    xbox_AudioFxLevels(in, out);

    ImGui::SeparatorText("Speakers, last half second");
    tip("The console adds every sound into 32 buckets, the mixbins. 0 to 5 are the speakers; the "
        "others are inputs for the effects, which put their result into the speakers. Sent "
        "directly: what sounds put into the speaker themselves. After the DSP: that plus what "
        "came through the effects.");
    if (ImGui::BeginTable("speakers", 3, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
        char name[32];
        float em = ImGui::GetFontSize();
        ImGui::TableSetupColumn("speaker", ImGuiTableColumnFlags_WidthFixed, em * 9.0f);
        ImGui::TableSetupColumn("sent directly", ImGuiTableColumnFlags_WidthFixed, em * 7.0f);
        ImGui::TableSetupColumn(fx > 0 ? "after the DSP" : "after the DSP (not heard)",
                                ImGuiTableColumnFlags_WidthFixed, em * 12.0f);
        ImGui::TableHeadersRow();
        for (int b = 0; b < 6; b++) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            bin_name(b, name, sizeof name);
            if (b == 3 && !six)
                ImGui::TextDisabled("%s (not heard)", name);
            else
                ImGui::TextUnformatted(name);
            ImGui::TableNextColumn();
            level(in[b]);
            ImGui::TableNextColumn();
            level(out[b]);
        }
        ImGui::EndTable();
    }
    if (!six) {
        ImGui::TextUnformatted("Folded to stereo: left");
        ImGui::SameLine();
        level(heard[0]);
        ImGui::SameLine();
        ImGui::TextUnformatted("right");
        ImGui::SameLine();
        level(heard[1]);
    }

    ImGui::SeparatorText("Effects, in the order they run");
    n = xbox_AudioFxCount();
    if (!n)
        ImGui::TextDisabled("This chain's effects are not described: run the game's regen "
                            "(common/tools/regen.sh) with this toolkit.");
    for (int k = 0; k < n; k++) {
        XboxAudioFx f;
        if (!xbox_AudioFxGet(k, &f))
            continue;
        ImGui::PushID(k);
        ImGui::Text("Effect %d", k);
        ImGui::SameLine();
        ImGui::TextDisabled("X:$%X, %u words, flags %06X", f.at, f.words, f.flags);
        ImGui::Indent();
        bins_line("reads", f.in, f.ins, out);
        bins_line("writes", f.out, f.outs, out);
        if (f.delay_bytes)
            ImGui::Text("Delay lines: %u KB, %.2f s of samples", f.delay_bytes / 1024,
                        f.delay_bytes / 4 / 48000.0);
        ImGui::Text("Settings: %d of %u words changed by the game since the first upload, "
                    "%d uploads", f.changed, f.words, f.updates);
        if (ImGui::TreeNode("state", "State words (changed in orange)")) {
            state_words(k);
            ImGui::TreePop();
        }
        ImGui::Unindent();
        ImGui::PopID();
    }
}

void nv2a_vk_audio_mark(void)
{
    xbox_AudioMark();
    s_marked_at = GetTickCount64();
}

int nv2a_vk_audio_notice(void)
{
    uint64_t at = s_marked_at;
    return at && GetTickCount64() - at < 3000;
}

void nv2a_vk_audio_notice_draw(void)
{
    const ImGuiViewport *view = ImGui::GetMainViewport();
    float em = ImGui::GetFontSize();
    char file[600] = "";

    if (!nv2a_vk_audio_notice())
        return;
    ImGui::SetNextWindowPos(ImVec2(view->Size.x - em, em), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.8f);
    if (ImGui::Begin("###audio-mark", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs
                     | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing
                     | ImGuiWindowFlags_NoNav)) {
        switch (xbox_AudioMarkFile(file, sizeof file)) {
        case 1:
            ImGui::Text("Last 10 s of sound saved: %s", file);
            break;
        case -1:
            ImGui::Text("Sound not saved: cannot write %s", file);
            break;
        default:
            ImGui::TextUnformatted("Saving the last 10 s of sound");
        }
    }
    ImGui::End();
}

void nv2a_vk_audio_tab(void)
{
    static const char *const kWindows[3] = { "Last minute", "Around the last save", "Since start" };
    static const int kAudible[] = { CAT_SIGNAL, CAT_HOST };
    static const int kCauses[] = { CAT_TIMING, CAT_TITLE, CAT_STREAM };
    int64_t now = xbox_AudioNowUs(), from, to;

    if (!xbox_AudioStatKinds()) {
        ImGui::TextDisabled("No audio in this program, or RECOMP_AUDIO_STATS=0.");
        return;
    }
    pull();
    if (ImGui::Button("Save last 10 s (Pause)"))
        nv2a_vk_audio_mark();
    tip("Saves the sound as it was played, with the events, the voices and the pad input beside it, "
        "in runs/audio-marks (RECOMP_AUDIO_MARK_DIR). Press Pause in the game just after a glitch.");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 11.0f);
    ImGui::Combo("##window", &s_window, kWindows, 3);
    tip("The time the whole tab looks at. Since start counts everything; the others keep at most "
        "20 of a kind a second.");
    buffered();
    if (!span(now, &from, &to)) {
        ImGui::TextDisabled("Nothing saved yet.");
        return;
    }
    count(from, to, s_window == 2);
    ImGui::SeparatorText("Audible");
    tally("audible", kAudible, 2);
    ImGui::SeparatorText("Possible causes");
    tally("causes", kCauses, 3);
    ImGui::SeparatorText("When");
    timeline(from, to);
    ImGui::SeparatorText("Latest");
    latest(from, to, now);
}
