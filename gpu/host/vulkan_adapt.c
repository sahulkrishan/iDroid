// SPDX-License-Identifier: GPL-3.0-or-later
// The Vulkan 1.3 adapter of libidroid_vulkan.so (vulkan_shim.c): where IDROID_VULKAN_ADAPT is
// set, a device whose driver reports Vulkan 1.1 or 1.2 is shown to metal2vulkan's runtime as a
// Vulkan 1.3 device, with what 1.3 made core done through the driver's extensions or in here:
//
// - Features and properties: VkPhysicalDeviceVulkan11/12/13Features and ...Properties are
//   answered from the extension structures they were promoted from, and device creation enables
//   those extensions in their place.
// - synchronization2: barriers, submits and timestamps are recorded through their original forms,
//   batching image barriers with matching stages. The synchronization2-only stages and accesses fold
//   into the ones that contain them, and its two layouts (ATTACHMENT_OPTIMAL, READ_ONLY_OPTIMAL)
//   taken as the layout of the image's aspect everywhere a layout is passed.
// - dynamicRendering: a rendering begins a render pass of one subpass made for its attachments
//   (kept by their formats, samples, operations and layouts) and a framebuffer of its views,
//   which the command buffer destroys when it is next begun, reset or freed; a pipeline made for
//   dynamic rendering is made against a render pass of its formats, which Vulkan's render pass
//   compatibility lets it draw in.
// - Extended dynamic state (1 and 2): a pipeline that names such a state is kept as its create
//   information, and drawn through a pipeline made for the state the command buffer has set at
//   that draw (made once for each state, then kept with the pipeline).
// - maintenance4: the device memory requirements of a buffer or image not made yet are those of
//   one made for the question and destroyed.
// - Shaders: SPIR-V of a version above 1.4 is given as 1.4 (VK_KHR_spirv_1_4), with the
//   extensions its capabilities need declared, OpTerminateInvocation as OpKill, and workgroup
//   zero initialization through the native extension or a guarded store and barrier.
//
// - shaderInt64 on ARM's driver: Mali-G78's r38p0 does not report it, yet compiles and runs
//   64-bit integer arithmetic, through 64-bit buffer device addresses too (a compute test of
//   multiplication, division, remainder, shifts and comparisons on the Exynos 2100 returns what the
//   CPU computes), and the Pixel 6's r54p3 for the same GPU reports it. It is reported present,
//   and not asked of the driver at device creation.
//
// - VK_EXT_rasterization_order_attachment_access, listed where the driver lists the ARM
//   extension it was promoted from (the same structures, flags and values) and enabled by that
//   name: metal2vulkan asks for the EXT, and orders its in-place attachment reads (and adds into
//   an R32Float colour that cannot blend) through it.
//
// What the driver does not have and this cannot stand in for (shaderOutputLayer) is reported
// absent, and metal2vulkan's floor decides.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vulkan_adapt.h"

// ---- small things ----

static void say(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    fputs("vulkan_adapt: ", stderr);
    vfprintf(stderr, fmt, a);
    fputc('\n', stderr);
    va_end(a);
}

#define ONCE(...)                     \
    do {                              \
        static int said_;             \
        if (!said_) {                 \
            said_ = 1;                \
            say(__VA_ARGS__);         \
        }                             \
    } while (0)

typedef struct {
    VkStructureType sType;
    void* pNext;
} Header;

static const void* find_in_chain(const void* chain, VkStructureType type) {
    for (const Header* h = chain; h; h = h->pNext)
        if (h->sType == type) return h;
    return NULL;
}

// A map of 64-bit keys (handles) to pointers: open addressing with linear probing.
typedef struct {
    pthread_mutex_t lock;
    uint64_t* keys;
    void** values;
    size_t cap, used;
} Map;

#define MAP_INIT {PTHREAD_MUTEX_INITIALIZER, NULL, NULL, 0, 0}

static size_t hash64(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdull;
    k ^= k >> 33;
    return (size_t)k;
}

static void map_put_locked(Map* m, uint64_t k, void* v);

static void map_grow(Map* m) {
    uint64_t* keys = m->keys;
    void** values = m->values;
    size_t cap = m->cap;
    m->cap = cap ? cap * 2 : 256;
    m->keys = calloc(m->cap, sizeof *m->keys);
    m->values = calloc(m->cap, sizeof *m->values);
    m->used = 0;
    for (size_t i = 0; i < cap; i++)
        if (keys[i]) map_put_locked(m, keys[i], values[i]);
    free(keys);
    free(values);
}

static void map_put_locked(Map* m, uint64_t k, void* v) {
    if ((m->used + 1) * 4 >= m->cap * 3) map_grow(m);
    size_t i = hash64(k) & (m->cap - 1);
    while (m->keys[i] && m->keys[i] != k) i = (i + 1) & (m->cap - 1);
    if (!m->keys[i]) m->used++;
    m->keys[i] = k;
    m->values[i] = v;
}

static void map_put(Map* m, uint64_t k, void* v) {
    if (!k) return;
    pthread_mutex_lock(&m->lock);
    map_put_locked(m, k, v);
    pthread_mutex_unlock(&m->lock);
}

static void* map_get(Map* m, uint64_t k) {
    void* v = NULL;
    if (!k) return NULL;
    pthread_mutex_lock(&m->lock);
    if (m->cap) {
        size_t i = hash64(k) & (m->cap - 1);
        while (m->keys[i]) {
            if (m->keys[i] == k) {
                v = m->values[i];
                break;
            }
            i = (i + 1) & (m->cap - 1);
        }
    }
    pthread_mutex_unlock(&m->lock);
    return v;
}

// Removes k, moving back the entries after it that probed past it.
static void* map_take(Map* m, uint64_t k) {
    void* v = NULL;
    if (!k) return NULL;
    pthread_mutex_lock(&m->lock);
    if (m->cap) {
        size_t i = hash64(k) & (m->cap - 1);
        while (m->keys[i] && m->keys[i] != k) i = (i + 1) & (m->cap - 1);
        if (m->keys[i]) {
            v = m->values[i];
            m->keys[i] = 0;
            m->used--;
            for (size_t j = (i + 1) & (m->cap - 1); m->keys[j]; j = (j + 1) & (m->cap - 1)) {
                uint64_t kj = m->keys[j];
                void* vj = m->values[j];
                m->keys[j] = 0;
                m->used--;
                map_put_locked(m, kj, vj);
            }
        }
    }
    pthread_mutex_unlock(&m->lock);
    return v;
}

#define H(x) ((uint64_t)(uintptr_t)(x))

// A bump allocator for deep copies: each block freed with its owner.
typedef struct Block {
    struct Block* next;
    size_t used, cap;
    _Alignas(16) unsigned char data[];
} Block;

static void* arena_alloc(Block** a, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!*a || (*a)->used + n > (*a)->cap) {
        size_t cap = n > 4096 ? n : 4096;
        Block* b = malloc(sizeof *b + cap);
        b->next = *a;
        b->used = 0;
        b->cap = cap;
        *a = b;
    }
    void* p = (*a)->data + (*a)->used;
    (*a)->used += n;
    memset(p, 0, n);
    return p;
}

static void* arena_dup(Block** a, const void* src, size_t n) {
    if (!src || !n) return NULL;
    void* p = arena_alloc(a, n);
    memcpy(p, src, n);
    return p;
}

static void arena_free(Block* a) {
    while (a) {
        Block* n = a->next;
        free(a);
        a = n;
    }
}

// ---- what the adapter keeps ----

typedef struct Instance {
    VkInstance handle;
    PFN_vkGetInstanceProcAddr gipa;
    int has_adapted;  // -1: unprobed, 0: no adapted physical device, 1: has adapted device
    PFN_vkDestroyInstance DestroyInstance;
    PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
    PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2;
    PFN_vkGetPhysicalDeviceFeatures2 GetPhysicalDeviceFeatures2;
    PFN_vkGetPhysicalDeviceFormatProperties2 GetPhysicalDeviceFormatProperties2;
    PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties;
    PFN_vkCreateDevice CreateDevice;
    PFN_vkGetDeviceProcAddr GetDeviceProcAddr;
} Instance;

typedef struct Physical {
    Instance* instance;
    VkPhysicalDevice handle;
    uint32_t api;  // the driver's own
    int adapted;
    int int64;  // shaderInt64 reported for the driver, which does not report it
    // The device extensions the driver lists.
    VkExtensionProperties* exts;
    uint32_t next;
} Physical;

struct Device;

// The state of extended dynamic state a command buffer has set, as a pipeline variant's key.
typedef struct {
    uint32_t cull, front, topology, restart, discard, bias, depth_test, depth_write, depth_compare,
        stencil_test;
    uint32_t stencil[2][4];  // front, back: fail, pass, depth fail, compare
    uint32_t viewports, scissors;
} State;

enum {
    D_CULL = 1 << 0,
    D_FRONT = 1 << 1,
    D_TOPOLOGY = 1 << 2,
    D_RESTART = 1 << 3,
    D_DISCARD = 1 << 4,
    D_BIAS = 1 << 5,
    D_DEPTH_TEST = 1 << 6,
    D_DEPTH_WRITE = 1 << 7,
    D_DEPTH_COMPARE = 1 << 8,
    D_STENCIL_TEST = 1 << 9,
    D_STENCIL_OP = 1 << 10,
    D_VIEWPORTS = 1 << 11,
    D_SCISSORS = 1 << 12,
};

typedef struct Variant {
    struct Variant* next;
    State key;
    VkPipeline pipeline;
} Variant;

// A pipeline that names extended dynamic state: its create information, kept.
typedef struct Pipe {
    uint32_t magic;
    struct Device* device;
    uint32_t dynamic;  // D_*
    Block* arena;
    VkGraphicsPipelineCreateInfo info;  // deep copy; its dynamic states without the D_ ones
    pthread_mutex_t lock;
    _Atomic(Variant*) variants;
} Pipe;

#define PIPE_MAGIC 0x70697065u

typedef struct Command {
    struct Device* device;
    VkCommandPool pool;
    Pipe* bound;
    VkPipeline bound_real;  // the variant bound last, or 0
    State state;
    uint32_t changed;  // D_* set since the last successful variant lookup
    VkResult failed;   // first deferred pipeline failure in this recording
    int rendering;
    VkFramebuffer* framebuffers;
    uint32_t nframebuffers, capframebuffers;
} Command;

typedef struct Device {
    VkDevice handle;
    Physical* physical;
    PFN_vkGetDeviceProcAddr gdpa;
    pthread_mutex_t lock;
    Map passes;  // key hash -> RenderPassEntry list
    struct PassEntry* pass_list;
    int workgroup_zero;  // VK_KHR_zero_initialize_workgroup_memory enabled on the driver
#define FN(name) PFN_vk##name name;
#include "vulkan_adapt_fns.inc"
#undef FN
} Device;

typedef struct PassEntry {
    struct PassEntry* next;
    size_t len;
    void* key;
    VkRenderPass pass;
} PassEntry;

typedef struct {
    VkFormat format;
    VkSampleCountFlagBits samples;
} ImageFacts;

static PFN_vkGetInstanceProcAddr next_gipa;
static Map instances = MAP_INIT, physicals = MAP_INIT, devices = MAP_INIT, commands = MAP_INIT,
           pipes = MAP_INIT, images = MAP_INIT, views = MAP_INIT;

static int enabled(void) {
    static int on = -1;
    if (on < 0) on = getenv("IDROID_VULKAN_ADAPT") != NULL;
    return on;
}

static int has_ext(const Physical* p, const char* name) {
    for (uint32_t i = 0; i < p->next; i++)
        if (!strcmp(p->exts[i].extensionName, name)) return 1;
    return 0;
}

// Dispatchable handles of one device share its dispatch table pointer, the first word.
static Device* device_of(VkDevice d) { return map_get(&devices, H(d)); }
// Recording a command buffer is externally synchronized. Draws and state setters
// normally use the same one for a whole pass. Invalidate all threads' last lookups
// on free, including implicit frees at pool destruction, before a handle can recur.
static _Atomic uint64_t command_epoch;
static Command* command_of(VkCommandBuffer cb) {
    static _Thread_local struct {
        uint64_t epoch, handle;
        Command* command;
    } last;
    uint64_t epoch = atomic_load_explicit(&command_epoch, memory_order_acquire);
    if (last.epoch == epoch && last.handle == H(cb)) return last.command;
    Command* c = map_get(&commands, H(cb));
    if (c) {
        last.epoch = epoch;
        last.handle = H(cb);
        last.command = c;
    }
    return c;
}

// ---- formats, aspects and layouts ----

