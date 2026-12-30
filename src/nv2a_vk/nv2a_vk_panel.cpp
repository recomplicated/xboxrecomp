// The performance panel (nv2a_vk_panel.h). A panel at the top right, each graph a
// frame to a pixel, the newest at the right, one above the other: under a peak of the
// first is what caused it.
//   frame time      between pictures handed to the window, old ones sent again too:
//                   level when the pace is even, a peak for a late one, a dip for
//                   one too many; a picture to a pixel
//   CPU / GPU time  the render thread and the GPU, which work at the same time:
//                   whichever is over the line keeps the frame from being on time; and
//                   the thread that makes the Vulkan calls, where there is one
//   late frames     (nv2a_late.h) how late, in the colour of what was to blame
//   stalls          one of the two had to stop for the other, or for something made in
//                   the middle of a frame: empty is good
#include "nv2a_vk_panel.h"
#include "nv2a_vk_font.h"
#include "nv2a_vk_menu.h"
#include "nv2a_vk_audio.h"
#include "nv2a_vk.h"
#include "nv2a_vk_present.h"
#include "../kernel/nv2a_perf.h"
#include "../kernel/nv2a_late.h"
#include "../platform/host_log.h"
#include "imgui.h"
#include "backends/imgui_impl_vulkan.h"
#if defined(_WIN32)
#include <windows.h>
#else
#include "platform/xbox_winnt.h"
#endif
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

// Told apart, beside each other in a graph, by readers with any colour vision;
// for a surface as dark as kGround.
const ImU32 kBlue = IM_COL32(0x39, 0x87, 0xe5, 255), kOrange = IM_COL32(0xd9, 0x59, 0x26, 255);
const ImU32 kAqua = IM_COL32(0x19, 0x9e, 0x70, 255), kYellow = IM_COL32(0xc9, 0x85, 0x00, 255);
const ImU32 kMagenta = IM_COL32(0xd5, 0x51, 0x81, 255);
const ImU32 kGreen = IM_COL32(0x4c, 0xc2, 0x3a, 255), kViolet = IM_COL32(0x90, 0x85, 0xe9, 255);
const ImU32 kRed = IM_COL32(0xe6, 0x67, 0x67, 255), kPale = IM_COL32(0xd8, 0xd8, 0xd8, 255);
const ImU32 kGround = IM_COL32(0x14, 0x14, 0x14, 225), kInk = IM_COL32(0xf0, 0xf0, 0xf0, 255);
const ImU32 kDim = IM_COL32(0xa0, 0xa0, 0xa0, 255), kLine = IM_COL32(255, 255, 255, 80);

// On a small screen with many pixels (Nv2aVkPanel's rows): a share of its height.
const float kHandheldRows = 50.0f;
uint32_t s_scaled_for;
bool s_handheld;

std::atomic<int> s_mode{ -1 };
std::atomic<bool> s_fresh;          // the numbers are another mode's
ImGuiContext *s_ctx;
Nv2aPerfFrame s_f[NV2A_PERF_KEPT];
uint32_t s_n;
Nv2aPerfStats s_now;                // over two seconds, for twice a second
float s_sent[NV2A_PERF_KEPT];       // between all the pictures handed over
uint32_t s_sent_n;
Nv2aPerfPace s_sent_now;            // over two seconds
const uint32_t kLateBehind = 4;     // frames not judged yet: a gap at the right
Nv2aLateFrame s_l[NV2A_LATE_KEPT];
uint32_t s_ln;
ULONGLONG s_summed;
LARGE_INTEGER s_last;

void set_mode(int mode)
{
    s_mode = mode;
    s_fresh = true;
    nv2a_perf_set(mode != NV2A_VK_PANEL_OFF);
}

float cpu(const Nv2aPerfFrame &f)
{
    return f.phase[NV2A_PERF_WORK] + f.phase[NV2A_PERF_CHECKS] + f.phase[NV2A_PERF_UPLOADS]
         + f.phase[NV2A_PERF_SUBMIT] + f.phase[NV2A_PERF_PIPELINES]
         + f.phase[NV2A_PERF_NEW_TEXTURES] + f.phase[NV2A_PERF_BACK];
}

