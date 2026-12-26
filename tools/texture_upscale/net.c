/* The texture network over whole sheets (net.h; net.comp). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "net.h"
#include "net_spirv.h"

/* Fetched at run time, so that a computer without Vulkan can be told so. */
#define INSTANCE(F) \
    F(vkEnumeratePhysicalDevices) F(vkGetPhysicalDeviceProperties) \
    F(vkGetPhysicalDeviceMemoryProperties) F(vkGetPhysicalDeviceQueueFamilyProperties) \
    F(vkCreateDevice) F(vkGetDeviceQueue) F(vkCreateShaderModule) F(vkDestroyShaderModule) \
    F(vkCreateComputePipelines) F(vkCreateDescriptorSetLayout) F(vkCreatePipelineLayout) \
    F(vkCreateDescriptorPool) F(vkResetDescriptorPool) F(vkAllocateDescriptorSets) \
    F(vkUpdateDescriptorSets) F(vkCreateCommandPool) F(vkResetCommandPool) \
    F(vkAllocateCommandBuffers) F(vkBeginCommandBuffer) F(vkEndCommandBuffer) \
    F(vkCreateBuffer) F(vkDestroyBuffer) F(vkGetBufferMemoryRequirements) \
    F(vkAllocateMemory) F(vkFreeMemory) F(vkBindBufferMemory) F(vkMapMemory) \
    F(vkCreateFence) F(vkWaitForFences) F(vkResetFences) F(vkQueueSubmit) \
    F(vkCmdPipelineBarrier2) F(vkCmdBindPipeline) F(vkCmdBindDescriptorSets) \
    F(vkCmdPushConstants) F(vkCmdDispatch) F(vkCmdCopyBuffer)
#define ONE(name) static PFN_##name name;
INSTANCE(ONE)
#undef ONE

enum { FEED, FIRST, INTO, TIMES, OUTOF, DRAW, PIPES };
enum { B_IN, B_OUT, B_SHEET, B_LARGER, B_AFTER, B_WEIGHTS, BINDS };
enum { CARD, WRITTEN, READ };           /* where a buffer is: ours to write, or to read */

#define CHANNELS 64u
#define PLACES 36u                      /* Winograd's coefficients of a block */
#define LAYERS_MOST 64u
#define SLICES 8u                       /* a sheet's submissions: a card may not be kept
                                         * from the desktop for long, nor for 2 s at all */
#define ALIGNED(n) (((n) + 255u) & ~(size_t)255u)
#define FIRST_BYTES ALIGNED(9u * 4u * 16u * sizeof(float))
#define TIMES_BYTES ALIGNED(CHANNELS * CHANNELS * sizeof(float))

typedef struct { int32_t side, layer, part; } Push;

typedef struct {
    VkBuffer sheet, larger, picture;    /* the last: larger, where we can read it */
    uint32_t *texels;
    const uint32_t *result;
    VkDescriptorSet conv[2];            /* from features 0 to 1, and back */
    VkDescriptorSet into[2], times, outof[2];   /* from and to features 0 or 1 */
    VkCommandBuffer cmd[SLICES];
    VkFence fence;
} Sheet;

static struct {
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t family, side, layers;
    char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties mem;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkDescriptorPool pool;
    VkCommandPool commands;
    VkPipeline pipe[PIPES];
    float *weights, *after;             /* as the shaders have them */
    size_t weights_bytes, after_bytes;
    Sheet sheet[NET_SHEETS];
} n;

const char *net_gpu(void) { return n.name; }
uint32_t net_side(void) { return n.side; }
uint32_t *net_sheet(uint32_t i) { return n.sheet[i].texels; }

/* ---- the weights --------------------------------------------------------- */

static float half(const uint8_t *p)
{
    const uint32_t h = p[0] | (uint32_t)p[1] << 8, e = h >> 10 & 31u, m = h & 1023u;
    union { uint32_t u; float f; } v;

    if (!e)
        return (h & 0x8000u ? -1.0f : 1.0f) * (float)m / 16777216.0f;
    v.u = (h & 0x8000u) << 16 | (e == 31u ? 255u : e + 112u) << 23 | m << 13;
    return v.f;
}