static VkImageAspectFlags aspects_of(VkFormat f) {
    switch (f) {
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D32_SFLOAT:
            return VK_IMAGE_ASPECT_DEPTH_BIT;
        case VK_FORMAT_S8_UINT:
            return VK_IMAGE_ASPECT_STENCIL_BIT;
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        default:
            return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

// synchronization2's two layouts as the layout of the aspects they are of.
static VkImageLayout layout_for(VkImageLayout l, VkImageAspectFlags a) {
    int depth = (a & VK_IMAGE_ASPECT_DEPTH_BIT) != 0, stencil = (a & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
    if (l == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL) {
        if (depth && stencil) return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        if (depth) return VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        if (stencil) return VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL;
        return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    if (l == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL) {
        if (depth && stencil) return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        if (depth) return VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
        if (stencil) return VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL;
        return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    return l;
}

static int is_new_layout(VkImageLayout l) {
    return l == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL || l == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
}

static VkImageAspectFlags image_aspects(VkImage image) {
    ImageFacts* f = map_get(&images, H(image));
    return f ? aspects_of(f->format) : VK_IMAGE_ASPECT_COLOR_BIT;
}

static VkImageLayout image_layout(VkImage image, VkImageLayout l) {
    return is_new_layout(l) ? layout_for(l, image_aspects(image)) : l;
}

static ImageFacts view_facts(VkImageView v) {
    ImageFacts* f = map_get(&views, H(v));
    ImageFacts none = {VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT};
    return f ? *f : none;
}

// ---- synchronization2 in synchronization's terms ----

static VkPipelineStageFlags stages1(VkPipelineStageFlags2 s, int src) {
    if (!s) return src ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    VkPipelineStageFlags r = (VkPipelineStageFlags)(s & 0xffffffffull);
    if (s & (VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_RESOLVE_BIT |
             VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT))
        r |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (s & (VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT))
        r |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
    if (s & VK_PIPELINE_STAGE_2_PRE_RASTERIZATION_SHADERS_BIT)
        r |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT |
             VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
    // Stages above bit 31 not named above have no counterpart in this driver.
    if (!r) r = src ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    return r;
}

static VkAccessFlags access1(VkAccessFlags2 a) {
    VkAccessFlags r = (VkAccessFlags)(a & 0xffffffffull);
    if (a & (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT))
        r |= VK_ACCESS_SHADER_READ_BIT;
    if (a & VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT) r |= VK_ACCESS_SHADER_WRITE_BIT;
    return r;
}

static void VKAPI_CALL CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo* dep) {
    Device* d = command_of(cb)->device;
    for (uint32_t i = 0; i < dep->memoryBarrierCount; i++) {
        const VkMemoryBarrier2* b = &dep->pMemoryBarriers[i];
        VkMemoryBarrier m = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, access1(b->srcAccessMask),
                             access1(b->dstAccessMask)};
        d->CmdPipelineBarrier(cb, stages1(b->srcStageMask, 1), stages1(b->dstStageMask, 0),
                              dep->dependencyFlags, 1, &m, 0, NULL, 0, NULL);
    }
    for (uint32_t i = 0; i < dep->bufferMemoryBarrierCount; i++) {
        const VkBufferMemoryBarrier2* b = &dep->pBufferMemoryBarriers[i];
        VkBufferMemoryBarrier m = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, NULL,
                                   access1(b->srcAccessMask), access1(b->dstAccessMask),
                                   b->srcQueueFamilyIndex, b->dstQueueFamilyIndex, b->buffer,
                                   b->offset, b->size};
        d->CmdPipelineBarrier(cb, stages1(b->srcStageMask, 1), stages1(b->dstStageMask, 0),
                              dep->dependencyFlags, 0, NULL, 1, &m, 0, NULL);
    }
    // A pass can transition many textures together. Legacy Vulkan takes one pair of
    // stages per call, so group adjacent equal pairs without widening any dependency.
    VkImageMemoryBarrier batch[16];
    uint32_t count = 0;
    VkPipelineStageFlags src = 0, dst = 0;
    for (uint32_t i = 0; i < dep->imageMemoryBarrierCount; i++) {
        const VkImageMemoryBarrier2* b = &dep->pImageMemoryBarriers[i];
        VkPipelineStageFlags from = stages1(b->srcStageMask, 1), to = stages1(b->dstStageMask, 0);
        if (count && (src != from || dst != to || count == sizeof batch / sizeof *batch)) {
            d->CmdPipelineBarrier(cb, src, dst, dep->dependencyFlags, 0, NULL, 0, NULL, count, batch);
            count = 0;
        }
        src = from;
        dst = to;
        VkImageAspectFlags a = b->subresourceRange.aspectMask;
        batch[count++] = (VkImageMemoryBarrier){
            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, access1(b->srcAccessMask),
            access1(b->dstAccessMask), layout_for(b->oldLayout, a), layout_for(b->newLayout, a),
            b->srcQueueFamilyIndex, b->dstQueueFamilyIndex, b->image, b->subresourceRange};
    }
    if (count)
        d->CmdPipelineBarrier(cb, src, dst, dep->dependencyFlags, 0, NULL, 0, NULL, count, batch);
    if (!dep->memoryBarrierCount && !dep->bufferMemoryBarrierCount && !dep->imageMemoryBarrierCount)
        d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, dep->dependencyFlags, 0, NULL,
                              0, NULL, 0, NULL);
}

static VkPipelineStageFlagBits one_stage(VkPipelineStageFlags2 s) {
    VkPipelineStageFlags f = stages1(s, 0);
    if (f & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) return VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    if (f & VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT) return VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    for (int b = 31; b >= 0; b--)
        if (f & (1u << b)) return (VkPipelineStageFlagBits)(1u << b);
    return VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
}

static void VKAPI_CALL CmdWriteTimestamp2(VkCommandBuffer cb, VkPipelineStageFlags2 stage,
                                          VkQueryPool pool, uint32_t query) {
    command_of(cb)->device->CmdWriteTimestamp(cb, one_stage(stage), pool, query);
}

static Map queues = MAP_INIT;

static VkResult VKAPI_CALL QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2* s,
                                        VkFence fence) {
    Device* d = map_get(&queues, H(q));
    if (!n) return d->QueueSubmit(q, 0, NULL, fence);
    // A normal submission fits on the stack. Larger batches share one allocation
    // per array, with each submit pointing into its own slice.
    size_t waits = 0, signals = 0, commands_count = 0;
    for (uint32_t i = 0; i < n; i++) {
        waits += s[i].waitSemaphoreInfoCount;
        signals += s[i].signalSemaphoreInfoCount;
        commands_count += s[i].commandBufferInfoCount;
    }
    VkSubmitInfo local_subs[4];
    VkTimelineSemaphoreSubmitInfo local_tl[4];
    VkSemaphore local_sem[16];
    VkPipelineStageFlags local_stages[16];
    uint64_t local_values[16];
    VkCommandBuffer local_cmd[8];
    const size_t sems = waits + signals;
#define ARRAY(local, count) ((count) <= sizeof(local) / sizeof *(local) ? (local) : calloc(count, sizeof *(local)))
    VkSubmitInfo* subs = ARRAY(local_subs, n);
    VkTimelineSemaphoreSubmitInfo* tl = ARRAY(local_tl, n);
    VkSemaphore* sem = ARRAY(local_sem, sems);
    VkPipelineStageFlags* stages = ARRAY(local_stages, waits);
    uint64_t* values = ARRAY(local_values, sems);
    VkCommandBuffer* cmd = ARRAY(local_cmd, commands_count);
#undef ARRAY
    VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (!subs || !tl || !sem || !stages || !values || !cmd) goto done;
    size_t si = 0, wi = 0, ci = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t w = s[i].waitSemaphoreInfoCount, c = s[i].commandBufferInfoCount,
                 g = s[i].signalSemaphoreInfoCount;
        VkSemaphore *ws = sem + si, *ss = ws + w;
        VkPipelineStageFlags* wm = stages + wi;
        uint64_t *wv = values + si, *sv = wv + w;
        VkCommandBuffer* cbs = cmd + ci;
        si += (size_t)w + g;
        wi += w;
        ci += c;
        for (uint32_t j = 0; j < w; j++) {
            ws[j] = s[i].pWaitSemaphoreInfos[j].semaphore;
            wm[j] = stages1(s[i].pWaitSemaphoreInfos[j].stageMask, 0);
            wv[j] = s[i].pWaitSemaphoreInfos[j].value;
        }
        for (uint32_t j = 0; j < c; j++) cbs[j] = s[i].pCommandBufferInfos[j].commandBuffer;
        for (uint32_t j = 0; j < g; j++) {
            ss[j] = s[i].pSignalSemaphoreInfos[j].semaphore;
            sv[j] = s[i].pSignalSemaphoreInfos[j].value;
        }
        tl[i] = (VkTimelineSemaphoreSubmitInfo){VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                                                NULL, w, wv, g, sv};
        subs[i] = (VkSubmitInfo){VK_STRUCTURE_TYPE_SUBMIT_INFO, &tl[i], w, ws, wm, c, cbs, g, ss};
    }
    r = d->QueueSubmit(q, n, subs, fence);
done:
    if (cmd != local_cmd) free(cmd);
    if (values != local_values) free(values);
    if (stages != local_stages) free(stages);
    if (sem != local_sem) free(sem);
    if (tl != local_tl) free(tl);
    if (subs != local_subs) free(subs);
    return r;
}

// ---- layouts in the commands that take them ----

static void VKAPI_CALL CmdCopyImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst,
                                    VkImageLayout dl, uint32_t n, const VkImageCopy* r) {
    command_of(cb)->device->CmdCopyImage(cb, src, image_layout(src, sl), dst, image_layout(dst, dl),
                                         n, r);
}

static void VKAPI_CALL CmdBlitImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst,
                                    VkImageLayout dl, uint32_t n, const VkImageBlit* r,
                                    VkFilter f) {
    command_of(cb)->device->CmdBlitImage(cb, src, image_layout(src, sl), dst, image_layout(dst, dl),
                                         n, r, f);
}

static void VKAPI_CALL CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer src, VkImage dst,
                                            VkImageLayout dl, uint32_t n,
                                            const VkBufferImageCopy* r) {
    command_of(cb)->device->CmdCopyBufferToImage(cb, src, dst, image_layout(dst, dl), n, r);
}

static void VKAPI_CALL CmdCopyImageToBuffer(VkCommandBuffer cb, VkImage src, VkImageLayout sl,
                                            VkBuffer dst, uint32_t n, const VkBufferImageCopy* r) {
    command_of(cb)->device->CmdCopyImageToBuffer(cb, src, image_layout(src, sl), dst, n, r);
}

static void VKAPI_CALL CmdClearColorImage(VkCommandBuffer cb, VkImage image, VkImageLayout l,
                                          const VkClearColorValue* c, uint32_t n,
                                          const VkImageSubresourceRange* r) {
    command_of(cb)->device->CmdClearColorImage(cb, image, image_layout(image, l), c, n, r);
}

static void VKAPI_CALL CmdClearDepthStencilImage(VkCommandBuffer cb, VkImage image,
                                                 VkImageLayout l,
                                                 const VkClearDepthStencilValue* c, uint32_t n,
                                                 const VkImageSubresourceRange* r) {
    command_of(cb)->device->CmdClearDepthStencilImage(cb, image, image_layout(image, l), c, n, r);
}

static void VKAPI_CALL CmdResolveImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl,
                                       VkImage dst, VkImageLayout dl, uint32_t n,
                                       const VkImageResolve* r) {
    command_of(cb)->device->CmdResolveImage(cb, src, image_layout(src, sl), dst,
                                            image_layout(dst, dl), n, r);
}

static int needs_layout_copy(const VkWriteDescriptorSet* w) {
    switch (w->descriptorType) {
    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
    case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
        for (uint32_t j = 0; j < w->descriptorCount; j++)
            if (is_new_layout(w->pImageInfo[j].imageLayout)) return 1;
        break;
    default: break;
    }
    return 0;
}

static VkDescriptorImageInfo* translate_descriptor_images(VkWriteDescriptorSet* write,
                                                          VkDescriptorImageInfo* next) {
    const VkDescriptorImageInfo* src = write->pImageInfo;
    write->pImageInfo = next;
    for (uint32_t j = 0; j < write->descriptorCount; j++, next++) {
        *next = src[j];
        if (is_new_layout(next->imageLayout))
            next->imageLayout = layout_for(next->imageLayout, aspects_of(view_facts(next->imageView).format));
    }
    return next;
}

static void VKAPI_CALL UpdateDescriptorSets(VkDevice dev, uint32_t nw,
                                            const VkWriteDescriptorSet* w, uint32_t nc,
                                            const VkCopyDescriptorSet* c) {
    Device* d = device_of(dev);
    // Only image descriptors use imageLayout. Other descriptor types may leave
    // pImageInfo unspecified. Count just the arrays that need translating.
    size_t images_needed = 0;
    uint64_t translated = 0;
    const int use_mask = nw <= 64;
    for (uint32_t i = 0; i < nw; i++) {
        if (!needs_layout_copy(&w[i])) continue;
        images_needed += w[i].descriptorCount;
        if (use_mask) translated |= UINT64_C(1) << i;
    }
    if (!images_needed) {
        d->UpdateDescriptorSets(dev, nw, w, nc, c);
        return;
    }
    VkWriteDescriptorSet local_writes[16];
    VkDescriptorImageInfo local_images[32];
    VkWriteDescriptorSet* ws = nw <= 16 ? local_writes : malloc(nw * sizeof *ws);
    VkDescriptorImageInfo* infos = images_needed <= 32 ? local_images : malloc(images_needed * sizeof *infos);
    memcpy(ws, w, nw * sizeof *ws);
    VkDescriptorImageInfo* next = infos;
    if (use_mask) {
        // The count pass already found these writes. Do not scan unchanged
        // writes or their image arrays again on the way to the driver.
        while (translated) {
            unsigned i = (unsigned)__builtin_ctzll(translated);
            translated &= translated - 1;
            next = translate_descriptor_images(&ws[i], next);
        }
    } else {
        for (uint32_t i = 0; i < nw; i++)
            if (needs_layout_copy(&w[i])) next = translate_descriptor_images(&ws[i], next);
    }
    d->UpdateDescriptorSets(dev, nw, ws, nc, c);
    if (infos != local_images) free(infos);
    if (ws != local_writes) free(ws);
}

// ---- images and views: their formats and samples ----

static VkResult VKAPI_CALL CreateImage(VkDevice dev, const VkImageCreateInfo* info,
                                       const VkAllocationCallbacks* a, VkImage* out) {
    VkResult r = device_of(dev)->CreateImage(dev, info, a, out);
    if (r == VK_SUCCESS) {
        ImageFacts* f = malloc(sizeof *f);
        f->format = info->format;
        f->samples = info->samples;
        map_put(&images, H(*out), f);
    }
    return r;
}

static void VKAPI_CALL DestroyImage(VkDevice dev, VkImage image, const VkAllocationCallbacks* a) {
    free(map_take(&images, H(image)));
    device_of(dev)->DestroyImage(dev, image, a);
}

static VkResult VKAPI_CALL CreateImageView(VkDevice dev, const VkImageViewCreateInfo* info,
                                           const VkAllocationCallbacks* a, VkImageView* out) {
    VkResult r = device_of(dev)->CreateImageView(dev, info, a, out);
    if (r == VK_SUCCESS) {
        ImageFacts* f = malloc(sizeof *f);
        ImageFacts* of = map_get(&images, H(info->image));
        f->format = info->format;
        f->samples = of ? of->samples : VK_SAMPLE_COUNT_1_BIT;
        map_put(&views, H(*out), f);
    }
    return r;
}

static void VKAPI_CALL DestroyImageView(VkDevice dev, VkImageView v,
                                        const VkAllocationCallbacks* a) {
    free(map_take(&views, H(v)));
    device_of(dev)->DestroyImageView(dev, v, a);
}

// ---- render passes: the runtime's own, and dynamic rendering's ----

// A render pass of the runtime's own, with synchronization2's layouts made the aspect's, and a
// subpass dependency's VkMemoryBarrier2 made its own masks.
static VkResult VKAPI_CALL CreateRenderPass2(VkDevice dev, const VkRenderPassCreateInfo2* info,
                                             const VkAllocationCallbacks* a, VkRenderPass* out) {
    Device* d = device_of(dev);
    VkRenderPassCreateInfo2 c = *info;
    VkAttachmentDescription2* at = malloc((info->attachmentCount + 1) * sizeof *at);
    for (uint32_t i = 0; i < info->attachmentCount; i++) {
        at[i] = info->pAttachments[i];
        VkImageAspectFlags as = aspects_of(at[i].format);
        at[i].initialLayout = layout_for(at[i].initialLayout, as);
        at[i].finalLayout = layout_for(at[i].finalLayout, as);
    }
    c.pAttachments = at;
    VkSubpassDescription2* sp = malloc((info->subpassCount + 1) * sizeof *sp);
    VkAttachmentReference2** refs = calloc(info->subpassCount + 1, sizeof *refs);
    for (uint32_t i = 0; i < info->subpassCount; i++) {
        const VkSubpassDescription2* s = &info->pSubpasses[i];
        sp[i] = *s;
        uint32_t nc = s->colorAttachmentCount, total = s->inputAttachmentCount + nc * 2 + 1;
        VkAttachmentReference2* r = refs[i] = calloc(total, sizeof *r);
        uint32_t k = 0;
#define FIX(field, count)                                                                     \
    if (s->field) {                                                                           \
        VkAttachmentReference2* base = r + k;                                                 \
        for (uint32_t j = 0; j < (count); j++, k++) {                                         \
            r[k] = s->field[j];                                                               \
            if (r[k].attachment != VK_ATTACHMENT_UNUSED && r[k].attachment < info->attachmentCount) \
                r[k].layout = layout_for(r[k].layout,                                         \
                                         aspects_of(info->pAttachments[r[k].attachment].format)); \
        }                                                                                     \
        sp[i].field = base;                                                                   \
    }
        FIX(pInputAttachments, s->inputAttachmentCount)
        FIX(pColorAttachments, nc)
        FIX(pResolveAttachments, nc)
        FIX(pDepthStencilAttachment, 1)
#undef FIX
    }
    c.pSubpasses = sp;
    VkSubpassDependency2* dp = malloc((info->dependencyCount + 1) * sizeof *dp);
    for (uint32_t i = 0; i < info->dependencyCount; i++) {
        dp[i] = info->pDependencies[i];
        const VkMemoryBarrier2* b = find_in_chain(dp[i].pNext, VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
        if (b) {
            dp[i].srcStageMask = stages1(b->srcStageMask, 1);
            dp[i].dstStageMask = stages1(b->dstStageMask, 0);
            dp[i].srcAccessMask = access1(b->srcAccessMask);
            dp[i].dstAccessMask = access1(b->dstAccessMask);
            dp[i].pNext = NULL;  // the only structure the runtime chains there
        }
    }
    c.pDependencies = dp;
    VkResult r = d->CreateRenderPass2(dev, &c, a, out);
    for (uint32_t i = 0; i < info->subpassCount; i++) free(refs[i]);
    free(refs);
    free(sp);
    free(at);
    free(dp);
    return r;
}

// The key a render pass of dynamic rendering is kept by: its attachment descriptions and how the
// subpass refers to them, as plain words.
typedef struct {
    uint32_t colors, has_depth, view_mask, samples;
    struct {
        uint32_t format, load, store, layout, resolve_mode, resolve_layout;
    } c[8];
    struct {
        uint32_t format, load, store, layout, sload, sstore, resolve_mode, resolve_layout;
    } ds;
} PassKey;

static VkRenderPass pass_for(Device* d, const PassKey* k) {
    pthread_mutex_lock(&d->lock);
    for (PassEntry* e = d->pass_list; e; e = e->next)
        if (!memcmp(e->key, k, sizeof *k)) {
            pthread_mutex_unlock(&d->lock);
            return e->pass;
        }
    VkAttachmentDescription2 at[18];
    VkAttachmentReference2 color[8], resolve[8], depth, dresolve;
    uint32_t n = 0;
    int any_resolve = 0;
    for (uint32_t i = 0; i < k->colors; i++) {
        if (k->c[i].format == VK_FORMAT_UNDEFINED) {
            color[i] = (VkAttachmentReference2){VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL,
                                                VK_ATTACHMENT_UNUSED};
            continue;
        }
        VkImageLayout l = layout_for(k->c[i].layout, VK_IMAGE_ASPECT_COLOR_BIT);
        at[n] = (VkAttachmentDescription2){VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0,
                                           k->c[i].format, k->samples, k->c[i].load, k->c[i].store,
                                           VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                           VK_ATTACHMENT_STORE_OP_DONT_CARE, l, l};
        color[i] = (VkAttachmentReference2){VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, n++, l,
                                            VK_IMAGE_ASPECT_COLOR_BIT};
    }
    for (uint32_t i = 0; i < k->colors; i++) {
        resolve[i] = (VkAttachmentReference2){VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL,
                                              VK_ATTACHMENT_UNUSED};
        if (k->c[i].format == VK_FORMAT_UNDEFINED || !k->c[i].resolve_mode) continue;
        VkImageLayout l = layout_for(k->c[i].resolve_layout, VK_IMAGE_ASPECT_COLOR_BIT);
        at[n] = (VkAttachmentDescription2){VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0,
                                           k->c[i].format, VK_SAMPLE_COUNT_1_BIT,
                                           VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                           VK_ATTACHMENT_STORE_OP_STORE,
                                           VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                           VK_ATTACHMENT_STORE_OP_DONT_CARE, l, l};
        resolve[i] = (VkAttachmentReference2){VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, n++,
                                              l, VK_IMAGE_ASPECT_COLOR_BIT};
        any_resolve = 1;
    }
    VkSubpassDescriptionDepthStencilResolve dsr = {
        VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE};
    int has_dsr = 0;
    if (k->has_depth) {
        VkImageAspectFlags as = aspects_of(k->ds.format);
        VkImageLayout l = layout_for(k->ds.layout, as);
        at[n] = (VkAttachmentDescription2){VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0,
                                           k->ds.format, k->samples, k->ds.load, k->ds.store,
                                           k->ds.sload, k->ds.sstore, l, l};
        depth = (VkAttachmentReference2){VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, n++, l, as};
        if (k->ds.resolve_mode) {
            VkImageLayout rl = layout_for(k->ds.resolve_layout, as);
            at[n] = (VkAttachmentDescription2){VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0,
                                               k->ds.format, VK_SAMPLE_COUNT_1_BIT,
                                               VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                               VK_ATTACHMENT_STORE_OP_STORE,
                                               VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                               VK_ATTACHMENT_STORE_OP_STORE, rl, rl};
            dresolve = (VkAttachmentReference2){VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, n++,
                                                rl, as};
            dsr.depthResolveMode = (as & VK_IMAGE_ASPECT_DEPTH_BIT) ? k->ds.resolve_mode : 0;
            dsr.stencilResolveMode = (as & VK_IMAGE_ASPECT_STENCIL_BIT) ? k->ds.resolve_mode : 0;
            dsr.pDepthStencilResolveAttachment = &dresolve;
            has_dsr = 1;
        }
    }
    VkSubpassDescription2 sub = {VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2,
                                 has_dsr ? &dsr : NULL,
                                 0,
                                 VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 k->view_mask,
                                 0,
                                 NULL,
                                 k->colors,
                                 color,
                                 any_resolve ? resolve : NULL,
                                 k->has_depth ? &depth : NULL,
                                 0,
                                 NULL};
    VkRenderPassCreateInfo2 info = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2, NULL, 0, n, at, 1,
                                    &sub, 0, NULL, 0, NULL};
    VkRenderPass pass = VK_NULL_HANDLE;
    VkResult r = d->CreateRenderPass2(d->handle, &info, NULL, &pass);
    if (r != VK_SUCCESS) {
        say("a render pass for dynamic rendering: vkCreateRenderPass2 %d", r);
        pass = VK_NULL_HANDLE;
    } else {
        PassEntry* e = malloc(sizeof *e);
        e->key = malloc(sizeof *k);
        memcpy(e->key, k, sizeof *k);
        e->len = sizeof *k;
        e->pass = pass;
        e->next = d->pass_list;
        d->pass_list = e;
    }
    pthread_mutex_unlock(&d->lock);
    return pass;
}