double cpu(const Nv2aPerfStats &s)
{
    return s.phase[NV2A_PERF_WORK] + s.phase[NV2A_PERF_CHECKS] + s.phase[NV2A_PERF_UPLOADS]
         + s.phase[NV2A_PERF_SUBMIT] + s.phase[NV2A_PERF_PIPELINES]
         + s.phase[NV2A_PERF_NEW_TEXTURES] + s.phase[NV2A_PERF_BACK];
}

// Between the title's pictures: those in the window, if the presenter says.
Nv2aPerfPace pace()
{
    const Nv2aPerfStats &s = s_now;

    if (s.shown.n)
        return s.shown;
    Nv2aPerfPace p = { s.frames, s.avg, s.lo, s.hi, s.jitter, s.target, s.hitches };
    return p;
}

void read()
{
    ULONGLONG now = GetTickCount64();

    if (s_fresh.exchange(false))
        s_summed = 0;
    s_n = nv2a_perf_frames(s_f, NV2A_PERF_KEPT);
    s_sent_n = nv2a_perf_sent_times(s_sent, NV2A_PERF_KEPT);
    s_ln = nv2a_late_frames(s_l, NV2A_LATE_KEPT);
    if (s_summed && now - s_summed < nv2a_vk_panel_ms())
        return;
    nv2a_perf_sum(s_f, s_n, 2000.0, &s_now);
    if (!s_now.frames)
        return;
    nv2a_perf_sent_pace(s_sent, s_sent_n, 2000.0, pace().target, &s_sent_now);
    s_summed = now;
}

// What most of the frames that were late in the last two seconds waited for, 0
// for fewer than three of them.
int late_by()
{
    uint32_t count[NV2A_LATE_CAUSES] = {}, all = 0;
    int most = 1;

    for (uint32_t i = s_ln; i > 0 && s_l[s_ln - 1].at - s_l[i - 1].at < 2000000000u; i--)
        if (s_l[i - 1].cause) {
            count[s_l[i - 1].cause]++;
            all++;
        }
    for (int c = 2; c < NV2A_LATE_CAUSES; c++)
        if (count[c] > count[most])
            most = c;
    return all < 3 ? 0 : most;
}

// What keeps frames from coming faster. A frame that waits in FLIP_STALL
// has time to spare, unless it just missed its vblank.
const char *limit()
{
    const double *p = s_now.phase;

    if (int by = late_by())
        return nv2a_late_cause_name(by);
    if (p[NV2A_PERF_HOLD] > s_now.avg * 0.05)  return "pacing";
    if (p[NV2A_PERF_BACK] > s_now.avg * 0.1)   return "GPU readback";
    if (p[NV2A_PERF_GPU] > s_now.avg * 0.1)    return "GPU";
    if (p[NV2A_PERF_VULKAN] > s_now.avg * 0.1) return "Vulkan thread";
    if (p[NV2A_PERF_TITLE] > s_now.avg * 0.1)  return "game";
    return "render thread";
}

struct Stall {
    const char *name;
    ImU32 color;
    int phase;
};

const Stall kStalls[] = {
    { "copy back", kGreen, NV2A_PERF_BACK },
    { "GPU wait", kOrange, NV2A_PERF_GPU },
    { "shaders", kYellow, NV2A_PERF_PIPELINES },
    { "new textures", kMagenta, NV2A_PERF_NEW_TEXTURES },
    { "Vulkan thread", kPale, NV2A_PERF_VULKAN },       // last: only where there is one
};
const int kStallCount = int(sizeof kStalls / sizeof kStalls[0]);

struct Series {
    const char *name;
    ImU32 color;
    double ms;                          // written beside the name
};

struct Panel {
    ImDrawList *dl;
    float em, x, y, w;

    float width(const char *t) const { return ImGui::CalcTextSize(t).x; }

    void text(float at, ImU32 color, const char *t) const
    {
        dl->AddText(ImVec2(std::round(at), std::round(y)), color, t);
    }

    void right(ImU32 color, const char *t) const { text(x + w - width(t), color, t); }