/* A 3 x 3 kernel as Winograd's 6 x 6 coefficients. */
static void winograd(const float k[9], float out[PLACES])
{
    static const double G[6][3] = {
        { 1 / 4., 0, 0 }, { -1 / 6., -1 / 6., -1 / 6. }, { -1 / 6., 1 / 6., -1 / 6. },
        { 1 / 24., 1 / 12., 1 / 6. }, { 1 / 24., -1 / 12., 1 / 6. }, { 0, 0, 1 }
    };
    double half_way[6][3];
    int a, b, i;

    for (a = 0; a < 6; a++)
        for (b = 0; b < 3; b++)
            for (i = 0, half_way[a][b] = 0; i < 3; i++)
                half_way[a][b] += G[a][i] * k[i * 3 + b];
    for (a = 0; a < 6; a++)
        for (b = 0; b < 6; b++) {
            double v = 0;

            for (i = 0; i < 3; i++)
                v += half_way[a][i] * G[b][i];
            out[a * 6 + b] = (float)v;
        }
}

static size_t weights_at(uint32_t layer, uint32_t part)
{
    return layer ? 4 * FIRST_BYTES + ((size_t)(layer - 1) * PLACES + part) * TIMES_BYTES
                 : part * FIRST_BYTES;
}

/* The file is weights.py's. */
static const char *weights_read(const uint8_t *file, size_t bytes)
{
    static const char bad[] = "upscale.bin is not a network this can run";
    size_t at = 8;
    uint32_t head[2], size[2], layer, o, i, k;

    if (bytes < 8)
        return bad;
    memcpy(head, file, 8);
    if (head[0] != 0x31505558u || head[1] < 2 || head[1] > LAYERS_MOST || (head[1] & 1u))
        return bad;
    n.layers = head[1];
    n.weights_bytes = weights_at(n.layers, 0);
    n.after_bytes = n.layers * 2 * CHANNELS * sizeof(float);
    n.weights = (float *)calloc(1, n.weights_bytes);
    n.after = (float *)calloc(1, n.after_bytes);
    if (!n.weights || !n.after)
        return "no memory";
    for (layer = 0; layer < n.layers; layer++) {
        const uint32_t in = layer ? CHANNELS : 3u, out = layer + 1 < n.layers ? CHANNELS : 48u;
        const size_t count = (size_t)out * in * 9u;
        float *after = n.after + (size_t)layer * 2 * CHANNELS;

        if (bytes - at < 8 + 2 * (count + 2 * out))
            return bad;
        memcpy(size, file + at, 8);
        if (size[0] != in || size[1] != out)
            return bad;
        at += 8;
        for (o = 0; o < out; o++)
            for (i = 0; i < in; i++) {
                /* In a mat4 of 4 channels in (columns) by 4 out (rows). */
                const uint32_t cell = i % 4 * 4 + o % 4;
                float kernel[9], place[PLACES];

                for (k = 0; k < 9; k++)
                    kernel[k] = half(file + at + 2 * (((size_t)o * in + i) * 9u + k));
                if (!layer) {
                    for (k = 0; k < 9; k++)
                        n.weights[weights_at(0, o / 16) / 4 + (k * 4 + o / 4 % 4) * 16 + cell]
                            = kernel[k];
                    continue;
                }
                winograd(kernel, place);
                for (k = 0; k < PLACES; k++)
                    n.weights[weights_at(layer, k) / 4 + (i / 4 * 16 + o / 4) * 16 + cell]
                        = place[k];
            }
        at += 2 * count;
        for (o = 0; o < out; o++) {
            after[o] = half(file + at + 2 * o);
            after[CHANNELS + o] = half(file + at + 2 * (out + o));
        }
        at += 4 * out;
    }
    return at == bytes ? NULL : bad;
}

/* ---- the card ------------------------------------------------------------ */