// The render pass a pipeline made for dynamic rendering is made against: its formats, one
// sample count, operations that do not matter to compatibility.
static VkRenderPass compat_pass(Device* d, const VkPipelineRenderingCreateInfo* r,
                                VkSampleCountFlagBits samples) {
    PassKey k;
    memset(&k, 0, sizeof k);
    k.colors = r->colorAttachmentCount;
    k.view_mask = r->viewMask;
    k.samples = samples ? samples : VK_SAMPLE_COUNT_1_BIT;
    if (k.colors > 8) k.colors = 8;
    for (uint32_t i = 0; i < k.colors; i++) {
        k.c[i].format = r->pColorAttachmentFormats ? r->pColorAttachmentFormats[i] : 0;
        k.c[i].load = VK_ATTACHMENT_LOAD_OP_LOAD;
        k.c[i].store = VK_ATTACHMENT_STORE_OP_STORE;
        k.c[i].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    VkFormat ds = r->depthAttachmentFormat ? r->depthAttachmentFormat : r->stencilAttachmentFormat;
    if (ds) {
        k.has_depth = 1;
        k.ds.format = ds;
        k.ds.load = k.ds.sload = VK_ATTACHMENT_LOAD_OP_LOAD;
        k.ds.store = k.ds.sstore = VK_ATTACHMENT_STORE_OP_STORE;
        k.ds.layout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
    }
    return pass_for(d, &k);
}

static void keep_framebuffer(Command* c, VkFramebuffer f) {
    if (c->nframebuffers == c->capframebuffers) {
        c->capframebuffers = c->capframebuffers ? c->capframebuffers * 2 : 8;
        c->framebuffers = realloc(c->framebuffers, c->capframebuffers * sizeof *c->framebuffers);
    }
    c->framebuffers[c->nframebuffers++] = f;
}

static void drop_framebuffers(Command* c) {
    for (uint32_t i = 0; i < c->nframebuffers; i++)
        c->device->DestroyFramebuffer(c->device->handle, c->framebuffers[i], NULL);
    c->nframebuffers = 0;
}

static void VKAPI_CALL CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo* ri) {
    Command* c = command_of(cb);
    Device* d = c->device;
    if (ri->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT))
        ONCE("a rendering suspends or resumes: begun as a render pass of its own");
    PassKey k;
    memset(&k, 0, sizeof k);
    VkImageView fb[18];
    VkClearValue clears[18];
    uint32_t n = 0;
    memset(clears, 0, sizeof clears);
    k.colors = ri->colorAttachmentCount > 8 ? 8 : ri->colorAttachmentCount;
    k.view_mask = ri->viewMask;
    k.samples = VK_SAMPLE_COUNT_1_BIT;
    for (uint32_t i = 0; i < k.colors; i++) {
        const VkRenderingAttachmentInfo* a = &ri->pColorAttachments[i];
        if (!a->imageView) continue;
        ImageFacts f = view_facts(a->imageView);
        k.samples = f.samples;
        k.c[i].format = f.format;
        k.c[i].load = a->loadOp;
        k.c[i].store = a->storeOp;
        k.c[i].layout = a->imageLayout;
        if (a->resolveMode && a->resolveImageView) {
            k.c[i].resolve_mode = a->resolveMode;
            k.c[i].resolve_layout = a->resolveImageLayout;
        }
        clears[n] = a->clearValue;
        fb[n++] = a->imageView;
    }
    for (uint32_t i = 0; i < k.colors; i++) {
        const VkRenderingAttachmentInfo* a = &ri->pColorAttachments[i];
        if (a->imageView && k.c[i].resolve_mode) fb[n++] = a->resolveImageView;
    }
    const VkRenderingAttachmentInfo* da =
        ri->pDepthAttachment && ri->pDepthAttachment->imageView ? ri->pDepthAttachment : NULL;
    const VkRenderingAttachmentInfo* sa =
        ri->pStencilAttachment && ri->pStencilAttachment->imageView ? ri->pStencilAttachment : NULL;
    const VkRenderingAttachmentInfo* ds = da ? da : sa;
    if (ds) {
        ImageFacts f = view_facts(ds->imageView);
        k.has_depth = 1;
        k.samples = f.samples;
        k.ds.format = f.format;
        k.ds.layout = ds->imageLayout;
        // An aspect the rendering does not attach keeps its contents.
        k.ds.load = da ? da->loadOp : VK_ATTACHMENT_LOAD_OP_LOAD;
        k.ds.store = da ? da->storeOp : VK_ATTACHMENT_STORE_OP_STORE;
        k.ds.sload = sa ? sa->loadOp : VK_ATTACHMENT_LOAD_OP_LOAD;
        k.ds.sstore = sa ? sa->storeOp : VK_ATTACHMENT_STORE_OP_STORE;
        if (da && sa && da->imageLayout != sa->imageLayout)
            ONCE("depth and stencil in two layouts: the depth's taken");
        clears[n].depthStencil.depth = da ? da->clearValue.depthStencil.depth : 0;
        clears[n].depthStencil.stencil = sa ? sa->clearValue.depthStencil.stencil : 0;
        fb[n++] = ds->imageView;
        if (ds->resolveMode && ds->resolveImageView) {
            k.ds.resolve_mode = ds->resolveMode;
            k.ds.resolve_layout = ds->resolveImageLayout;
            fb[n++] = ds->resolveImageView;
        }
    }
    VkRenderPass pass = pass_for(d, &k);
    VkFramebufferCreateInfo fi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                  NULL,
                                  0,
                                  pass,
                                  n,
                                  fb,
                                  ri->renderArea.offset.x + ri->renderArea.extent.width,
                                  ri->renderArea.offset.y + ri->renderArea.extent.height,
                                  ri->viewMask ? 1 : (ri->layerCount ? ri->layerCount : 1)};
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkResult r = d->CreateFramebuffer(d->handle, &fi, NULL, &framebuffer);
    if (r != VK_SUCCESS) {
        say("a framebuffer for dynamic rendering: vkCreateFramebuffer %d", r);
        return;
    }
    keep_framebuffer(c, framebuffer);
    VkRenderPassBeginInfo bi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, pass, framebuffer,
                                ri->renderArea, n, clears};
    VkSubpassBeginInfo si = {VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO, NULL, VK_SUBPASS_CONTENTS_INLINE};
    d->CmdBeginRenderPass2(cb, &bi, &si);
    c->rendering = 1;
}

static void VKAPI_CALL CmdEndRendering(VkCommandBuffer cb) {
    Command* c = command_of(cb);
    VkSubpassEndInfo e = {VK_STRUCTURE_TYPE_SUBPASS_END_INFO};
    c->device->CmdEndRenderPass2(cb, &e);
    c->rendering = 0;
}

// ---- command buffers ----

static VkResult VKAPI_CALL AllocateCommandBuffers(VkDevice dev,
                                                  const VkCommandBufferAllocateInfo* info,
                                                  VkCommandBuffer* out) {
    Device* d = device_of(dev);
    VkResult r = d->AllocateCommandBuffers(dev, info, out);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < info->commandBufferCount; i++) {
            Command* c = calloc(1, sizeof *c);
            c->device = d;
            c->pool = info->commandPool;
            map_put(&commands, H(out[i]), c);
        }
    return r;
}

static void forget_command(VkCommandBuffer cb) {
    Command* c = map_take(&commands, H(cb));
    if (!c) return;
    atomic_fetch_add_explicit(&command_epoch, 1, memory_order_release);
    drop_framebuffers(c);
    free(c->framebuffers);
    free(c);
}

static void VKAPI_CALL FreeCommandBuffers(VkDevice dev, VkCommandPool pool, uint32_t n,
                                          const VkCommandBuffer* cbs) {
    for (uint32_t i = 0; i < n; i++) forget_command(cbs[i]);
    device_of(dev)->FreeCommandBuffers(dev, pool, n, cbs);
}

static void reset_state(Command* c) {
    drop_framebuffers(c);
    c->bound = NULL;
    c->bound_real = VK_NULL_HANDLE;
    c->changed = 0;
    c->failed = VK_SUCCESS;
    c->rendering = 0;
    memset(&c->state, 0, sizeof c->state);
    c->state.depth_compare = VK_COMPARE_OP_ALWAYS;
    c->state.viewports = c->state.scissors = 1;
    for (int f = 0; f < 2; f++) c->state.stencil[f][3] = VK_COMPARE_OP_ALWAYS;
}

static VkResult VKAPI_CALL BeginCommandBuffer(VkCommandBuffer cb,
                                              const VkCommandBufferBeginInfo* info) {
    Command* c = command_of(cb);
    reset_state(c);
    return c->device->BeginCommandBuffer(cb, info);
}

static VkResult VKAPI_CALL EndCommandBuffer(VkCommandBuffer cb) {
    Command* c = command_of(cb);
    VkResult r = c->device->EndCommandBuffer(cb);
    return c->failed != VK_SUCCESS ? c->failed : r;
}

static VkResult VKAPI_CALL ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f) {
    Command* c = command_of(cb);
    reset_state(c);
    return c->device->ResetCommandBuffer(cb, f);
}

typedef struct {
    VkCommandPool pool;
} PoolQuestion;

static VkResult VKAPI_CALL ResetCommandPool(VkDevice dev, VkCommandPool pool,
                                            VkCommandPoolResetFlags f) {
    // Every command buffer of the pool returns to the initial state: their framebuffers go.
    pthread_mutex_lock(&commands.lock);
    for (size_t i = 0; i < commands.cap; i++) {
        Command* c = commands.keys[i] ? commands.values[i] : NULL;
        if (c && c->pool == pool) reset_state(c);
    }
    pthread_mutex_unlock(&commands.lock);
    return device_of(dev)->ResetCommandPool(dev, pool, f);
}

static void VKAPI_CALL DestroyCommandPool(VkDevice dev, VkCommandPool pool,
                                          const VkAllocationCallbacks* a) {
    VkCommandBuffer gone[256];
    size_t n;
    do {
        n = 0;
        pthread_mutex_lock(&commands.lock);
        for (size_t i = 0; i < commands.cap && n < 256; i++) {
            Command* c = commands.keys[i] ? commands.values[i] : NULL;
            if (c && c->pool == pool) gone[n++] = (VkCommandBuffer)(uintptr_t)commands.keys[i];
        }
        pthread_mutex_unlock(&commands.lock);
        for (size_t i = 0; i < n; i++) forget_command(gone[i]);
    } while (n == 256);
    device_of(dev)->DestroyCommandPool(dev, pool, a);
}

// ---- extended dynamic state ----

static uint32_t dynamic_bit(VkDynamicState s) {
    switch (s) {
        case VK_DYNAMIC_STATE_CULL_MODE: return D_CULL;
        case VK_DYNAMIC_STATE_FRONT_FACE: return D_FRONT;
        case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY: return D_TOPOLOGY;
        case VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE: return D_RESTART;
        case VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE: return D_DISCARD;
        case VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE: return D_BIAS;
        case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE: return D_DEPTH_TEST;
        case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE: return D_DEPTH_WRITE;
        case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP: return D_DEPTH_COMPARE;
        case VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE: return D_STENCIL_TEST;
        case VK_DYNAMIC_STATE_STENCIL_OP: return D_STENCIL_OP;
        case VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT: return D_VIEWPORTS;
        case VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT: return D_SCISSORS;
        default: return 0;
    }
}

// The structures this copies in a pipeline's chains, by their sizes; any other is left out.
static size_t chained_size(VkStructureType t) {
    switch (t) {
        case VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT:
            return sizeof(VkPipelineVertexInputDivisorStateCreateInfoEXT);
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT:
            return sizeof(VkPipelineRasterizationLineStateCreateInfoEXT);
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT:
            return sizeof(VkPipelineRasterizationProvokingVertexStateCreateInfoEXT);
        case VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT:
            return sizeof(VkPipelineSampleLocationsStateCreateInfoEXT);
        case VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO:
            return sizeof(VkPipelineTessellationDomainOriginStateCreateInfo);
        case VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO:
            return sizeof(VkPipelineShaderStageRequiredSubgroupSizeCreateInfo);
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT:
            return sizeof(VkPipelineRasterizationDepthClipStateCreateInfoEXT);
        default: return 0;
    }
}

static void* copy_chain(Block** a, const void* chain) {
    void* head = NULL;
    Header** tail = (Header**)&head;
    for (const Header* h = chain; h; h = h->pNext) {
        size_t size = chained_size(h->sType);
        if (!size) {
            if (h->sType != VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO &&
                h->sType != VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO)
                say("a pipeline's chain names structure %d, which is left out", h->sType);
            continue;
        }
        Header* c = arena_dup(a, h, size);
        c->pNext = NULL;
        if (h->sType == VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT) {
            VkPipelineVertexInputDivisorStateCreateInfoEXT* v = (void*)c;
            v->pVertexBindingDivisors = arena_dup(
                a, v->pVertexBindingDivisors, v->vertexBindingDivisorCount * sizeof *v->pVertexBindingDivisors);
        } else if (h->sType == VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT) {
            VkPipelineSampleLocationsStateCreateInfoEXT* v = (void*)c;
            v->sampleLocationsInfo.pSampleLocations =
                arena_dup(a, v->sampleLocationsInfo.pSampleLocations,
                          v->sampleLocationsInfo.sampleLocationsCount * sizeof(VkSampleLocationEXT));
        }
        *tail = c;
        tail = (Header**)&c->pNext;
    }
    return head;
}