    void key(const Series *s, int n)    // two to a row
    {
        float square = std::round(em * 0.55f);

        for (int k = 0; k < n; k++) {
            float left = std::round(x + (k & 1 ? w / 2.0f : 0.0f));
            float top = std::round(y + (em - square) / 2.0f);
            char t[40];

            snprintf(t, sizeof t, "%s %.1f ms", s[k].name, s[k].ms);
            dl->AddRectFilled(ImVec2(left, top), ImVec2(left + square, top + square), s[k].color);
            text(left + square + em * 0.3f, kInk, t);
            if ((k & 1) || k == n - 1)
                y += em * 1.25f;
        }
        y += em * 0.3f;
    }

    // A graph's name and ground; returns its top.
    float ground(const char *name, const char *note, float h)
    {
        float x0 = std::round(x), y0;

        text(x, kInk, name);
        right(kDim, note);
        y += em * 1.25f;
        y0 = std::round(y);
        dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + std::floor(w), y0 + h),
                          IM_COL32(0, 0, 0, 120));
        return y0;
    }

    void top_ms(double top, float y0) const
    {
        char t[16];

        snprintf(t, sizeof t, "%.0f ms", top);
        dl->AddText(ImVec2(std::round(x) + em * 0.3f, y0 + em * 0.1f), kDim, t);
    }

    void target(double ms, double top, float y0, float h) const
    {
        float x0 = std::round(x), level = std::round(y0 + h - float(ms / top) * h);

        if (ms < top)
            dl->AddRectFilled(ImVec2(x0, level), ImVec2(x0 + std::floor(w), level + 1.0f), kLine);
    }

    // The times as a line, up to `top` ms high; one that is higher reaches it, one
    // below 0 is not known and left out. Each column goes from the time before to its
    // own, so a peak of one frame is as high as it was.
    void curve(const float *ms, uint32_t n, ImU32 color, double top, float y0, float h) const
    {
        uint32_t wide = uint32_t(w), count = n < wide ? n : wide;
        float left = std::round(x) + float(wide - count), was = -1.0f;

        for (uint32_t i = 0; i < count; i++) {
            float v = ms[n - count + i], at = left + float(i), y1;

            if (v < 0.0f)
                continue;
            y1 = std::round(y0 + h - (v < top ? v / float(top) : 1.0f) * h);
            y1 = y1 < y0 + 1.0f ? y0 + 1.0f : y1 > y0 + h - 1.0f ? y0 + h - 1.0f : y1;
            if (was < 0.0f)
                was = y1;
            dl->AddRectFilled(ImVec2(at, (y1 < was ? y1 : was) - 1.0f),
                              ImVec2(at + 1.0f, (y1 > was ? y1 : was) + 1.0f), color);
            was = y1;
        }
    }

    // Each frame's stalls, one on the other, up to `top` ms high; the most of each in
    // a frame shown goes into `most`.
    void stalls(const Nv2aPerfFrame *f, uint32_t n, double top, float y0, float h,
                Series *most) const
    {
        uint32_t wide = uint32_t(w), count = n < wide ? n : wide;
        float left = std::round(x) + float(wide - count);

        for (uint32_t i = 0; i < count; i++) {
            float sum = 0.0f, y1 = y0 + h, at = left + float(i);

            for (int k = 0; k < kStallCount; k++) {
                float ms = f[n - count + i].phase[kStalls[k].phase], y2;

                most[k].ms = ms > most[k].ms ? ms : most[k].ms;
                sum += ms;
                y2 = std::round(y0 + h - (sum < top ? sum / float(top) : 1.0f) * h);
                // Three pixels wide, or its colour could not be told.
                if (y2 < y1)
                    dl->AddRectFilled(ImVec2(at - (i ? 1.0f : 0.0f), y2),
                                      ImVec2(at + (i + 1 < count ? 2.0f : 1.0f), y1),
                                      kStalls[k].color);
                y1 = y2;
            }
        }
    }

    // Frames that were late, as high as they were late, up to `top` ms; below it how
    // many of each kind there are, and the last one in words.
    void late(double top)
    {
        static const ImU32 colors[NV2A_LATE_CAUSES] = { 0, kGreen, kViolet, kBlue, kYellow,
                                                        kOrange, kMagenta, kAqua, kRed, kPale };
        const float h = height();
        const uint32_t wide = uint32_t(w) - kLateBehind, count = s_ln < wide ? s_ln : wide;
        const Nv2aLateFrame *last = nullptr;
        uint32_t of[NV2A_LATE_CAUSES] = {}, all = 0;
        const float square = std::round(em * 0.55f);
        float at = x, y0, left;
        char t[160], more[160];

        for (uint32_t i = s_ln - count; i < s_ln; i++)
            if (s_l[i].cause) {
                last = &s_l[i];
                of[last->cause]++;
                all++;
            }
        snprintf(t, sizeof t, "%u", all);
        y0 = ground("LATE FRAMES", t, h);
        left = std::round(x) + float(wide - count);
        for (uint32_t i = 0; i < count; i++) {
            const Nv2aLateFrame &f = s_l[s_ln - count + i];
            float high = std::round(f.over / float(top) * h);

            if (!f.cause)
                continue;
            high = high < 4.0f ? 4.0f : high > h ? h : high;
            // Three pixels wide, or its colour could not be told.
            dl->AddRectFilled(ImVec2(left + float(i) - (i ? 1.0f : 0.0f), y0 + h - high),
                              ImVec2(left + float(i) + 2.0f, y0 + h), colors[f.cause]);
        }
        top_ms(top, y0);
        y += h + em * 0.35f;
        for (int c = 1; c < NV2A_LATE_CAUSES; c++) {
            float above = std::round(y + (em - square) / 2.0f);

            if (!of[c])
                continue;
            snprintf(t, sizeof t, "%s %u", nv2a_late_cause_name(c), of[c]);
            if (at > x && at + square + em * 0.3f + width(t) > x + w)
                break;
            dl->AddRectFilled(ImVec2(std::round(at), above),
                              ImVec2(std::round(at) + square, above + square), colors[c]);
            text(at + square + em * 0.3f, kInk, t);
            at += square + em * 1.1f + width(t);
        }
        y += em * 1.25f;
        t[0] = more[0] = 0;
        if (last)
            nv2a_late_say(last, t, sizeof t, more, sizeof more);
        text(x, kInk, t);
        y += em * 1.15f;
        text(x, kDim, more);
        y += em * 1.55f;
    }

    float height() const { return std::round(em * 4.5f); }
};