static const char *device_make(const char *gpu)
{
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ii = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkPhysicalDeviceVulkan13Features v13 = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    VkPhysicalDevice all[16];
    VkQueueFamilyProperties fam[16];
    const HMODULE loader = LoadLibraryA("vulkan-1.dll");
    PFN_vkGetInstanceProcAddr get = NULL;
    PFN_vkCreateInstance create;
    const float one = 1.0f;
    uint32_t count = 16, i, best = 0;
    int most = -1;

    app.apiVersion = VK_API_VERSION_1_3;
    ii.pApplicationInfo = &app;
    if (loader)
        get = (PFN_vkGetInstanceProcAddr)(void (*)(void))GetProcAddress(loader,
                                                                        "vkGetInstanceProcAddr");
    create = get ? (PFN_vkCreateInstance)get(NULL, "vkCreateInstance") : NULL;
    if (!create || create(&ii, NULL, &n.instance) != VK_SUCCESS)
        return "Vulkan is not there: the graphics card needs a newer driver";
#define ONE(name) name = (PFN_##name)get(n.instance, #name);
    INSTANCE(ONE)
#undef ONE
    if (!vkEnumeratePhysicalDevices || vkEnumeratePhysicalDevices(n.instance, &count, all) < 0)
        count = 0;
    for (i = 0; i < count; i++) {
        VkPhysicalDeviceProperties p;
        int score;

        vkGetPhysicalDeviceProperties(all[i], &p);
        if (p.apiVersion < VK_API_VERSION_1_3 || (gpu && !strstr(p.deviceName, gpu)))
            continue;
        score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3
              : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
              : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0 : 1;
        if (score > most) {
            most = score;
            best = i;
        }
    }
    if (most < 0)
        return gpu ? "no such graphics card with Vulkan 1.3"
                   : "no graphics card with Vulkan 1.3";
    n.phys = all[best];
    vkGetPhysicalDeviceProperties(n.phys, &n.props);
    vkGetPhysicalDeviceMemoryProperties(n.phys, &n.mem);
    memcpy(n.name, n.props.deviceName, sizeof n.name);

    /* A queue of its own beside the desktop's, if there is one. */
    count = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(n.phys, &count, fam);
    n.family = count;
    for (i = 0; i < count; i++)
        if ((fam[i].queueFlags & VK_QUEUE_COMPUTE_BIT)
            && (n.family == count || !(fam[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))) {
            n.family = i;
            if (!(fam[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
                break;
        }
    if (n.family == count)
        return "the graphics card has no compute";
    qi.queueFamilyIndex = n.family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &one;
    v13.synchronization2 = 1;
    di.pNext = &v13;
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    if (vkCreateDevice(n.phys, &di, NULL, &n.dev) != VK_SUCCESS)
        return "the graphics card cannot be used";
    vkGetDeviceQueue(n.dev, n.family, 0, &n.queue);
    return NULL;
}

static int pipeline(int which, const uint32_t *code, size_t size)
{
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    VkResult r;

    mi.codeSize = size;
    mi.pCode = code;
    if (vkCreateShaderModule(n.dev, &mi, NULL, &ci.stage.module) != VK_SUCCESS)
        return 0;
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.pName = "main";
    ci.layout = n.layout;
    r = vkCreateComputePipelines(n.dev, VK_NULL_HANDLE, 1, &ci, NULL, &n.pipe[which]);
    vkDestroyShaderModule(n.dev, ci.stage.module, NULL);
    return r == VK_SUCCESS;
}

static const char *programs_make(void)
{
    VkDescriptorSetLayoutBinding b[BINDS];
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPushConstantRange range = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push) };
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkDescriptorPoolSize sizes[2];
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    uint32_t i;

    memset(b, 0, sizeof b);
    for (i = 0; i < BINDS; i++) {
        b[i].binding = i;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        b[i].descriptorType = i == B_WEIGHTS ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC
                                             : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    li.bindingCount = BINDS;
    li.pBindings = b;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &n.set_layout;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &range;
    dpi.maxSets = 7 * NET_SHEETS;
    sizes[0].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    sizes[0].descriptorCount = dpi.maxSets * (BINDS - 1);
    sizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    sizes[1].descriptorCount = dpi.maxSets;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = sizes;
    cpi.queueFamilyIndex = n.family;
    if (vkCreateDescriptorSetLayout(n.dev, &li, NULL, &n.set_layout) != VK_SUCCESS
        || vkCreatePipelineLayout(n.dev, &pli, NULL, &n.layout) != VK_SUCCESS
        || vkCreateDescriptorPool(n.dev, &dpi, NULL, &n.pool) != VK_SUCCESS
        || vkCreateCommandPool(n.dev, &cpi, NULL, &n.commands) != VK_SUCCESS)
        return "the graphics card's driver refuses";
#define CODE(name) net_##name##_spv, sizeof net_##name##_spv
    if (!pipeline(FEED, CODE(feed)) || !pipeline(FIRST, CODE(first))
        || !pipeline(INTO, CODE(into)) || !pipeline(TIMES, CODE(times))
        || !pipeline(OUTOF, CODE(outof)) || !pipeline(DRAW, CODE(draw)))
        return "the graphics card's driver refuses the shaders";
#undef CODE
    return NULL;
}

/* ---- the sheets ---------------------------------------------------------- */

typedef struct { VkBuffer buffer; VkDeviceMemory memory; } Buffer;
#define BUFFERS_MOST 16
static Buffer s_buffer[BUFFERS_MOST];
static uint32_t s_buffers;

static VkBuffer buffer_make(VkDeviceSize bytes, int where, void *map)
{
    static const VkMemoryPropertyFlags want[] = {
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
            | VK_MEMORY_PROPERTY_HOST_CACHED_BIT
    };
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    Buffer *b = &s_buffer[s_buffers];
    VkMemoryRequirements req;
    uint32_t i;

    if (s_buffers == BUFFERS_MOST)
        return VK_NULL_HANDLE;
    memset(b, 0, sizeof *b);
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT
             | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(n.dev, &bi, NULL, &b->buffer) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    s_buffers++;
    vkGetBufferMemoryRequirements(n.dev, b->buffer, &req);
    ai.allocationSize = req.size;
    for (i = 0; i < n.mem.memoryTypeCount; i++)
        if (req.memoryTypeBits >> i & 1
            && (n.mem.memoryTypes[i].propertyFlags & want[where]) == want[where])
            break;
    ai.memoryTypeIndex = i;
    if (i == n.mem.memoryTypeCount
        || vkAllocateMemory(n.dev, &ai, NULL, &b->memory) != VK_SUCCESS
        || vkBindBufferMemory(n.dev, b->buffer, b->memory, 0) != VK_SUCCESS
        || (map && vkMapMemory(n.dev, b->memory, 0, VK_WHOLE_SIZE, 0, (void **)map)
                   != VK_SUCCESS))
        return VK_NULL_HANDLE;
    return b->buffer;
}

static void sheets_free(void)
{
    while (s_buffers) {
        const Buffer *b = &s_buffer[--s_buffers];

        vkDestroyBuffer(n.dev, b->buffer, NULL);
        vkFreeMemory(n.dev, b->memory, NULL);
    }
    vkResetDescriptorPool(n.dev, n.pool, 0);
    vkResetCommandPool(n.dev, n.commands, 0);
}

static VkDescriptorSet set_make(const Sheet *s, VkBuffer in, VkBuffer out, VkBuffer after,
                                VkBuffer weights)
{
    const VkBuffer all[BINDS] = { in, out, s->sheet, s->larger, after, weights };
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkDescriptorBufferInfo bi[BINDS];
    VkWriteDescriptorSet w[BINDS];
    VkDescriptorSet set;
    uint32_t i;

    ai.descriptorPool = n.pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &n.set_layout;
    if (vkAllocateDescriptorSets(n.dev, &ai, &set) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    memset(w, 0, sizeof w);
    for (i = 0; i < BINDS; i++) {
        bi[i].buffer = all[i];
        bi[i].offset = 0;
        bi[i].range = i == B_WEIGHTS ? TIMES_BYTES : VK_WHOLE_SIZE;
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = set;
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = i == B_WEIGHTS ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC
                                             : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[i].pBufferInfo = &bi[i];
    }
    vkUpdateDescriptorSets(n.dev, BINDS, w, 0, NULL);
    return set;
}

/* All before it is done, and seen by all after it. */
static void settle(VkCommandBuffer cmd)
{
    VkMemoryBarrier2 mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    VkDependencyInfo d = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    d.memoryBarrierCount = 1;
    d.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cmd, &d);
}

static void run(VkCommandBuffer cmd, int pipe, VkDescriptorSet set, uint32_t layer,
                uint32_t part, uint32_t x, uint32_t y, uint32_t z)
{
    const Push push = { (int32_t)n.side, (int32_t)layer, (int32_t)part };
    const uint32_t weights = pipe == FIRST || pipe == TIMES
                           ? (uint32_t)weights_at(layer, part) : 0;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, n.pipe[pipe]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, n.layout, 0, 1, &set, 1,
                            &weights);
    vkCmdPushConstants(cmd, n.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    vkCmdDispatch(cmd, x, y, z);
}

static void layer_record(VkCommandBuffer cmd, const Sheet *s, uint32_t layer)
{
    const uint32_t eighth = (n.side + 7) / 8, block = (n.side + 15) / 16;
    const uint32_t blocks = n.side / 4 * (n.side / 4);
    uint32_t i;

    settle(cmd);
    if (!layer) {
        run(cmd, FEED, s->conv[1], 0, 0, eighth, eighth, 1);
        settle(cmd);
        for (i = 0; i < CHANNELS / 16; i++)
            run(cmd, FIRST, s->conv[0], 0, i, eighth, eighth, 1);
        return;
    }
    run(cmd, INTO, s->into[layer & 1], layer, 0, block, block, CHANNELS / 4);
    settle(cmd);
    for (i = 0; i < PLACES; i++)
        run(cmd, TIMES, s->times, layer, i, (blocks + 63) / 64, 1, 1);
    settle(cmd);
    run(cmd, OUTOF, s->outof[~layer & 1], layer, 0, block, block, CHANNELS / 4);
}

static int sheets_make(void)
{
    const VkDeviceSize texels = (VkDeviceSize)n.side * n.side;
    const VkDeviceSize features = texels * CHANNELS * 2;
    const VkDeviceSize coefficients = texels / 16 * PLACES * CHANNELS * 2;
    VkBuffer f[2], c[2], weights, after, staging;
    uint8_t *map;
    uint32_t i, k, layer;

    if (coefficients > n.props.limits.maxStorageBufferRange)
        return 0;
    for (i = 0; i < 2; i++)
        if (!(f[i] = buffer_make(features, CARD, NULL))
            || !(c[i] = buffer_make(coefficients, CARD, NULL)))
            return 0;
    if (!(weights = buffer_make(n.weights_bytes, CARD, NULL))
        || !(staging = buffer_make(n.weights_bytes, WRITTEN, &map)))
        return 0;
    memcpy(map, n.weights, n.weights_bytes);
    if (!(after = buffer_make(n.after_bytes, WRITTEN, &map)))
        return 0;
    memcpy(map, n.after, n.after_bytes);
    for (i = 0; i < NET_SHEETS; i++) {
        Sheet *s = &n.sheet[i];
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };

        if (!(s->sheet = buffer_make(texels * 4, WRITTEN, &s->texels))
            || !(s->larger = buffer_make(texels * 16, CARD, NULL))
            || !(s->picture = buffer_make(texels * 16, READ, &s->result)))
            return 0;
        for (k = 0; k < 2; k++)
            if (!(s->conv[k] = set_make(s, f[k], f[!k], after, weights))
                || !(s->into[k] = set_make(s, f[k], c[0], after, weights))
                || !(s->outof[k] = set_make(s, c[1], f[k], after, weights)))
                return 0;
        if (!(s->times = set_make(s, c[0], c[1], after, weights)))
            return 0;
        ai.commandPool = n.commands;
        ai.commandBufferCount = SLICES;
        if (vkAllocateCommandBuffers(n.dev, &ai, s->cmd) != VK_SUCCESS
            || (!s->fence && vkCreateFence(n.dev, &fi, NULL, &s->fence) != VK_SUCCESS))
            return 0;
        for (k = 0; k < SLICES; k++) {
            VkCommandBuffer cmd = s->cmd[k];

            if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS)
                return 0;
            if (!i && !k) {             /* the first sheet brings the weights, every time */
                VkBufferCopy all = { 0, 0, n.weights_bytes };

                settle(cmd);
                vkCmdCopyBuffer(cmd, staging, weights, 1, &all);
            }
            for (layer = n.layers * k / SLICES; layer < n.layers * (k + 1) / SLICES; layer++)
                layer_record(cmd, s, layer);
            settle(cmd);
            if (k + 1 == SLICES) {      /* an even number of layers ends in features 0 */
                VkBufferCopy all = { 0, 0, texels * 16 };

                run(cmd, DRAW, s->conv[0], 0, 0, (n.side + 7) / 8, (n.side + 7) / 8, 1);
                settle(cmd);
                vkCmdCopyBuffer(cmd, s->larger, s->picture, 1, &all);
                settle(cmd);
            }
            if (vkEndCommandBuffer(cmd) != VK_SUCCESS)
                return 0;
        }
    }
    return 1;
}

const char *net_open(const uint8_t *file, size_t bytes, const char *gpu)
{
    const char *why = weights_read(file, bytes);

    if (!why)
        why = device_make(gpu);
    if (!why)
        why = programs_make();
    if (why)
        return why;
    /* Four tiles of 328 across (prebuild.c), or fewer on a card with less memory. */
    for (n.side = 1312; n.side >= 328; n.side /= 2) {
        if (sheets_make())
            return NULL;
        sheets_free();
    }
    return "the graphics card has too little memory free";
}

int net_go(uint32_t i)
{
    Sheet *s = &n.sheet[i];
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    uint32_t k;

    si.commandBufferCount = 1;
    for (k = 0; k < SLICES; k++) {
        si.pCommandBuffers = &s->cmd[k];
        if (vkQueueSubmit(n.queue, 1, &si, k + 1 == SLICES ? s->fence : VK_NULL_HANDLE)
            != VK_SUCCESS)
            return 0;
    }
    return 1;
}

const uint32_t *net_done(uint32_t i)
{
    Sheet *s = &n.sheet[i];

    return vkWaitForFences(n.dev, 1, &s->fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS
        && vkResetFences(n.dev, 1, &s->fence) == VK_SUCCESS ? s->result : NULL;
}