#define DUP(a, p) ((p) ? arena_dup((a), (p), sizeof *(p)) : NULL)

static int deep_copy(Block** a, VkGraphicsPipelineCreateInfo* out,
                     const VkGraphicsPipelineCreateInfo* in) {
    *out = *in;
    out->pNext = NULL;
    VkPipelineShaderStageCreateInfo* st = arena_alloc(a, in->stageCount * sizeof *st);
    for (uint32_t i = 0; i < in->stageCount; i++) {
        st[i] = in->pStages[i];
        st[i].pNext = copy_chain(a, in->pStages[i].pNext);
        st[i].pName = arena_dup(a, in->pStages[i].pName, strlen(in->pStages[i].pName) + 1);
        if (in->pStages[i].pSpecializationInfo) {
            const VkSpecializationInfo* s = in->pStages[i].pSpecializationInfo;
            VkSpecializationInfo* c = DUP(a, s);
            c->pMapEntries = arena_dup(a, s->pMapEntries, s->mapEntryCount * sizeof *s->pMapEntries);
            c->pData = arena_dup(a, s->pData, s->dataSize);
            st[i].pSpecializationInfo = c;
        }
    }
    out->pStages = st;
    if (in->pVertexInputState) {
        VkPipelineVertexInputStateCreateInfo* v = DUP(a, in->pVertexInputState);
        v->pNext = copy_chain(a, v->pNext);
        v->pVertexBindingDescriptions =
            arena_dup(a, v->pVertexBindingDescriptions,
                      v->vertexBindingDescriptionCount * sizeof *v->pVertexBindingDescriptions);
        v->pVertexAttributeDescriptions =
            arena_dup(a, v->pVertexAttributeDescriptions,
                      v->vertexAttributeDescriptionCount * sizeof *v->pVertexAttributeDescriptions);
        out->pVertexInputState = v;
    }
    out->pInputAssemblyState = DUP(a, in->pInputAssemblyState);
    if (in->pTessellationState) {
        VkPipelineTessellationStateCreateInfo* t = DUP(a, in->pTessellationState);
        t->pNext = copy_chain(a, t->pNext);
        out->pTessellationState = t;
    }
    if (in->pViewportState) {
        VkPipelineViewportStateCreateInfo* v = DUP(a, in->pViewportState);
        v->pNext = NULL;
        v->pViewports = arena_dup(a, v->pViewports, v->viewportCount * sizeof *v->pViewports);
        v->pScissors = arena_dup(a, v->pScissors, v->scissorCount * sizeof *v->pScissors);
        out->pViewportState = v;
    }
    if (in->pRasterizationState) {
        VkPipelineRasterizationStateCreateInfo* r = DUP(a, in->pRasterizationState);
        r->pNext = copy_chain(a, r->pNext);
        out->pRasterizationState = r;
    }
    if (in->pMultisampleState) {
        VkPipelineMultisampleStateCreateInfo* m = DUP(a, in->pMultisampleState);
        m->pNext = copy_chain(a, m->pNext);
        m->pSampleMask = arena_dup(a, m->pSampleMask, ((m->rasterizationSamples + 31) / 32) * 4);
        out->pMultisampleState = m;
    }
    out->pDepthStencilState = DUP(a, in->pDepthStencilState);
    if (in->pColorBlendState) {
        VkPipelineColorBlendStateCreateInfo* b = DUP(a, in->pColorBlendState);
        b->pNext = NULL;
        b->pAttachments = arena_dup(a, b->pAttachments, b->attachmentCount * sizeof *b->pAttachments);
        out->pColorBlendState = b;
    }
    if (in->pDynamicState) {
        VkPipelineDynamicStateCreateInfo* d = DUP(a, in->pDynamicState);
        d->pDynamicStates =
            arena_dup(a, d->pDynamicStates, d->dynamicStateCount * sizeof *d->pDynamicStates);
        out->pDynamicState = d;
    }
    return 1;
}

// The pipeline of `p` for state `s`, made the first time.
static VkPipeline variant(Pipe* p, const State* s) {
    State key;
    memset(&key, 0, sizeof key);
    uint32_t m = p->dynamic;
    if (m & D_CULL) key.cull = s->cull;
    if (m & D_FRONT) key.front = s->front;
    if (m & D_TOPOLOGY) key.topology = s->topology;
    if (m & D_RESTART) key.restart = s->restart;
    if (m & D_DISCARD) key.discard = s->discard;
    if (m & D_BIAS) key.bias = s->bias;
    if (m & D_DEPTH_TEST) key.depth_test = s->depth_test;
    if (m & D_DEPTH_WRITE) key.depth_write = s->depth_write;
    if (m & D_DEPTH_COMPARE) key.depth_compare = s->depth_compare;
    if (m & D_STENCIL_TEST) key.stencil_test = s->stencil_test;
    if (m & D_STENCIL_OP) memcpy(key.stencil, s->stencil, sizeof key.stencil);
    if (m & D_VIEWPORTS) key.viewports = s->viewports;
    if (m & D_SCISSORS) key.scissors = s->scissors;
    // Variants never change or leave the list until pipeline destruction.
    // Publish a fully initialized head so readers need no lock on a hit.
    Variant* head = atomic_load_explicit(&p->variants, memory_order_acquire);
    for (Variant* v = head; v; v = v->next)
        if (!memcmp(&v->key, &key, sizeof key)) return v->pipeline;
    pthread_mutex_lock(&p->lock);
    // Another recorder may have compiled the same state while we waited.
    Variant* current = atomic_load_explicit(&p->variants, memory_order_relaxed);
    for (Variant* v = current; v != head; v = v->next)
        if (!memcmp(&v->key, &key, sizeof key)) {
            pthread_mutex_unlock(&p->lock);
            return v->pipeline;
        }
    VkGraphicsPipelineCreateInfo info = p->info;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineViewportStateCreateInfo vs;
    if (info.pInputAssemblyState) {
        ia = *info.pInputAssemblyState;
        if (m & D_TOPOLOGY) ia.topology = key.topology;
        if (m & D_RESTART) ia.primitiveRestartEnable = key.restart;
        info.pInputAssemblyState = &ia;
    }
    if (info.pRasterizationState) {
        rs = *info.pRasterizationState;
        if (m & D_CULL) rs.cullMode = key.cull;
        if (m & D_FRONT) rs.frontFace = key.front;
        if (m & D_DISCARD) rs.rasterizerDiscardEnable = key.discard;
        if (m & D_BIAS) rs.depthBiasEnable = key.bias;
        info.pRasterizationState = &rs;
    }
    if (info.pDepthStencilState) {
        ds = *info.pDepthStencilState;
        if (m & D_DEPTH_TEST) ds.depthTestEnable = key.depth_test;
        if (m & D_DEPTH_WRITE) ds.depthWriteEnable = key.depth_write;
        if (m & D_DEPTH_COMPARE) ds.depthCompareOp = key.depth_compare;
        if (m & D_STENCIL_TEST) ds.stencilTestEnable = key.stencil_test;
        if (m & D_STENCIL_OP) {
            VkStencilOpState* f[2] = {&ds.front, &ds.back};
            for (int i = 0; i < 2; i++) {
                f[i]->failOp = key.stencil[i][0];
                f[i]->passOp = key.stencil[i][1];
                f[i]->depthFailOp = key.stencil[i][2];
                f[i]->compareOp = key.stencil[i][3];
            }
        }
        info.pDepthStencilState = &ds;
    }
    if (info.pViewportState) {
        vs = *info.pViewportState;
        if (m & D_VIEWPORTS) vs.viewportCount = key.viewports ? key.viewports : 1;
        if (m & D_SCISSORS) vs.scissorCount = key.scissors ? key.scissors : 1;
        info.pViewportState = &vs;
    }
    VkPipeline out = VK_NULL_HANDLE;
    // Never retain the caller's VkPipelineCache across deferred draws: the runtime may destroy
    // or replace that cache immediately after vkCreateGraphicsPipelines returns.
    VkResult r = p->device->CreateGraphicsPipelines(p->device->handle, VK_NULL_HANDLE, 1, &info, NULL, &out);
    if (r != VK_SUCCESS) {
        say("a pipeline for the state set: vkCreateGraphicsPipelines %d", r);
        out = VK_NULL_HANDLE;
    } else {
        Variant* v = malloc(sizeof *v);
        v->key = key;
        v->pipeline = out;
        v->next = current;
        atomic_store_explicit(&p->variants, v, memory_order_release);
    }
    pthread_mutex_unlock(&p->lock);
    return out;
}

static VkResult VKAPI_CALL CreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache,
                                                   uint32_t n,
                                                   const VkGraphicsPipelineCreateInfo* infos,
                                                   const VkAllocationCallbacks* alloc,
                                                   VkPipeline* out) {
    Device* d = device_of(dev);
    VkResult result = VK_SUCCESS;
    for (uint32_t i = 0; i < n; i++) {
        const VkGraphicsPipelineCreateInfo* in = &infos[i];
        uint32_t dyn = 0;
        if (in->pDynamicState)
            for (uint32_t j = 0; j < in->pDynamicState->dynamicStateCount; j++)
                dyn |= dynamic_bit(in->pDynamicState->pDynamicStates[j]);
        const VkPipelineRenderingCreateInfo* rendering =
            in->renderPass ? NULL : find_in_chain(in->pNext, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
        VkRenderPass pass = in->renderPass;
        uint32_t subpass = in->subpass;
        if (rendering) {
            VkSampleCountFlagBits samples = in->pMultisampleState
                                                ? in->pMultisampleState->rasterizationSamples
                                                : VK_SAMPLE_COUNT_1_BIT;
            pass = compat_pass(d, rendering, samples);
            subpass = 0;
        }
        Pipe* p = calloc(1, sizeof *p);
        atomic_init(&p->variants, NULL);
        p->magic = PIPE_MAGIC;
        p->device = d;
        p->dynamic = dyn;
        pthread_mutex_init(&p->lock, NULL);
        deep_copy(&p->arena, &p->info, in);
        p->info.renderPass = pass;
        p->info.subpass = subpass;
        p->info.flags &= ~VK_PIPELINE_CREATE_DERIVATIVE_BIT;
        p->info.basePipelineHandle = VK_NULL_HANDLE;
        p->info.basePipelineIndex = -1;
        if (p->info.pDynamicState) {
            // Without the extended states, and with the counted viewport and scissor as plain.
            VkPipelineDynamicStateCreateInfo* ds = (void*)p->info.pDynamicState;
            VkDynamicState* states = (void*)ds->pDynamicStates;
            uint32_t k = 0;
            int has_vp = 0, has_sc = 0;
            for (uint32_t j = 0; j < ds->dynamicStateCount; j++) {
                VkDynamicState s = states[j];
                if (s == VK_DYNAMIC_STATE_VIEWPORT) has_vp = 1;
                if (s == VK_DYNAMIC_STATE_SCISSOR) has_sc = 1;
                if (!dynamic_bit(s)) states[k++] = s;
            }
            ds->dynamicStateCount = k;
            VkDynamicState* more = arena_alloc(&p->arena, (k + 2) * sizeof *more);
            memcpy(more, states, k * sizeof *more);
            if ((dyn & D_VIEWPORTS) && !has_vp) more[ds->dynamicStateCount++] = VK_DYNAMIC_STATE_VIEWPORT;
            if ((dyn & D_SCISSORS) && !has_sc) more[ds->dynamicStateCount++] = VK_DYNAMIC_STATE_SCISSOR;
            ds->pDynamicStates = more;
        }
        if (!dyn) {
            // Made now: nothing of it waits for a draw.
            VkResult r = d->CreateGraphicsPipelines(dev, cache, 1, &p->info, alloc, &out[i]);
            arena_free(p->arena);
            free(p);
            if (r != VK_SUCCESS) {
                out[i] = VK_NULL_HANDLE;
                result = r;
            }
            continue;
        }
        if (!p->info.pDepthStencilState && (dyn & (D_DEPTH_TEST | D_DEPTH_WRITE | D_DEPTH_COMPARE |
                                                   D_STENCIL_TEST | D_STENCIL_OP))) {
            VkPipelineDepthStencilStateCreateInfo* z = arena_alloc(&p->arena, sizeof *z);
            z->sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            z->maxDepthBounds = 1.0f;
            p->info.pDepthStencilState = z;
        }
        out[i] = (VkPipeline)(uintptr_t)p;
        map_put(&pipes, H(p), p);
    }
    return result;
}

static void VKAPI_CALL DestroyPipeline(VkDevice dev, VkPipeline pipeline,
                                       const VkAllocationCallbacks* a) {
    Device* d = device_of(dev);
    Pipe* p = map_take(&pipes, H(pipeline));
    if (!p) {
        d->DestroyPipeline(dev, pipeline, a);
        return;
    }
    for (Variant* v = p->variants; v;) {
        Variant* next = v->next;
        d->DestroyPipeline(dev, v->pipeline, NULL);
        free(v);
        v = next;
    }
    arena_free(p->arena);
    pthread_mutex_destroy(&p->lock);
    free(p);
}

static void VKAPI_CALL CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint point,
                                       VkPipeline pipeline) {
    Command* c = command_of(cb);
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        Pipe* p = map_get(&pipes, H(pipeline));
        if (p) {
            if (c->bound != p) c->bound_real = VK_NULL_HANDLE;
            c->bound = p;
            return;
        }
        c->bound = NULL;
    }
    c->device->CmdBindPipeline(cb, point, pipeline);
}

static int before_draw(VkCommandBuffer cb, Command* c) {
    if (c->failed != VK_SUCCESS) return 0;
    if (!c->bound) return 1;
    if (c->bound_real && !(c->changed & c->bound->dynamic)) return 1;
    VkPipeline v = variant(c->bound, &c->state);
    if (!v) {
        c->failed = VK_ERROR_UNKNOWN;
        return 0;
    }
    c->changed = 0;
    if (v != c->bound_real) {
        c->device->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, v);
        c->bound_real = v;
    }
    return 1;
}

static void VKAPI_CALL CmdDraw(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c_,
                               uint32_t d_) {
    Command* c = command_of(cb);
    if (!before_draw(cb, c)) return;
    c->device->CmdDraw(cb, a, b, c_, d_);
}

static void VKAPI_CALL CmdDrawIndexed(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c_,
                                      int32_t d_, uint32_t e) {
    Command* c = command_of(cb);
    if (!before_draw(cb, c)) return;
    c->device->CmdDrawIndexed(cb, a, b, c_, d_, e);
}

static void VKAPI_CALL CmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n,
                                       uint32_t s) {
    Command* c = command_of(cb);
    if (!before_draw(cb, c)) return;
    c->device->CmdDrawIndirect(cb, b, o, n, s);
}

static void VKAPI_CALL CmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o,
                                              uint32_t n, uint32_t s) {
    Command* c = command_of(cb);
    if (!before_draw(cb, c)) return;
    c->device->CmdDrawIndexedIndirect(cb, b, o, n, s);
}

#define SETTER(Name, field, Type, bit)                                     \
    static void VKAPI_CALL CmdSet##Name(VkCommandBuffer cb, Type v) {      \
        Command* c = command_of(cb);                                       \
        if (c->state.field != (uint32_t)v) c->changed |= bit;              \
        c->state.field = (uint32_t)v;                                      \
    }
SETTER(CullMode, cull, VkCullModeFlags, D_CULL)
SETTER(FrontFace, front, VkFrontFace, D_FRONT)
SETTER(PrimitiveTopology, topology, VkPrimitiveTopology, D_TOPOLOGY)
SETTER(PrimitiveRestartEnable, restart, VkBool32, D_RESTART)
SETTER(RasterizerDiscardEnable, discard, VkBool32, D_DISCARD)
SETTER(DepthBiasEnable, bias, VkBool32, D_BIAS)
SETTER(DepthTestEnable, depth_test, VkBool32, D_DEPTH_TEST)
SETTER(DepthWriteEnable, depth_write, VkBool32, D_DEPTH_WRITE)
SETTER(DepthCompareOp, depth_compare, VkCompareOp, D_DEPTH_COMPARE)
SETTER(StencilTestEnable, stencil_test, VkBool32, D_STENCIL_TEST)
#undef SETTER

static void VKAPI_CALL CmdSetStencilOp(VkCommandBuffer cb, VkStencilFaceFlags faces, VkStencilOp fail,
                                       VkStencilOp pass, VkStencilOp depth_fail, VkCompareOp cmp) {
    Command* c = command_of(cb);
    c->changed |= D_STENCIL_OP;
    for (int f = 0; f < 2; f++)
        if (faces & (f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT)) {
            c->state.stencil[f][0] = fail;
            c->state.stencil[f][1] = pass;
            c->state.stencil[f][2] = depth_fail;
            c->state.stencil[f][3] = cmp;
        }
}