void graphs(Panel &p, int mode)
{
    static float renderer[NV2A_PERF_KEPT], gpu[NV2A_PERF_KEPT], vulkan[NV2A_PERF_KEPT];
    const Nv2aPerfStats &s = s_now;
    const Nv2aPerfPace at = pace();
    const Nv2aPerfPace &sent = s_sent_now;
    const double vblank = nv2a_perf_vblank_ms();
    const double top = 2.0 * (at.target > vblank ? at.target : vblank);
    const float h = p.height();
    const bool own = s.vulkan > 0.0;    // the Vulkan calls have a thread
    const Series slow[3] = { { "render thread", kBlue, cpu(s) }, { "GPU", kOrange, s.gpu },
                             { "Vulkan thread", kViolet, s.vulkan } };
    char t[96];
    float y0;
    Series most[kStallCount];

    snprintf(t, sizeof t, "%.1f fps  %.2f ms", 1000.0 / at.avg, at.avg);
    p.text(p.x, kInk, t);
    snprintf(t, sizeof t, "limit: %s", limit());
    p.right(kInk, t);
    p.y += p.em * 1.7f;

    if (s.skipped)
        snprintf(t, sizeof t, "jitter %.1f  hitches %u  dropped %u", sent.jitter, sent.hitches,
                 s.skipped);
    else
        snprintf(t, sizeof t, "jitter %.1f  hitches %u", sent.jitter, sent.hitches);
    y0 = p.ground("FRAME TIME", t, h);
    p.target(at.target, top, y0, h);
    p.curve(s_sent, s_sent_n, kAqua, top, y0, h);
    p.top_ms(top, y0);
    p.y += h + p.em * 0.7f;
    if (mode < NV2A_VK_PANEL_FULL) {
        p.key(slow, own ? 3 : 2);
        return;
    }

    for (uint32_t i = 0; i < s_n; i++) {
        renderer[i] = cpu(s_f[i]);
        gpu[i] = s_f[i].gpu;
        vulkan[i] = s_f[i].vulkan;
    }
    if (s.gpu_frames)
        snprintf(t, sizeof t, "target %.1f ms", at.target);
    else
        snprintf(t, sizeof t, "no GPU time");
    y0 = p.ground("CPU / GPU TIME", t, h);
    p.target(at.target, top, y0, h);
    p.curve(renderer, s_n, kBlue, top, y0, h);
    p.curve(gpu, s_n, kOrange, top, y0, h);
    if (own)
        p.curve(vulkan, s_n, kViolet, top, y0, h);
    p.top_ms(top, y0);
    p.y += h + p.em * 0.35f;
    p.key(slow, own ? 3 : 2);
    snprintf(t, sizeof t, "drawing %.1f, memory checks %.1f, submits %.1f, uploads %.1f",
             s.phase[NV2A_PERF_WORK], s.phase[NV2A_PERF_CHECKS], s.phase[NV2A_PERF_SUBMIT],
             s.phase[NV2A_PERF_UPLOADS]);
    p.text(p.x, kDim, t);
    p.y += p.em * 1.35f;

    p.late(top);

    for (int k = 0; k < kStallCount; k++)
        most[k] = { kStalls[k].name, kStalls[k].color, 0.0 };
    y0 = p.ground("STALLS", "most in a frame", h);
    p.stalls(s_f, s_n, at.target / 2.0, y0, h, most);
    p.top_ms(at.target / 2.0, y0);
    p.y += h + p.em * 0.35f;
    p.key(most, own ? kStallCount : kStallCount - 1);
}

// The panel's text: the same for every mode, so the graphs are as wide in each, and all
// of them fit a handheld's height. Beside the settings no wider than what they leave.
float panel_text(float w, float h, int mode)
{
    const bool line = mode == NV2A_VK_PANEL_LINE;
    float is = s_handheld ? h / 48.0f : ImGui::GetFontSize();

    if (nv2a_vk_menu_side() > 0.0f)
        is = std::fmin(is, (w - nv2a_vk_menu_side()) / (line ? 31.0f : 26.5f));
    return std::round(is);
}

void panel(float w, int mode)
{
    char t[128];
    Panel p;
    float pad, high, wide;
    ImDrawListSplitter split;

    p.dl = ImGui::GetBackgroundDrawList();      // below every window
    p.em = ImGui::GetFontSize();
    pad = std::round(p.em * 0.6f);
    p.w = std::round(p.em * 24.0f);
    if (!s_now.frames) {
        snprintf(t, sizeof t, "measuring");
    } else if (mode == NV2A_VK_PANEL_LINE) {
        const Nv2aPerfPace at = pace();

        snprintf(t, sizeof t, "%.1f fps  %.2f ms  render thread %.2f  GPU %.2f  jitter %.1f  limit: %s",
                 1000.0 / at.avg, at.avg, cpu(s_now), s_now.gpu, s_sent_now.jitter, limit());
    } else {
        t[0] = 0;
    }
    if (t[0])
        p.w = std::round(p.width(t));
    wide = p.w + 2.0f * pad;
    p.x = std::round(w - wide - pad) + pad;
    p.y = 2.0f * pad;
    split.Split(p.dl, 2);               // the ground goes under what decides its height
    split.SetCurrentChannel(p.dl, 1);
    if (t[0]) {
        p.text(p.x, kInk, t);
        p.y += p.em;
    } else {
        graphs(p, mode);
        p.y -= p.em * 0.4f;
    }
    high = p.y + pad;
    split.SetCurrentChannel(p.dl, 0);
    p.dl->AddRectFilled(ImVec2(p.x - pad, pad), ImVec2(p.x + p.w + pad, high), kGround, 4.0f);
    split.Merge(p.dl);
}