static void VKAPI_CALL CmdSetViewportWithCount(VkCommandBuffer cb, uint32_t n,
                                               const VkViewport* v) {
    Command* c = command_of(cb);
    if (c->state.viewports != n) c->changed |= D_VIEWPORTS;
    c->state.viewports = n;
    c->device->CmdSetViewport(cb, 0, n, v);
}

static void VKAPI_CALL CmdSetScissorWithCount(VkCommandBuffer cb, uint32_t n, const VkRect2D* r) {
    Command* c = command_of(cb);
    if (c->state.scissors != n) c->changed |= D_SCISSORS;
    c->state.scissors = n;
    c->device->CmdSetScissor(cb, 0, n, r);
}

// ---- maintenance4 ----

static void VKAPI_CALL GetDeviceBufferMemoryRequirements(VkDevice dev,
                                                         const VkDeviceBufferMemoryRequirements* q,
                                                         VkMemoryRequirements2* out) {
    Device* d = device_of(dev);
    VkBuffer b = VK_NULL_HANDLE;
    if (d->CreateBuffer(dev, q->pCreateInfo, NULL, &b) != VK_SUCCESS) {
        say("the requirements of a buffer not made: it cannot be made either");
        memset(&out->memoryRequirements, 0, sizeof out->memoryRequirements);
        return;
    }
    VkBufferMemoryRequirementsInfo2 i = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2, NULL, b};
    d->GetBufferMemoryRequirements2(dev, &i, out);
    d->DestroyBuffer(dev, b, NULL);
}

static void VKAPI_CALL GetDeviceImageMemoryRequirements(VkDevice dev,
                                                        const VkDeviceImageMemoryRequirements* q,
                                                        VkMemoryRequirements2* out) {
    Device* d = device_of(dev);
    VkImage im = VK_NULL_HANDLE;
    if (d->CreateImage(dev, q->pCreateInfo, NULL, &im) != VK_SUCCESS) {
        say("the requirements of an image not made: it cannot be made either");
        memset(&out->memoryRequirements, 0, sizeof out->memoryRequirements);
        return;
    }
    VkImagePlaneMemoryRequirementsInfo plane = {
        VK_STRUCTURE_TYPE_IMAGE_PLANE_MEMORY_REQUIREMENTS_INFO, NULL, q->planeAspect};
    VkImageMemoryRequirementsInfo2 i = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
                                        (q->pCreateInfo->flags & VK_IMAGE_CREATE_DISJOINT_BIT) ? &plane : NULL,
                                        im};
    d->GetImageMemoryRequirements2(dev, &i, out);
    d->DestroyImage(dev, im, NULL);
}

// ---- shaders ----

enum {
    OP_EXTENSION = 10,
    OP_CAPABILITY = 17,
    OP_VARIABLE = 59,
    OP_KILL = 252,
    OP_TERMINATE_INVOCATION = 4416,
};

// The extension SPIR-V 1.4 needs for a capability 1.5 or 1.6 made core, or NULL.
static const char* extension_of(uint32_t cap) {
    switch (cap) {
        case 5379: return "SPV_EXT_demote_to_helper_invocation";
        case 5347: return "SPV_KHR_physical_storage_buffer";
        case 5345:
        case 5346: return "SPV_KHR_vulkan_memory_model";
        case 5301: case 5302: case 5303: case 5304: case 5305: case 5306: case 5307: case 5308:
        case 5309: case 5310: case 5311:
            return "SPV_EXT_descriptor_indexing";
        case 4448: case 4449: case 4450: return "SPV_KHR_8bit_storage";
        default: return NULL;
    }
}

static int spirv_string_eq(const uint32_t* w, uint32_t n, const char* s) {
    size_t len = strlen(s);
    return n * 4 > len && !memcmp(w, s, len) && ((const char*)w)[len] == 0;
}

// Rewrites `in` for SPIR-V 1.4; returns a malloc'd copy, or NULL where it needs nothing.
// When `native_wg_zero` is 0, initialized Workgroup variables lose their SPIR-V 1.4-invalid
// initializer operand and are explicitly zeroed by invocation 0 (gl_LocalInvocationIndex == 0)
// followed by a uniform OpControlBarrier after reconvergence, preserving Vulkan 1.3's
// shaderZeroInitializeWorkgroupMemory guarantee without concurrent non-atomic writes.
static uint32_t* rewrite_spirv(const uint32_t* in, size_t words, size_t* out_words,
                               int native_wg_zero) {
    if (words < 5 || in[0] != 0x07230203) return NULL;
    enum {
        OP_ENTRY_POINT = 15,
        OP_TYPE_BOOL = 20,
        OP_TYPE_INT = 21,
        OP_TYPE_POINTER = 32,
        OP_CONSTANT = 43,
        OP_FUNCTION = 54,
        OP_FUNCTION_END = 56,
        OP_LOAD = 61,
        OP_STORE = 62,
        OP_DECORATE = 71,
        OP_IEQUAL = 170,
        OP_CONTROL_BARRIER = 224,
        OP_PHI = 245,
        OP_SELECTION_MERGE = 247,
        OP_LABEL = 248,
        OP_BRANCH = 249,
        OP_BRANCH_CONDITIONAL = 250,
    };
    const char* need[16];
    int nneed = 0;
    const char* have[32];
    int nhave = 0;
    uint32_t entry_fns[8];
    int nentry = 0;
    uint32_t wg_var[64], wg_init[64];
    int nwg = 0;
    uint32_t bool_type = 0, u32_type = 0, u32_in_ptr = 0, li_var = 0;
    for (size_t i = 5; i < words;) {
        uint32_t n = in[i] >> 16, op = in[i] & 0xffff;
        if (!n || i + n > words) return NULL;
        if (op == OP_CAPABILITY) {
            const char* e = extension_of(in[i + 1]);
            int dup = 0;
            for (int k = 0; k < nneed; k++) dup |= e && !strcmp(need[k], e);
            if (e && !dup && nneed < 16) need[nneed++] = e;
        } else if (op == OP_EXTENSION && nhave < 32) {
            have[nhave++] = (const char*)&in[i + 1];
        } else if (op == OP_ENTRY_POINT && n >= 4 && nentry < 8) {
            entry_fns[nentry++] = in[i + 2];
        } else if (op == OP_DECORATE && n == 4 && in[i + 2] == 11 /* BuiltIn */ &&
                   in[i + 3] == 29 /* LocalInvocationIndex */ && !li_var) {
            li_var = in[i + 1];
        } else if (op == OP_TYPE_BOOL && n == 2 && !bool_type) {
            bool_type = in[i + 1];
        } else if (op == OP_TYPE_INT && n == 4 && in[i + 2] == 32 && in[i + 3] == 0 && !u32_type) {
            u32_type = in[i + 1];
        } else if (op == OP_TYPE_POINTER && n == 4 && in[i + 2] == 1 /* Input */ && u32_type &&
                   in[i + 3] == u32_type && !u32_in_ptr) {
            u32_in_ptr = in[i + 1];
        } else if (!native_wg_zero && op == OP_VARIABLE && n == 5 && in[i + 3] == 4 /* Workgroup */ &&
                   nwg < 64) {
            wg_var[nwg] = in[i + 2];
            wg_init[nwg] = in[i + 4];
            nwg++;
        }
        i += n;
    }
    if (in[1] <= 0x00010400 && nwg == 0) return NULL;
    size_t extra = 0;
    for (int k = 0; k < nneed; k++) extra += 1 + (strlen(need[k]) + 4) / 4;
    uint32_t bound = in[3], c_zero = 0, wg_scope = 0, wg_sem = 0;
    int need_bool = 0, need_u32 = 0, need_u32_in_ptr = 0, need_li_var = 0;
    uint32_t e_idx[8] = {0}, e_cond[8] = {0}, e_init[8] = {0}, e_merge[8] = {0};
    if (nwg > 0) {
        if (!bool_type) { bool_type = bound++; need_bool = 1; extra += 2; }
        if (!u32_type) { u32_type = bound++; need_u32 = 1; extra += 4; }
        if (!li_var) {
            if (!u32_in_ptr) { u32_in_ptr = bound++; need_u32_in_ptr = 1; extra += 4; }
            li_var = bound++;
            need_li_var = 1;
            extra += 4 + 4 + (size_t)nentry;  // OpDecorate + OpVariable Input + OpEntryPoint interface
        }
        c_zero = bound++;
        wg_scope = bound++;
        wg_sem = bound++;
        extra += 12;  // three OpConstant
        for (int e = 0; e < nentry; e++) {
            e_idx[e] = bound++;
            e_cond[e] = bound++;
            e_init[e] = bound++;
            e_merge[e] = bound++;
        }
        // Per entry: OpLoad(4) + OpIEqual(5) + OpSelectionMerge(3) + OpBranchConditional(4)
        //          + OpLabel(2) + nwg*OpStore(3) + OpBranch(2) + OpLabel(2) + OpControlBarrier(4)
        extra += (size_t)nentry * (26 + (size_t)nwg * 3);
    }
    uint32_t* out = malloc((words + extra) * sizeof *out);
    size_t o = 0;
    memcpy(out, in, 5 * sizeof *out);
    if (out[1] > 0x00010400) out[1] = 0x00010400;
    out[3] = bound;
    o = 5;
    int placed = 0, li_dec_placed = 0, wg_decls_placed = 0;
    int cur_entry = -1, want_entry_init = 0;
    uint32_t orig_entry_label = 0, cur_merge_label = 0;
    for (size_t i = 5; i < words;) {
        uint32_t n = in[i] >> 16, op = in[i] & 0xffff;
        if (!placed && op != OP_CAPABILITY) {
            for (int k = 0; k < nneed; k++) {
                int there = 0;
                for (int h = 0; h < nhave; h++) there |= !strcmp(have[h], need[k]);
                if (there) continue;
                size_t len = strlen(need[k]), nw = 1 + (len + 4) / 4;
                memset(&out[o], 0, nw * 4);
                out[o] = (uint32_t)(nw << 16) | OP_EXTENSION;
                memcpy(&out[o + 1], need[k], len);
                o += nw;
            }
            placed = 1;
        }
        // Place OpDecorate %li_var BuiltIn LocalInvocationIndex at the end of Annotations,
        // immediately before the first type/constant/variable/function instruction.
        if (need_li_var && !li_dec_placed &&
            ((op >= 19 && op <= 46) || op == OP_VARIABLE || op == OP_FUNCTION)) {
            out[o++] = (4u << 16) | OP_DECORATE;
            out[o++] = li_var;
            out[o++] = 11u;  // BuiltIn
            out[o++] = 29u;  // LocalInvocationIndex
            li_dec_placed = 1;
        }
        if (nwg > 0 && !wg_decls_placed && op == OP_FUNCTION) {
            if (need_bool) {
                out[o++] = (2u << 16) | OP_TYPE_BOOL;
                out[o++] = bool_type;
            }
            if (need_u32) {
                out[o++] = (4u << 16) | OP_TYPE_INT;
                out[o++] = u32_type;
                out[o++] = 32;
                out[o++] = 0;
            }
            if (need_u32_in_ptr) {
                out[o++] = (4u << 16) | OP_TYPE_POINTER;
                out[o++] = u32_in_ptr;
                out[o++] = 1u;  // Input
                out[o++] = u32_type;
            }
            if (need_li_var) {
                out[o++] = (4u << 16) | OP_VARIABLE;
                out[o++] = u32_in_ptr;
                out[o++] = li_var;
                out[o++] = 1u;  // Input
            }
            out[o++] = (4u << 16) | OP_CONSTANT;
            out[o++] = u32_type;
            out[o++] = c_zero;
            out[o++] = 0u;
            out[o++] = (4u << 16) | OP_CONSTANT;
            out[o++] = u32_type;
            out[o++] = wg_scope;
            out[o++] = 2u;  // Scope::Workgroup
            out[o++] = (4u << 16) | OP_CONSTANT;
            out[o++] = u32_type;
            out[o++] = wg_sem;
            out[o++] = 0x108u;  // MemorySemantics::AcquireRelease | WorkgroupMemory
            wg_decls_placed = 1;
        }
        if (op == OP_EXTENSION && spirv_string_eq(&in[i + 1], n - 1, "SPV_KHR_terminate_invocation")) {
            i += n;
            continue;
        }
        if (op == OP_TERMINATE_INVOCATION) {
            out[o++] = (1u << 16) | OP_KILL;
            i += n;
            continue;
        }
        if (need_li_var && op == OP_ENTRY_POINT && n >= 4) {
            out[o++] = ((n + 1) << 16) | OP_ENTRY_POINT;
            memcpy(&out[o], &in[i + 1], (n - 1) * sizeof *out);
            o += n - 1;
            out[o++] = li_var;
            i += n;
            continue;
        }
        if (!native_wg_zero && op == OP_VARIABLE && n == 5 && in[i + 3] == 4 /* Workgroup */) {
            out[o++] = (4u << 16) | OP_VARIABLE;
            out[o++] = in[i + 1];
            out[o++] = in[i + 2];
            out[o++] = in[i + 3];
            i += n;
            continue;
        }
        if (nwg > 0 && op == OP_FUNCTION && n >= 3) {
            cur_entry = -1;
            orig_entry_label = 0;
            cur_merge_label = 0;
            for (int e = 0; e < nentry; e++)
                if (entry_fns[e] == in[i + 2]) cur_entry = e;
        } else if (op == OP_FUNCTION_END) {
            cur_entry = -1;
            orig_entry_label = 0;
            cur_merge_label = 0;
        }
        // Emit invocation-0 guarded workgroup zeroing right after the entry block's
        // OpLabel and any Function-scope OpVariables, followed by a uniform barrier.
        if (want_entry_init && !(op == OP_VARIABLE && n >= 4 && in[i + 3] == 7 /* Function */)) {
            int e = cur_entry;
            out[o++] = (4u << 16) | OP_LOAD;
            out[o++] = u32_type;
            out[o++] = e_idx[e];
            out[o++] = li_var;
            out[o++] = (5u << 16) | OP_IEQUAL;
            out[o++] = bool_type;
            out[o++] = e_cond[e];
            out[o++] = e_idx[e];
            out[o++] = c_zero;
            out[o++] = (3u << 16) | OP_SELECTION_MERGE;
            out[o++] = e_merge[e];
            out[o++] = 0u;  // None
            out[o++] = (4u << 16) | OP_BRANCH_CONDITIONAL;
            out[o++] = e_cond[e];
            out[o++] = e_init[e];
            out[o++] = e_merge[e];
            out[o++] = (2u << 16) | OP_LABEL;
            out[o++] = e_init[e];
            for (int k = 0; k < nwg; k++) {
                out[o++] = (3u << 16) | OP_STORE;
                out[o++] = wg_var[k];
                out[o++] = wg_init[k];
            }
            out[o++] = (2u << 16) | OP_BRANCH;
            out[o++] = e_merge[e];
            out[o++] = (2u << 16) | OP_LABEL;
            out[o++] = e_merge[e];
            out[o++] = (4u << 16) | OP_CONTROL_BARRIER;
            out[o++] = wg_scope;
            out[o++] = wg_scope;
            out[o++] = wg_sem;
            cur_merge_label = e_merge[e];
            want_entry_init = 0;
        }
        size_t start = o;
        memcpy(&out[o], &in[i], n * sizeof *out);
        o += n;
        // If we split the entry block, update OpPhi predecessor references to the merge block.
        if (cur_merge_label && op == OP_PHI && n >= 5) {
            for (uint32_t j = 4; j < n; j += 2)
                if (out[start + j] == orig_entry_label) out[start + j] = cur_merge_label;
        }
        if (cur_entry >= 0 && !orig_entry_label && op == OP_LABEL && n == 2) {
            orig_entry_label = in[i + 1];
            want_entry_init = 1;
        }
        i += n;
    }
    *out_words = o;
    return out;
}

static VkResult VKAPI_CALL CreateShaderModule(VkDevice dev, const VkShaderModuleCreateInfo* info,
                                              const VkAllocationCallbacks* a, VkShaderModule* out) {
    Device* d = device_of(dev);
    size_t words = 0;
    uint32_t* code = rewrite_spirv(info->pCode, info->codeSize / 4, &words, d->workgroup_zero);
    if (!code) return d->CreateShaderModule(dev, info, a, out);
    VkShaderModuleCreateInfo c = *info;
    c.pCode = code;
    c.codeSize = words * 4;
    VkResult r = d->CreateShaderModule(dev, &c, a, out);
    if (r != VK_SUCCESS) say("a shader as SPIR-V 1.4: vkCreateShaderModule %d", r);
    free(code);
    return r;
}

// ---- queues ----