void compile_notice()
{
    float em = ImGui::GetFontSize();
    int done, count;

    float low = ImGui::GetMainViewport()->Size.y - em, side = nv2a_vk_menu_side();

    // Beside the settings at the bottom: the panel is above.
    ImGui::SetNextWindowPos(ImVec2(side + em, side > 0.0f ? low : em), ImGuiCond_Always,
                            ImVec2(0.0f, side > 0.0f ? 1.0f : 0.0f));
    ImGui::SetNextWindowBgAlpha(0.8f);
    if (ImGui::Begin("###compiling", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs
                     | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing
                     | ImGuiWindowFlags_NoNav)) {
        if (nv2a_vk_compiling(&done, &count) && count)
            ImGui::Text("Compiling shaders... %d of %d", done, count);
        else
            ImGui::TextUnformatted("Compiling shaders...");
    }
    ImGui::End();
}

PFN_vkVoidFunction entry(const char *name, void *instance)
{
    return vkGetInstanceProcAddr(static_cast<VkInstance>(instance), name);
}

bool start(const Nv2aVkPanel &p)
{
    ImGui_ImplVulkan_InitInfo info = {};
    VkPipelineRenderingCreateInfo &r = info.PipelineInfoMain.PipelineRenderingCreateInfo;

    if (!ImGui_ImplVulkan_LoadFunctions(VK_API_VERSION_1_3, entry, p.instance))
        return false;
    info.ApiVersion = VK_API_VERSION_1_3;
    info.Instance = p.instance;
    info.PhysicalDevice = p.phys;
    info.Device = p.dev;
    info.QueueFamily = p.family;
    info.Queue = p.queue;
    info.DescriptorPoolSize = 2 * IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE;
    info.MinImageCount = 2;
    info.ImageCount = p.in_flight > 2 ? p.in_flight : 2;
    info.UseDynamicRendering = true;
    r.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    r.colorAttachmentCount = 1;
    r.pColorAttachmentFormats = &p.format;
    return ImGui_ImplVulkan_Init(&info);
}

void draw(ImDrawData *data, VkCommandBuffer cmd)
{
    bool glyphs = false;

    for (const ImTextureData *tex : *data->Textures)
        glyphs |= tex->Status != ImTextureStatus_OK;
    if (glyphs)                         // it submits
        nv2a_vk_present_lock(1);
    ImGui_ImplVulkan_RenderDrawData(data, cmd);
    if (glyphs)
        nv2a_vk_present_unlock(1);
}

}  // namespace

int nv2a_vk_compile_notice(void)
{
    static ULONGLONG since, shown;      // compiling without a break; the note up
    ULONGLONG now = GetTickCount64();
    int done, count;

    if (!nv2a_vk_compiling(&done, &count))
        since = 0;
    else if (!since)
        since = now;
    if (since && now - since >= 300) {
        if (!shown)
            shown = now;
    } else if (shown && now - shown >= 1000) {
        shown = 0;
    }
    return shown != 0;
}

unsigned nv2a_vk_panel_ms(void)
{
    static unsigned ms;

    if (!ms) {
        const char *e = getenv("RECOMP_NV2A_VK_PANEL_MS");

        ms = e && atoi(e) > 0 ? (unsigned)atoi(e) : 500u;
    }
    return ms;
}

int nv2a_vk_panel_mode(void)
{
    if (s_mode < 0) {
        int mode = NV2A_VK_PANEL_OFF, unset = -1;   // RECOMP_NV2A_VK_PANEL: nv2a_vk_settings.c

        if (s_mode.compare_exchange_strong(unset, mode))
            set_mode(mode);
    }
    return s_mode;
}

void nv2a_vk_panel_set(int mode)
{
    if (mode >= NV2A_VK_PANEL_OFF && mode < NV2A_VK_PANEL_MODES && mode != nv2a_vk_panel_mode())
        set_mode(mode);
}

void nv2a_vk_panel_next(void) { set_mode((nv2a_vk_panel_mode() + 1) % NV2A_VK_PANEL_MODES); }

void nv2a_vk_panel_draw(const Nv2aVkPanel *p, VkCommandBuffer cmd, uint32_t w, uint32_t h)
{
    ImGuiContext *was = ImGui::GetCurrentContext();     // a title's renderer may have its own
    int mode = nv2a_vk_panel_mode(), menu = nv2a_vk_menu_open();
    int notice = nv2a_vk_audio_notice(), compiling = nv2a_vk_compile_notice();
    int hint = nv2a_vk_menu_hint(), capture = nv2a_vk_capture_hint();
    LARGE_INTEGER now, hz;
    float size;

    if ((mode == NV2A_VK_PANEL_OFF && !menu && !notice && !compiling && !hint
         && !capture) || !w || !h)
        return;
    if (!s_ctx) {
        s_ctx = ImGui::CreateContext();
        s_scaled_for = 0;
        ImGui::SetCurrentContext(s_ctx);
        ImGui::GetIO().IniFilename = nullptr;
        ImGui::GetIO().LogFilename = nullptr;
        ImGui::GetIO().Fonts->AddFontFromMemoryCompressedTTF(DroidSans_compressed_data,
                                                             DroidSans_compressed_size);
        if (!start(*p)) {
            xbox_HostLog("  [PERF] the panel cannot be drawn\n");
            ImGui::DestroyContext(s_ctx);
            s_ctx = nullptr;
            ImGui::SetCurrentContext(was);
            if (mode != NV2A_VK_PANEL_OFF)
                set_mode(NV2A_VK_PANEL_OFF);
            return;
        }
    }
    ImGui::SetCurrentContext(s_ctx);
    if (mode != NV2A_VK_PANEL_OFF)
        read();
    QueryPerformanceFrequency(&hz);
    QueryPerformanceCounter(&now);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(w), float(h));
    io.DeltaTime = float(double(now.QuadPart - s_last.QuadPart) / double(hz.QuadPart));
    if (!s_last.QuadPart || !(io.DeltaTime > 0.0f))
        io.DeltaTime = 1.0f / 60.0f;
    s_last = now;
    size = float(h) / 100.0f / p->scale;        // the same in a window and on a whole screen
    size = size < 14.0f ? 14.0f : size > 24.0f ? 24.0f : size;
    s_handheld = p->rows > 0.0f;
    if (s_handheld)
        size = float(h) / kHandheldRows / p->scale;
    if (s_handheld && s_scaled_for != h) {      // the images' size follows the picture's
        ImGuiStyle style;
        style.ScaleAllSizes(float(h) / kHandheldRows / 16.0f);
        ImGui::GetStyle() = style;
        s_scaled_for = h;
    }
    ImGui::GetStyle().FontSizeBase = std::round(size * p->scale);
    ImGui_ImplVulkan_NewFrame();
    if (menu)
        nv2a_vk_menu_input(p->rows);
    ImGui::NewFrame();
    if (menu)
        nv2a_vk_menu_draw();
    if (mode != NV2A_VK_PANEL_OFF) {
        ImGui::PushFont(nullptr, panel_text(float(w), float(h), mode));
        panel(float(w), mode);
        ImGui::PopFont();
    }
    if (notice)
        nv2a_vk_audio_notice_draw();
    if (compiling) {
        ImGui::PushFont(nullptr, std::round(ImGui::GetFontSize() * (s_handheld ? 1.5f : 1.0f)));
        compile_notice();
        ImGui::PopFont();
    }
    if (hint)
        nv2a_vk_menu_hint_draw();
    if (capture)
        nv2a_vk_capture_hint_draw();
    ImGui::Render();
    draw(ImGui::GetDrawData(), cmd);
    ImGui::SetCurrentContext(was);
}

void nv2a_vk_panel_stop(void)
{
    ImGuiContext *was = ImGui::GetCurrentContext();

    if (!s_ctx)
        return;
    ImGui::SetCurrentContext(s_ctx);
    ImGui_ImplVulkan_Shutdown();
    ImGui::DestroyContext(s_ctx);
    ImGui::SetCurrentContext(was == s_ctx ? nullptr : was);
    s_ctx = nullptr;
}