static void VKAPI_CALL GetDeviceQueue(VkDevice dev, uint32_t family, uint32_t index, VkQueue* q) {
    Device* d = device_of(dev);
    d->GetDeviceQueue(dev, family, index, q);
    map_put(&queues, H(*q), d);
}

static void VKAPI_CALL GetDeviceQueue2(VkDevice dev, const VkDeviceQueueInfo2* info, VkQueue* q) {
    Device* d = device_of(dev);
    d->GetDeviceQueue2(dev, info, q);
    map_put(&queues, H(*q), d);
}

// ---- the physical device: what 1.3 reports ----

static int adapted(VkPhysicalDevice pd, Physical** out) {
    Physical* p = map_get(&physicals, H(pd));
    if (out) *out = p;
    return p && p->adapted;
}

// Mali-G78 r38p0 (Exynos 2100, Vulkan 1.1.213) executes 64-bit integer arithmetic and buffer
// address math in SPIR-V even though vkGetPhysicalDeviceFeatures leaves shaderInt64 unset.
// Probing with a compute shader during vkEnumeratePhysicalDevices is impractical because no
// logical device or queue exists yet, so constrain the override to this verified GPU/driver.
static int verified_arm_int64_driver(const VkPhysicalDeviceProperties* props) {
    return props->vendorID == 0x13B5 /* ARM */ && strcmp(props->deviceName, "Mali-G78") == 0 &&
           props->driverVersion == (38u << 22); /* r38p0 = 159383552 */
}

// The adapter relies on Vulkan 1.1 core queries. Leave newer APIs and other variants alone.
static int adaptable_api(uint32_t api) {
    return api >= VK_API_VERSION_1_1 && api < VK_API_VERSION_1_3;
}

static Physical* learn_physical(Instance* in, VkPhysicalDevice pd) {
    Physical* p = map_get(&physicals, H(pd));
    if (p) return p;
    p = calloc(1, sizeof *p);
    p->instance = in;
    p->handle = pd;
    VkPhysicalDeviceProperties props;
    in->GetPhysicalDeviceProperties(pd, &props);
    p->api = props.apiVersion;
    in->EnumerateDeviceExtensionProperties(pd, NULL, &p->next, NULL);
    p->exts = calloc(p->next + 1, sizeof *p->exts);
    in->EnumerateDeviceExtensionProperties(pd, NULL, &p->next, p->exts);
    p->adapted = enabled() && adaptable_api(p->api);
    if (p->adapted) __atomic_store_n(&in->has_adapted, 1, __ATOMIC_RELEASE);
    if (p->adapted && verified_arm_int64_driver(&props)) {
        VkPhysicalDeviceFeatures f;
        PFN_vkGetPhysicalDeviceFeatures get =
            (PFN_vkGetPhysicalDeviceFeatures)in->gipa(in->handle, "vkGetPhysicalDeviceFeatures");
        get(pd, &f);
        p->int64 = !f.shaderInt64;
        if (p->int64)
            say("shaderInt64 reported: verified %s driver 0x%x runs 64-bit integers it does not report",
                props.deviceName, props.driverVersion);
    }
    if (p->adapted)
        say("%s: Vulkan %u.%u.%u, shown as 1.3", props.deviceName, VK_API_VERSION_MAJOR(p->api),
            VK_API_VERSION_MINOR(p->api), VK_API_VERSION_PATCH(p->api));
    map_put(&physicals, H(pd), p);
    return p;
}

static VkResult VKAPI_CALL EnumeratePhysicalDevices(VkInstance inst, uint32_t* n,
                                                    VkPhysicalDevice* out) {
    Instance* in = map_get(&instances, H(inst));
    VkResult r = in->EnumeratePhysicalDevices(inst, n, out);
    if (out && (r == VK_SUCCESS || r == VK_INCOMPLETE))
        for (uint32_t i = 0; i < *n; i++) learn_physical(in, out[i]);
    return r;
}

static uint32_t shown_api(const Physical* p) {
    return VK_MAKE_API_VERSION(0, 1, 3, VK_API_VERSION_PATCH(p->api));
}

static void VKAPI_CALL GetPhysicalDeviceProperties(VkPhysicalDevice pd,
                                                   VkPhysicalDeviceProperties* out) {
    Physical* p;
    int a = adapted(pd, &p);
    p->instance->GetPhysicalDeviceProperties(pd, out);
    if (a) out->apiVersion = shown_api(p);
}

// Takes the structures of `types` out of the chain at `head`; returns them, in order.
static int unlink(void* head, const VkStructureType* types, int ntypes, Header** found) {
    int n = 0;
    Header* prev = head;
    for (Header* h = prev->pNext; h;) {
        int hit = -1;
        for (int t = 0; t < ntypes; t++)
            if (h->sType == types[t]) hit = t;
        if (hit >= 0) {
            found[hit] = h;
            prev->pNext = h->pNext;
            h = h->pNext;
            n++;
        } else {
            prev = h;
            h = h->pNext;
        }
    }
    return n;
}

static void relink(void* head, Header** found, int n) {
    Header* h = head;
    for (int i = 0; i < n; i++)
        if (found[i]) {
            found[i]->pNext = h->pNext;
            h->pNext = found[i];
        }
}

static void VKAPI_CALL GetPhysicalDeviceProperties2(VkPhysicalDevice pd,
                                                    VkPhysicalDeviceProperties2* out) {
    Physical* p;
    int a = adapted(pd, &p);
    if (!a) {
        p->instance->GetPhysicalDeviceProperties2(pd, out);
        return;
    }
    static const VkStructureType core[] = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES,
                                           VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES,
                                           VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
    Header* found[3] = {0};
    unlink(out, core, 3, found);
    VkPhysicalDeviceIDProperties id = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceSubgroupProperties sg = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDevicePointClippingProperties pc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_POINT_CLIPPING_PROPERTIES};
    VkPhysicalDeviceMultiviewProperties mv = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES};
    VkPhysicalDeviceProtectedMemoryProperties pm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_PROPERTIES};
    VkPhysicalDeviceMaintenance3Properties m3 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES};
    VkPhysicalDeviceDriverProperties dr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceFloatControlsProperties fc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES};
    VkPhysicalDeviceDescriptorIndexingProperties di = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES};
    VkPhysicalDeviceDepthStencilResolveProperties dsr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES};
    VkPhysicalDeviceTimelineSemaphoreProperties ts = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_PROPERTIES};
    VkPhysicalDeviceSubgroupSizeControlProperties ssc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES};
    VkPhysicalDeviceInlineUniformBlockProperties iub = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_PROPERTIES};
    VkPhysicalDeviceTexelBufferAlignmentProperties tba = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_PROPERTIES};
    // Chained after the caller's own, each where the driver lists its extension.
    void* tail = out;
    while (((Header*)tail)->pNext) tail = ((Header*)tail)->pNext;
    Header* last = tail;
#define CH(s, cond)                    \
    if (cond) {                        \
        ((Header*)tail)->pNext = &(s); \
        tail = &(s);                   \
    }
    CH(id, 1) CH(sg, 1) CH(pc, 1) CH(mv, 1) CH(pm, 1) CH(m3, 1)
    CH(dr, has_ext(p, "VK_KHR_driver_properties"))
    CH(fc, has_ext(p, "VK_KHR_shader_float_controls"))
    CH(di, has_ext(p, "VK_EXT_descriptor_indexing"))
    CH(dsr, has_ext(p, "VK_KHR_depth_stencil_resolve"))
    CH(ts, has_ext(p, "VK_KHR_timeline_semaphore"))
    CH(ssc, has_ext(p, "VK_EXT_subgroup_size_control"))
    CH(iub, has_ext(p, "VK_EXT_inline_uniform_block"))
    CH(tba, has_ext(p, "VK_EXT_texel_buffer_alignment"))
#undef CH
    ((Header*)tail)->pNext = NULL;
    p->instance->GetPhysicalDeviceProperties2(pd, out);
    last->pNext = NULL;
    out->properties.apiVersion = shown_api(p);
    if (found[0]) {
        VkPhysicalDeviceVulkan11Properties* v = (void*)found[0];
        memcpy(v->deviceUUID, id.deviceUUID, VK_UUID_SIZE);
        memcpy(v->driverUUID, id.driverUUID, VK_UUID_SIZE);
        memcpy(v->deviceLUID, id.deviceLUID, VK_LUID_SIZE);
        v->deviceNodeMask = id.deviceNodeMask;
        v->deviceLUIDValid = id.deviceLUIDValid;
        v->subgroupSize = sg.subgroupSize;
        v->subgroupSupportedStages = sg.supportedStages;
        v->subgroupSupportedOperations = sg.supportedOperations;
        v->subgroupQuadOperationsInAllStages = sg.quadOperationsInAllStages;
        v->pointClippingBehavior = pc.pointClippingBehavior;
        v->maxMultiviewViewCount = mv.maxMultiviewViewCount;
        v->maxMultiviewInstanceIndex = mv.maxMultiviewInstanceIndex;
        v->protectedNoFault = pm.protectedNoFault;
        v->maxPerSetDescriptors = m3.maxPerSetDescriptors;
        v->maxMemoryAllocationSize = m3.maxMemoryAllocationSize;
    }
    if (found[1]) {
        VkPhysicalDeviceVulkan12Properties* v = (void*)found[1];
        v->driverID = dr.driverID;
        memcpy(v->driverName, dr.driverName, sizeof v->driverName);
        memcpy(v->driverInfo, dr.driverInfo, sizeof v->driverInfo);
        v->conformanceVersion = dr.conformanceVersion;
        v->denormBehaviorIndependence = fc.denormBehaviorIndependence;
        v->roundingModeIndependence = fc.roundingModeIndependence;
        v->shaderSignedZeroInfNanPreserveFloat16 = fc.shaderSignedZeroInfNanPreserveFloat16;
        v->shaderSignedZeroInfNanPreserveFloat32 = fc.shaderSignedZeroInfNanPreserveFloat32;
        v->shaderSignedZeroInfNanPreserveFloat64 = fc.shaderSignedZeroInfNanPreserveFloat64;
        v->shaderDenormPreserveFloat16 = fc.shaderDenormPreserveFloat16;
        v->shaderDenormPreserveFloat32 = fc.shaderDenormPreserveFloat32;
        v->shaderDenormPreserveFloat64 = fc.shaderDenormPreserveFloat64;
        v->shaderDenormFlushToZeroFloat16 = fc.shaderDenormFlushToZeroFloat16;
        v->shaderDenormFlushToZeroFloat32 = fc.shaderDenormFlushToZeroFloat32;
        v->shaderDenormFlushToZeroFloat64 = fc.shaderDenormFlushToZeroFloat64;
        v->shaderRoundingModeRTEFloat16 = fc.shaderRoundingModeRTEFloat16;
        v->shaderRoundingModeRTEFloat32 = fc.shaderRoundingModeRTEFloat32;
        v->shaderRoundingModeRTEFloat64 = fc.shaderRoundingModeRTEFloat64;
        v->shaderRoundingModeRTZFloat16 = fc.shaderRoundingModeRTZFloat16;
        v->shaderRoundingModeRTZFloat32 = fc.shaderRoundingModeRTZFloat32;
        v->shaderRoundingModeRTZFloat64 = fc.shaderRoundingModeRTZFloat64;
        // Descriptor indexing's limits: the structure's fields from maxUpdateAfterBind... on are
        // the same, in the same order.
        memcpy(&v->maxUpdateAfterBindDescriptorsInAllPools, &di.maxUpdateAfterBindDescriptorsInAllPools,
               sizeof di - offsetof(VkPhysicalDeviceDescriptorIndexingProperties,
                                    maxUpdateAfterBindDescriptorsInAllPools));
        v->supportedDepthResolveModes = dsr.supportedDepthResolveModes;
        v->supportedStencilResolveModes = dsr.supportedStencilResolveModes;
        v->independentResolveNone = dsr.independentResolveNone;
        v->independentResolve = dsr.independentResolve;
        v->filterMinmaxSingleComponentFormats = VK_FALSE;
        v->filterMinmaxImageComponentMapping = VK_FALSE;
        v->maxTimelineSemaphoreValueDifference = ts.maxTimelineSemaphoreValueDifference;
        v->framebufferIntegerColorSampleCounts = VK_SAMPLE_COUNT_1_BIT;
    }
    if (found[2]) {
        VkPhysicalDeviceVulkan13Properties* v = (void*)found[2];
        v->minSubgroupSize = ssc.minSubgroupSize;
        v->maxSubgroupSize = ssc.maxSubgroupSize;
        v->maxComputeWorkgroupSubgroups = ssc.maxComputeWorkgroupSubgroups;
        v->requiredSubgroupSizeStages = ssc.requiredSubgroupSizeStages;
        v->maxInlineUniformBlockSize = iub.maxInlineUniformBlockSize;
        v->maxPerStageDescriptorInlineUniformBlocks = iub.maxPerStageDescriptorInlineUniformBlocks;
        v->maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks =
            iub.maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks;
        v->maxDescriptorSetInlineUniformBlocks = iub.maxDescriptorSetInlineUniformBlocks;
        v->maxDescriptorSetUpdateAfterBindInlineUniformBlocks =
            iub.maxDescriptorSetUpdateAfterBindInlineUniformBlocks;
        v->maxInlineUniformTotalSize = iub.maxInlineUniformBlockSize * iub.maxDescriptorSetInlineUniformBlocks;
        v->storageTexelBufferOffsetAlignmentBytes = tba.storageTexelBufferOffsetAlignmentBytes;
        v->storageTexelBufferOffsetSingleTexelAlignment = tba.storageTexelBufferOffsetSingleTexelAlignment;
        v->uniformTexelBufferOffsetAlignmentBytes = tba.uniformTexelBufferOffsetAlignmentBytes;
        v->uniformTexelBufferOffsetSingleTexelAlignment = tba.uniformTexelBufferOffsetSingleTexelAlignment;
        v->maxBufferSize = m3.maxMemoryAllocationSize;
    }
    relink(out, found, 3);
}

// The 1.2 and 1.3 features this adapter does itself, reported present.
static void VKAPI_CALL GetPhysicalDeviceFeatures2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* out) {
    Physical* p;
    int a = adapted(pd, &p);
    if (!a) {
        p->instance->GetPhysicalDeviceFeatures2(pd, out);
        return;
    }
    static const VkStructureType core[] = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
                                           VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                           VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    Header* found[3] = {0};
    unlink(out, core, 3, found);
    VkPhysicalDevice16BitStorageFeatures s16 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES};
    VkPhysicalDeviceMultiviewFeatures mv = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES};
    VkPhysicalDeviceVariablePointersFeatures vp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES};
    VkPhysicalDeviceProtectedMemoryFeatures pm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES};
    VkPhysicalDeviceSamplerYcbcrConversionFeatures yc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES};
    VkPhysicalDeviceShaderDrawParametersFeatures dp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES};
    VkPhysicalDevice8BitStorageFeatures s8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES};
    VkPhysicalDeviceShaderFloat16Int8Features f16 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
    VkPhysicalDeviceDescriptorIndexingFeatures di = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES};
    VkPhysicalDeviceScalarBlockLayoutFeatures sbl = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES};
    VkPhysicalDeviceImagelessFramebufferFeatures ifb = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES};
    VkPhysicalDeviceUniformBufferStandardLayoutFeatures ubsl = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES};
    VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures set = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES};
    VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures sdsl = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES};
    VkPhysicalDeviceHostQueryResetFeatures hqr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES};
    VkPhysicalDeviceTimelineSemaphoreFeatures ts = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
    VkPhysicalDeviceBufferDeviceAddressFeatures bda = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceVulkanMemoryModelFeatures vmm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES};
    VkPhysicalDeviceImageRobustnessFeatures ir = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES};
    VkPhysicalDeviceInlineUniformBlockFeatures iub = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES};
    VkPhysicalDevicePipelineCreationCacheControlFeatures pccc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES};
    VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures dth = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES};
    VkPhysicalDeviceSubgroupSizeControlFeatures ssc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES};
    VkPhysicalDeviceTextureCompressionASTCHDRFeatures astc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXTURE_COMPRESSION_ASTC_HDR_FEATURES};
    void* tail = out;
    while (((Header*)tail)->pNext) tail = ((Header*)tail)->pNext;
    Header* last = tail;
#define CH(s, cond)                    \
    if (cond) {                        \
        ((Header*)tail)->pNext = &(s); \
        tail = &(s);                   \
    }
    CH(s16, 1) CH(mv, 1) CH(vp, 1) CH(pm, 1) CH(yc, 1) CH(dp, 1)
    CH(s8, has_ext(p, "VK_KHR_8bit_storage"))
    CH(f16, has_ext(p, "VK_KHR_shader_float16_int8"))
    CH(di, has_ext(p, "VK_EXT_descriptor_indexing"))
    CH(sbl, has_ext(p, "VK_EXT_scalar_block_layout"))
    CH(ifb, has_ext(p, "VK_KHR_imageless_framebuffer"))
    CH(ubsl, has_ext(p, "VK_KHR_uniform_buffer_standard_layout"))
    CH(set, has_ext(p, "VK_KHR_shader_subgroup_extended_types"))
    CH(sdsl, has_ext(p, "VK_KHR_separate_depth_stencil_layouts"))
    CH(hqr, has_ext(p, "VK_EXT_host_query_reset"))
    CH(ts, has_ext(p, "VK_KHR_timeline_semaphore"))
    CH(bda, has_ext(p, "VK_KHR_buffer_device_address"))
    CH(vmm, has_ext(p, "VK_KHR_vulkan_memory_model"))
    CH(ir, has_ext(p, "VK_EXT_image_robustness"))
    CH(iub, has_ext(p, "VK_EXT_inline_uniform_block"))
    CH(pccc, has_ext(p, "VK_EXT_pipeline_creation_cache_control"))
    CH(dth, has_ext(p, "VK_EXT_shader_demote_to_helper_invocation"))
    CH(ssc, has_ext(p, "VK_EXT_subgroup_size_control"))
    CH(astc, has_ext(p, "VK_EXT_texture_compression_astc_hdr"))
#undef CH
    ((Header*)tail)->pNext = NULL;
    p->instance->GetPhysicalDeviceFeatures2(pd, out);
    last->pNext = NULL;
    if (p->int64) out->features.shaderInt64 = VK_TRUE;
    if (found[0]) {
        VkPhysicalDeviceVulkan11Features* v = (void*)found[0];
        v->storageBuffer16BitAccess = s16.storageBuffer16BitAccess;
        v->uniformAndStorageBuffer16BitAccess = s16.uniformAndStorageBuffer16BitAccess;
        v->storagePushConstant16 = s16.storagePushConstant16;
        v->storageInputOutput16 = s16.storageInputOutput16;
        v->multiview = mv.multiview;
        v->multiviewGeometryShader = mv.multiviewGeometryShader;
        v->multiviewTessellationShader = mv.multiviewTessellationShader;
        v->variablePointersStorageBuffer = vp.variablePointersStorageBuffer;
        v->variablePointers = vp.variablePointers;
        v->protectedMemory = pm.protectedMemory;
        v->samplerYcbcrConversion = yc.samplerYcbcrConversion;
        v->shaderDrawParameters = dp.shaderDrawParameters;
    }
    if (found[1]) {
        VkPhysicalDeviceVulkan12Features* v = (void*)found[1];
        v->samplerMirrorClampToEdge = has_ext(p, "VK_KHR_sampler_mirror_clamp_to_edge");
        v->drawIndirectCount = has_ext(p, "VK_KHR_draw_indirect_count");
        v->storageBuffer8BitAccess = s8.storageBuffer8BitAccess;
        v->uniformAndStorageBuffer8BitAccess = s8.uniformAndStorageBuffer8BitAccess;
        v->storagePushConstant8 = s8.storagePushConstant8;
        v->shaderBufferInt64Atomics = VK_FALSE;
        v->shaderSharedInt64Atomics = VK_FALSE;
        v->shaderFloat16 = f16.shaderFloat16;
        v->shaderInt8 = f16.shaderInt8;
        v->descriptorIndexing = has_ext(p, "VK_EXT_descriptor_indexing");
        // The descriptor indexing features: the same fields, in the same order.
        memcpy(&v->shaderInputAttachmentArrayDynamicIndexing, &di.shaderInputAttachmentArrayDynamicIndexing,
               sizeof di - offsetof(VkPhysicalDeviceDescriptorIndexingFeatures,
                                    shaderInputAttachmentArrayDynamicIndexing));
        v->samplerFilterMinmax = has_ext(p, "VK_EXT_sampler_filter_minmax");
        v->scalarBlockLayout = sbl.scalarBlockLayout;
        v->imagelessFramebuffer = ifb.imagelessFramebuffer;
        v->uniformBufferStandardLayout = ubsl.uniformBufferStandardLayout;
        v->shaderSubgroupExtendedTypes = set.shaderSubgroupExtendedTypes;
        v->separateDepthStencilLayouts = sdsl.separateDepthStencilLayouts;
        v->hostQueryReset = hqr.hostQueryReset;
        v->timelineSemaphore = ts.timelineSemaphore;
        v->bufferDeviceAddress = bda.bufferDeviceAddress;
        v->bufferDeviceAddressCaptureReplay = bda.bufferDeviceAddressCaptureReplay;
        v->bufferDeviceAddressMultiDevice = bda.bufferDeviceAddressMultiDevice;
        v->vulkanMemoryModel = vmm.vulkanMemoryModel;
        v->vulkanMemoryModelDeviceScope = vmm.vulkanMemoryModelDeviceScope;
        v->vulkanMemoryModelAvailabilityVisibilityChains = vmm.vulkanMemoryModelAvailabilityVisibilityChains;
        v->shaderOutputViewportIndex = has_ext(p, "VK_EXT_shader_viewport_index_layer");
        v->shaderOutputLayer = has_ext(p, "VK_EXT_shader_viewport_index_layer");
        v->subgroupBroadcastDynamicId = VK_FALSE;
    }
    if (found[2]) {
        VkPhysicalDeviceVulkan13Features* v = (void*)found[2];
        v->robustImageAccess = ir.robustImageAccess;
        v->inlineUniformBlock = iub.inlineUniformBlock;
        v->descriptorBindingInlineUniformBlockUpdateAfterBind = iub.descriptorBindingInlineUniformBlockUpdateAfterBind;
        v->pipelineCreationCacheControl = pccc.pipelineCreationCacheControl;
        v->privateData = VK_FALSE;
        v->shaderDemoteToHelperInvocation = dth.shaderDemoteToHelperInvocation;
        v->shaderTerminateInvocation = VK_TRUE;            // as OpKill
        v->subgroupSizeControl = ssc.subgroupSizeControl;
        v->computeFullSubgroups = ssc.computeFullSubgroups;
        v->synchronization2 = VK_TRUE;                     // in synchronization's terms
        v->textureCompressionASTC_HDR = astc.textureCompressionASTC_HDR;
        v->shaderZeroInitializeWorkgroupMemory = VK_TRUE;  // native ext or entry-block OpStore+barrier
        v->dynamicRendering = VK_TRUE;                     // through render passes
        v->shaderIntegerDotProduct = VK_FALSE;
        v->maintenance4 = VK_TRUE;                         // the questions answered here
    }
    relink(out, found, 3);
}

static void VKAPI_CALL GetPhysicalDeviceFeatures(VkPhysicalDevice pd, VkPhysicalDeviceFeatures* out) {
    Physical* p;
    adapted(pd, &p);
    PFN_vkGetPhysicalDeviceFeatures get = (PFN_vkGetPhysicalDeviceFeatures)p->instance->gipa(
        p->instance->handle, "vkGetPhysicalDeviceFeatures");
    get(pd, out);
    if (p->int64) out->shaderInt64 = VK_TRUE;
}

static void VKAPI_CALL GetPhysicalDeviceFormatProperties2(VkPhysicalDevice pd, VkFormat f,
                                                          VkFormatProperties2* out) {
    Physical* p;
    int a = adapted(pd, &p);
    static const VkStructureType three[] = {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    Header* found[1] = {0};
    if (a) unlink(out, three, 1, found);
    p->instance->GetPhysicalDeviceFormatProperties2(pd, f, out);
    if (found[0]) {
        VkFormatProperties3* v = (void*)found[0];
        v->linearTilingFeatures = out->formatProperties.linearTilingFeatures;
        v->optimalTilingFeatures = out->formatProperties.optimalTilingFeatures;
        v->bufferFeatures = out->formatProperties.bufferFeatures;
        relink(out, found, 1);
    }
}

// ---- device extensions ----

static const char RASTER_ORDER_EXT[] = "VK_EXT_rasterization_order_attachment_access";
static const char RASTER_ORDER_ARM[] = "VK_ARM_rasterization_order_attachment_access";

static VkResult VKAPI_CALL EnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char* layer,
                                                              uint32_t* n,
                                                              VkExtensionProperties* out) {
    Physical* p;
    int a = adapted(pd, &p);
    if (!a || layer || !has_ext(p, RASTER_ORDER_ARM) || has_ext(p, RASTER_ORDER_EXT))
        return p->instance->EnumerateDeviceExtensionProperties(pd, layer, n, out);
    uint32_t total = p->next + 1;
    if (!out) {
        *n = total;
        return VK_SUCCESS;
    }
    uint32_t k = 0;
    for (; k < *n && k < p->next; k++) out[k] = p->exts[k];
    if (k < *n) {
        VkExtensionProperties e = {{0}, 1};
        memcpy(e.extensionName, RASTER_ORDER_EXT, sizeof RASTER_ORDER_EXT);
        out[k++] = e;
    }
    *n = k;
    return k < total ? VK_INCOMPLETE : VK_SUCCESS;
}

// ---- device creation ----

static const char* const promoted[][2] = {
    // Where the runtime enables a 1.2 or 1.3 feature, the extension it came from.
    {"VK_KHR_8bit_storage", NULL},
    {"VK_KHR_shader_float16_int8", NULL},
    {"VK_EXT_descriptor_indexing", NULL},
    {"VK_EXT_scalar_block_layout", NULL},
    {"VK_KHR_uniform_buffer_standard_layout", NULL},
    {"VK_KHR_shader_subgroup_extended_types", NULL},
    {"VK_KHR_separate_depth_stencil_layouts", NULL},
    {"VK_EXT_host_query_reset", NULL},
    {"VK_KHR_timeline_semaphore", NULL},
    {"VK_KHR_buffer_device_address", NULL},
    {"VK_KHR_vulkan_memory_model", NULL},
    {"VK_KHR_sampler_mirror_clamp_to_edge", NULL},
    {"VK_KHR_create_renderpass2", NULL},
    {"VK_KHR_depth_stencil_resolve", NULL},
    {"VK_KHR_driver_properties", NULL},
    {"VK_KHR_shader_float_controls", NULL},
    {"VK_KHR_spirv_1_4", NULL},
    {"VK_KHR_imageless_framebuffer", NULL},
    {"VK_EXT_image_robustness", NULL},
    {"VK_EXT_inline_uniform_block", NULL},
    {"VK_EXT_pipeline_creation_cache_control", NULL},
    {"VK_KHR_zero_initialize_workgroup_memory", NULL},
    {"VK_EXT_shader_demote_to_helper_invocation", NULL},
    {"VK_EXT_subgroup_size_control", NULL},
    {"VK_EXT_texel_buffer_alignment", NULL},
    {"VK_EXT_texture_compression_astc_hdr", NULL},
    {"VK_EXT_tooling_info", NULL},
    {"VK_KHR_format_feature_flags2", NULL},
};

static VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo* info,
                                        const VkAllocationCallbacks* alloc, VkDevice* out);

static PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice dev, const char* name);

// The device-level names this adapter answers, and its function for each.
typedef struct {
    const char* name;
    PFN_vkVoidFunction fn;
} Entry;

#define E(n) {"vk" #n, (PFN_vkVoidFunction)n}
static const Entry device_entries[] = {
    E(CmdPipelineBarrier2), {"vkCmdPipelineBarrier2KHR", (PFN_vkVoidFunction)CmdPipelineBarrier2},
    E(CmdWriteTimestamp2), {"vkCmdWriteTimestamp2KHR", (PFN_vkVoidFunction)CmdWriteTimestamp2},
    E(QueueSubmit2), {"vkQueueSubmit2KHR", (PFN_vkVoidFunction)QueueSubmit2},
    E(CmdCopyImage), E(CmdBlitImage), E(CmdCopyBufferToImage), E(CmdCopyImageToBuffer),
    E(CmdClearColorImage), E(CmdClearDepthStencilImage), E(CmdResolveImage),
    E(UpdateDescriptorSets), E(CreateImage), E(DestroyImage), E(CreateImageView),
    E(DestroyImageView), E(CreateRenderPass2),
    E(CmdBeginRendering), {"vkCmdBeginRenderingKHR", (PFN_vkVoidFunction)CmdBeginRendering},
    E(CmdEndRendering), {"vkCmdEndRenderingKHR", (PFN_vkVoidFunction)CmdEndRendering},
    E(AllocateCommandBuffers), E(FreeCommandBuffers), E(BeginCommandBuffer), E(EndCommandBuffer),
    E(ResetCommandBuffer), E(ResetCommandPool), E(DestroyCommandPool),
    E(CreateGraphicsPipelines), E(DestroyPipeline), E(CmdBindPipeline), E(CmdDraw),
    E(CmdDrawIndexed), E(CmdDrawIndirect), E(CmdDrawIndexedIndirect),
    E(CmdSetCullMode), E(CmdSetFrontFace), E(CmdSetPrimitiveTopology),
    E(CmdSetPrimitiveRestartEnable), E(CmdSetRasterizerDiscardEnable), E(CmdSetDepthBiasEnable),
    E(CmdSetDepthTestEnable), E(CmdSetDepthWriteEnable), E(CmdSetDepthCompareOp),
    E(CmdSetStencilTestEnable), E(CmdSetStencilOp), E(CmdSetViewportWithCount),
    E(CmdSetScissorWithCount), E(GetDeviceBufferMemoryRequirements),
    E(GetDeviceImageMemoryRequirements), E(CreateShaderModule), E(GetDeviceQueue),
    E(GetDeviceQueue2), E(GetDeviceProcAddr),
};
#undef E

// 1.2 core names the driver knows by their extension's.
static const char* const aliases[][2] = {
    {"vkGetBufferDeviceAddress", "vkGetBufferDeviceAddressKHR"},
    {"vkGetBufferOpaqueCaptureAddress", "vkGetBufferOpaqueCaptureAddressKHR"},
    {"vkGetDeviceMemoryOpaqueCaptureAddress", "vkGetDeviceMemoryOpaqueCaptureAddressKHR"},
    {"vkWaitSemaphores", "vkWaitSemaphoresKHR"},
    {"vkSignalSemaphore", "vkSignalSemaphoreKHR"},
    {"vkGetSemaphoreCounterValue", "vkGetSemaphoreCounterValueKHR"},
    {"vkResetQueryPool", "vkResetQueryPoolEXT"},
    {"vkCreateRenderPass2", "vkCreateRenderPass2KHR"},
    {"vkCmdBeginRenderPass2", "vkCmdBeginRenderPass2KHR"},
    {"vkCmdNextSubpass2", "vkCmdNextSubpass2KHR"},
    {"vkCmdEndRenderPass2", "vkCmdEndRenderPass2KHR"},
    {"vkCmdDrawIndirectCount", "vkCmdDrawIndirectCountKHR"},
    {"vkCmdDrawIndexedIndirectCount", "vkCmdDrawIndexedIndirectCountKHR"},
};

static PFN_vkVoidFunction driver_fn(Device* d, const char* name) {
    PFN_vkVoidFunction f = d->gdpa(d->handle, name);
    if (f) return f;
    for (size_t i = 0; i < sizeof aliases / sizeof *aliases; i++)
        if (!strcmp(name, aliases[i][0])) return d->gdpa(d->handle, aliases[i][1]);
    return NULL;
}

static PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice dev, const char* name) {
    Device* d = device_of(dev);
    if (!d) return NULL;
    if (d->physical->adapted)
        for (size_t i = 0; i < sizeof device_entries / sizeof *device_entries; i++)
            if (!strcmp(name, device_entries[i].name)) return device_entries[i].fn;
    return d->physical->adapted ? driver_fn(d, name) : d->gdpa(dev, name);
}

static void add_name(const char*** names, uint32_t* n, const char* name) {
    for (uint32_t i = 0; i < *n; i++)
        if (!strcmp((*names)[i], name)) return;
    *names = realloc(*names, (*n + 1) * sizeof **names);
    (*names)[(*n)++] = name;
}

static VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo* info,
                                        const VkAllocationCallbacks* alloc, VkDevice* out) {
    Physical* p;
    int a = adapted(pd, &p);
    Instance* in = p->instance;
    if (!a) {
        VkResult r = in->CreateDevice(pd, info, alloc, out);
        if (r == VK_SUCCESS) {
            Device* d = calloc(1, sizeof *d);
            d->handle = *out;
            d->physical = p;
            d->gdpa = (PFN_vkGetDeviceProcAddr)in->gipa(in->handle, "vkGetDeviceProcAddr");
            map_put(&devices, H(*out), d);
        }
        return r;
    }
    VkDeviceCreateInfo c = *info;
    // The core structures out; the extension structures they were promoted from in.
    static const VkStructureType core[] = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
                                           VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                           VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    Header* found[3] = {0};
    for (const Header* h = info->pNext; h; h = h->pNext)
        for (int t = 0; t < 3; t++)
            if (h->sType == core[t]) found[t] = (Header*)h;
    VkPhysicalDevice16BitStorageFeatures s16 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES};
    VkPhysicalDeviceMultiviewFeatures mv = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES};
    VkPhysicalDeviceVariablePointersFeatures vp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES};
    VkPhysicalDeviceSamplerYcbcrConversionFeatures yc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES};
    VkPhysicalDeviceShaderDrawParametersFeatures dp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES};
    VkPhysicalDevice8BitStorageFeatures s8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES};
    VkPhysicalDeviceShaderFloat16Int8Features f16 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
    VkPhysicalDeviceDescriptorIndexingFeatures di = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES};
    VkPhysicalDeviceScalarBlockLayoutFeatures sbl = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES};
    VkPhysicalDeviceUniformBufferStandardLayoutFeatures ubsl = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES};
    VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures set = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES};
    VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures sdsl = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES};
    VkPhysicalDeviceHostQueryResetFeatures hqr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES};
    VkPhysicalDeviceTimelineSemaphoreFeatures ts = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
    VkPhysicalDeviceBufferDeviceAddressFeatures bda = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceVulkanMemoryModelFeatures vmm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES};
    VkPhysicalDeviceImageRobustnessFeatures ir = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES};
    VkPhysicalDeviceInlineUniformBlockFeatures iub = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES};
    VkPhysicalDevicePipelineCreationCacheControlFeatures pccc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES};
    VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures dth = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES};
    VkPhysicalDeviceSubgroupSizeControlFeatures ssc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES};
    VkPhysicalDeviceTextureCompressionASTCHDRFeatures astc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXTURE_COMPRESSION_ASTC_HDR_FEATURES};
    VkPhysicalDeviceZeroInitializeWorkgroupMemoryFeatures ziwm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ZERO_INITIALIZE_WORKGROUP_MEMORY_FEATURES};
    const VkPhysicalDeviceVulkan11Features* v11 = (void*)found[0];
    const VkPhysicalDeviceVulkan12Features* v12 = (void*)found[1];
    const VkPhysicalDeviceVulkan13Features* v13 = (void*)found[2];
    const char** names = NULL;
    uint32_t nnames = 0;
    for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
        const char* name = info->ppEnabledExtensionNames[i];
        if (!strcmp(name, RASTER_ORDER_EXT) && !has_ext(p, RASTER_ORDER_EXT)) name = RASTER_ORDER_ARM;
        add_name(&names, &nnames, name);
    }
    for (size_t i = 0; i < sizeof promoted / sizeof *promoted; i++)
        if (has_ext(p, promoted[i][0])) add_name(&names, &nnames, promoted[i][0]);
    Header* ours[32];
    int nours = 0;
#define OURS(s) ours[nours++] = (Header*)&(s)
    if (v11) {
        s16.storageBuffer16BitAccess = v11->storageBuffer16BitAccess;
        s16.uniformAndStorageBuffer16BitAccess = v11->uniformAndStorageBuffer16BitAccess;
        s16.storagePushConstant16 = v11->storagePushConstant16;
        s16.storageInputOutput16 = v11->storageInputOutput16;
        mv.multiview = v11->multiview;
        mv.multiviewGeometryShader = v11->multiviewGeometryShader;
        mv.multiviewTessellationShader = v11->multiviewTessellationShader;
        vp.variablePointersStorageBuffer = v11->variablePointersStorageBuffer;
        vp.variablePointers = v11->variablePointers;
        yc.samplerYcbcrConversion = v11->samplerYcbcrConversion;
        dp.shaderDrawParameters = v11->shaderDrawParameters;
        OURS(s16); OURS(mv); OURS(vp); OURS(yc); OURS(dp);
    }
    if (v12) {
        s8.storageBuffer8BitAccess = v12->storageBuffer8BitAccess;
        s8.uniformAndStorageBuffer8BitAccess = v12->uniformAndStorageBuffer8BitAccess;
        s8.storagePushConstant8 = v12->storagePushConstant8;
        f16.shaderFloat16 = v12->shaderFloat16;
        f16.shaderInt8 = v12->shaderInt8;
        memcpy(&di.shaderInputAttachmentArrayDynamicIndexing, &v12->shaderInputAttachmentArrayDynamicIndexing,
               sizeof di - offsetof(VkPhysicalDeviceDescriptorIndexingFeatures,
                                    shaderInputAttachmentArrayDynamicIndexing));
        sbl.scalarBlockLayout = v12->scalarBlockLayout;
        ubsl.uniformBufferStandardLayout = v12->uniformBufferStandardLayout;
        set.shaderSubgroupExtendedTypes = v12->shaderSubgroupExtendedTypes;
        sdsl.separateDepthStencilLayouts = v12->separateDepthStencilLayouts;
        hqr.hostQueryReset = v12->hostQueryReset;
        ts.timelineSemaphore = v12->timelineSemaphore;
        bda.bufferDeviceAddress = v12->bufferDeviceAddress;
        bda.bufferDeviceAddressCaptureReplay = v12->bufferDeviceAddressCaptureReplay;
        vmm.vulkanMemoryModel = v12->vulkanMemoryModel;
        vmm.vulkanMemoryModelDeviceScope = v12->vulkanMemoryModelDeviceScope;
        vmm.vulkanMemoryModelAvailabilityVisibilityChains = v12->vulkanMemoryModelAvailabilityVisibilityChains;
        if (has_ext(p, "VK_KHR_8bit_storage")) OURS(s8);
        if (has_ext(p, "VK_KHR_shader_float16_int8")) OURS(f16);
        if (has_ext(p, "VK_EXT_descriptor_indexing")) OURS(di);
        if (has_ext(p, "VK_EXT_scalar_block_layout")) OURS(sbl);
        if (has_ext(p, "VK_KHR_uniform_buffer_standard_layout")) OURS(ubsl);
        if (has_ext(p, "VK_KHR_shader_subgroup_extended_types")) OURS(set);
        if (has_ext(p, "VK_KHR_separate_depth_stencil_layouts")) OURS(sdsl);
        if (has_ext(p, "VK_EXT_host_query_reset")) OURS(hqr);
        if (has_ext(p, "VK_KHR_timeline_semaphore")) OURS(ts);
        if (has_ext(p, "VK_KHR_buffer_device_address")) OURS(bda);
        if (has_ext(p, "VK_KHR_vulkan_memory_model")) OURS(vmm);
        if (v12->shaderOutputLayer || v12->shaderOutputViewportIndex)
            add_name(&names, &nnames, "VK_EXT_shader_viewport_index_layer");
    }
    if (v13) {
        ir.robustImageAccess = v13->robustImageAccess;
        iub.inlineUniformBlock = v13->inlineUniformBlock;
        iub.descriptorBindingInlineUniformBlockUpdateAfterBind =
            v13->descriptorBindingInlineUniformBlockUpdateAfterBind;
        pccc.pipelineCreationCacheControl = v13->pipelineCreationCacheControl;
        dth.shaderDemoteToHelperInvocation = v13->shaderDemoteToHelperInvocation;
        ssc.subgroupSizeControl = v13->subgroupSizeControl;
        ssc.computeFullSubgroups = v13->computeFullSubgroups;
        astc.textureCompressionASTC_HDR = v13->textureCompressionASTC_HDR;
        ziwm.shaderZeroInitializeWorkgroupMemory = v13->shaderZeroInitializeWorkgroupMemory;
        if (has_ext(p, "VK_EXT_image_robustness")) OURS(ir);
        if (has_ext(p, "VK_EXT_inline_uniform_block")) OURS(iub);
        if (has_ext(p, "VK_EXT_pipeline_creation_cache_control")) OURS(pccc);
        if (has_ext(p, "VK_EXT_shader_demote_to_helper_invocation")) OURS(dth);
        if (has_ext(p, "VK_EXT_subgroup_size_control")) OURS(ssc);
        if (has_ext(p, "VK_EXT_texture_compression_astc_hdr")) OURS(astc);
        if (has_ext(p, "VK_KHR_zero_initialize_workgroup_memory")) OURS(ziwm);
    }
#undef OURS
    // The chain the driver sees: the caller's other structures as they are, then ours. The
    // caller's are chained through their own pNext, which may still point at a core structure:
    // those are taken out by relinking each structure's pNext to the next kept one, and put back
    // after the call.
    Header* kept[64];
    void* saved[64];
    int nkept = 0;
    for (Header* h = (Header*)info->pNext; h; h = h->pNext) {
        int t;
        for (t = 0; t < 3; t++)
            if (h->sType == core[t]) break;
        if (t < 3) continue;
        if (nkept < 64) kept[nkept++] = h;
    }
    for (int i = 0; i < nkept; i++) saved[i] = kept[i]->pNext;
    // shaderInt64 where it is reported for the driver: not asked of it.
    VkPhysicalDeviceFeatures2 features2;
    VkPhysicalDeviceFeatures features;
    for (int i = 0; i < nkept && p->int64; i++)
        if (kept[i]->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
            features2 = *(VkPhysicalDeviceFeatures2*)kept[i];
            features2.features.shaderInt64 = VK_FALSE;
            kept[i] = (Header*)&features2;
        }
    if (p->int64 && info->pEnabledFeatures) {
        features = *info->pEnabledFeatures;
        features.shaderInt64 = VK_FALSE;
        c.pEnabledFeatures = &features;
    }
    for (int i = 0; i < nkept; i++) kept[i]->pNext = i + 1 < nkept ? kept[i + 1] : (nours ? ours[0] : NULL);
    for (int i = 0; i < nours; i++) ours[i]->pNext = i + 1 < nours ? ours[i + 1] : NULL;
    c.pNext = nkept ? (void*)kept[0] : (nours ? (void*)ours[0] : NULL);
    c.enabledExtensionCount = nnames;
    c.ppEnabledExtensionNames = names;
    VkResult r = in->CreateDevice(pd, &c, alloc, out);
    for (int i = 0; i < nkept; i++) kept[i]->pNext = saved[i];
    free(names);
    if (r != VK_SUCCESS) {
        say("vkCreateDevice %d", r);
        return r;
    }
    Device* d = calloc(1, sizeof *d);
    d->handle = *out;
    d->physical = p;
    d->workgroup_zero =
        has_ext(p, "VK_KHR_zero_initialize_workgroup_memory") && ziwm.shaderZeroInitializeWorkgroupMemory;
    pthread_mutex_init(&d->lock, NULL);
    d->gdpa = (PFN_vkGetDeviceProcAddr)in->gipa(in->handle, "vkGetDeviceProcAddr");
#define FN(name) d->name = (PFN_vk##name)driver_fn(d, "vk" #name);
#include "vulkan_adapt_fns.inc"
#undef FN
    map_put(&devices, H(*out), d);
    int ordered = has_ext(p, RASTER_ORDER_EXT) || has_ext(p, RASTER_ORDER_ARM);
    say("device made: synchronization2, dynamic rendering, extended dynamic state and "
        "maintenance4 done here%s",
        ordered ? "; ordered attachment access bridged" : "");
    return VK_SUCCESS;
}

// ---- the instance ----

static VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* info,
                                          const VkAllocationCallbacks* a, VkInstance* out);

static int instance_has_adapted(Instance* in);
static PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance inst, const char* name);

static void VKAPI_CALL DestroyInstance(VkInstance inst, const VkAllocationCallbacks* a) {
    Instance* in = map_take(&instances, H(inst));
    if (in) {
        in->DestroyInstance(inst, a);
        free(in);
    }
}

static VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* info,
                                          const VkAllocationCallbacks* a, VkInstance* out) {
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)next_gipa(NULL, "vkCreateInstance");
    VkResult r = create(info, a, out);
    if (r != VK_SUCCESS) return r;
    Instance* in = calloc(1, sizeof *in);
    in->handle = *out;
    in->gipa = next_gipa;
    in->has_adapted = -1;
#define I(n) in->n = (PFN_vk##n)next_gipa(*out, "vk" #n)
    I(DestroyInstance);
    I(EnumeratePhysicalDevices);
    I(GetPhysicalDeviceProperties);
    I(GetPhysicalDeviceProperties2);
    I(GetPhysicalDeviceFeatures2);
    I(GetPhysicalDeviceFormatProperties2);
    I(EnumerateDeviceExtensionProperties);
    I(CreateDevice);
    I(GetDeviceProcAddr);
#undef I
    if (instance_has_adapted(in) < 0) {
        if (in->DestroyInstance) in->DestroyInstance(*out, a);
        free(in);
        *out = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    map_put(&instances, H(*out), in);
    return r;
}

#define E(n) {"vk" #n, (PFN_vkVoidFunction)n}
static const Entry instance_entries[] = {
    E(CreateInstance),
    E(DestroyInstance),
    E(EnumeratePhysicalDevices),
    E(GetPhysicalDeviceProperties),
    E(GetPhysicalDeviceProperties2),
    {"vkGetPhysicalDeviceProperties2KHR", (PFN_vkVoidFunction)GetPhysicalDeviceProperties2},
    E(GetPhysicalDeviceFeatures),
    E(GetPhysicalDeviceFeatures2),
    {"vkGetPhysicalDeviceFeatures2KHR", (PFN_vkVoidFunction)GetPhysicalDeviceFeatures2},
    E(GetPhysicalDeviceFormatProperties2),
    {"vkGetPhysicalDeviceFormatProperties2KHR", (PFN_vkVoidFunction)GetPhysicalDeviceFormatProperties2},
    E(CreateDevice),
    E(EnumerateDeviceExtensionProperties),
    E(GetDeviceProcAddr),
    E(GetInstanceProcAddr),
};
#undef E

static int instance_has_adapted(Instance* in) {
    int v = __atomic_load_n(&in->has_adapted, __ATOMIC_ACQUIRE);
    if (v >= 0) return v;
    if (!enabled()) {
        int expected = -1;
        __atomic_compare_exchange_n(&in->has_adapted, &expected, 0, 0, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
        return __atomic_load_n(&in->has_adapted, __ATOMIC_ACQUIRE) > 0;
    }
    if (!in->EnumeratePhysicalDevices || !in->GetPhysicalDeviceProperties) return -1;
    int probed = 0;
    int found = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        uint32_t count = 0;
        VkResult r = in->EnumeratePhysicalDevices(in->handle, &count, NULL);
        if (r != VK_SUCCESS) break;
        if (count == 0) {
            probed = 1;
            break;
        }
        VkPhysicalDevice* pds = calloc(count, sizeof *pds);
        if (!pds) break;
        r = in->EnumeratePhysicalDevices(in->handle, &count, pds);
        if (r == VK_SUCCESS) {
            for (uint32_t i = 0; i < count; i++) {
                VkPhysicalDeviceProperties props;
                in->GetPhysicalDeviceProperties(pds[i], &props);
                if (adaptable_api(props.apiVersion)) {
                    found = 1;
                    break;
                }
            }
            free(pds);
            probed = 1;
            break;
        }
        free(pds);
        if (r != VK_INCOMPLETE) break;
    }
    if (!probed) return -1;
    int expected = -1;
    if (!__atomic_compare_exchange_n(&in->has_adapted, &expected, found, 0, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE))
        return expected;
    return found;
}

static PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance inst, const char* name) {
    for (size_t i = 0; i < sizeof instance_entries / sizeof *instance_entries; i++)
        if (!strcmp(name, instance_entries[i].name)) return instance_entries[i].fn;
    // A device-level function asked of the instance: ours where an instance has an adapted
    // physical device, so entirely unadapted Vulkan 1.3 instances receive the driver's own.
    if (inst) {
        for (size_t i = 0; i < sizeof device_entries / sizeof *device_entries; i++) {
            if (!strcmp(name, device_entries[i].name)) {
                Instance* in = map_get(&instances, H(inst));
                if (in) {
                    int adapted = instance_has_adapted(in);
                    if (adapted > 0) return device_entries[i].fn;
                    if (adapted < 0) return NULL;
                }
                break;
            }
        }
    }
    PFN_vkVoidFunction f = next_gipa(inst, name);
    if (!f && inst && !strcmp(name, "vkGetPhysicalDeviceToolProperties"))
        f = next_gipa(inst, "vkGetPhysicalDeviceToolPropertiesEXT");
    return f;
}

PFN_vkGetInstanceProcAddr vulkan_adapt(PFN_vkGetInstanceProcAddr next) {
    if (!enabled() || !next) return next;
    next_gipa = next;
    say("on: Vulkan 1.1 and 1.2 devices are shown as 1.3");
    return GetInstanceProcAddr;
}
