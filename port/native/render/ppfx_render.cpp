// The native PPFX renderer (docs/NATIVE_R3.md, docs/NATIVE_R3B.md): a thread
// of its own, with a Vulkan queue and command pool of its own on the existing
// renderer's device, rendering PPFX's records (ppfx_recorder.cpp) into images
// of its own.
//
// From a record's explicit description (ppfx_native.h State): its programs go
// through the same translators and the shared SPIR-V cache, with the
// parameters the record's own fields give (the textures' formats, the
// samplers, the surface); the vertex inputs through the toolkit's vertex
// fetch, from the record's snapshot of their bytes; the render state straight
// into the pipeline. No register file is read or written here: where a
// toolkit helper takes a hardware word (the translators' shader control,
// the remap crossbar), it is made right at the call from the record's
// fields.
//
// Images. A surface address PPFX renders to gets a native image of its own
// (the target registry); the engine's surfaces are never bound here. What
// PPFX reads that other work produced arrives through the bridge: the walker
// copies the engine's surface, in the engine's own command stream, into a
// slot image, and the record names the slot and the semaphore that orders
// it; the copy into the native image happens here, after the wait. A small
// static texture comes from the bytes the recorder took. A draw that samples
// its own target samples a copy taken just before it, as the engine's does.
//
// Synchronisation within the native queue (DOTHEROES_PPFX_BARRIERS): by
// default each image's last write and reads since are tracked and each
// access gets the barrier its hazard needs, in the layout it needs
// (R2's executor, r1_replay.c r2_access); "full" is R3's way -- every image
// in GENERAL and a full barrier between operations -- kept for comparison.
// Across queues: the engine's copies into slots are ordered by the
// semaphore their submission signals, waited on before the first record that
// needs them.
//
// Lifetime. Work is recorded into batches (a command buffer, a fence, a
// descriptor pool, an upload buffer and timestamp queries each), submitted at
// frame ends and when they fill. A batch's completion (its fence) releases
// what it used: slots go back to the bridge, retired images are destroyed,
// comparisons run. Records are released to the recorder (`done`) once
// recorded: nothing here reads a record after that.
//
// R4's handbacks (docs/NATIVE_R4.md): the walker asks for the native image of
// a surface the engine is about to use (handback_take); this thread
// finishes every record walked, puts the image in TRANSFER_SRC (or GENERAL),
// and submits with a semaphore the engine's next submission waits on. The
// record the walker reaches next waits for an engine signal past that copy
// (so nothing here touches the image while the engine reads it) and frees
// the semaphore once its own batch is done.
//
// Comparison. For the records the walker copied the engine's output of
// (compare_wanted), the native output is read back after the record and
// compared byte for byte once both copies are complete. Every comparison
// asked for ends as exactly one of: equal, differ, skipped (and why), or
// unfinished at exit (render_drain waits for the in-flight ones first).
// DOTHEROES_PPFX_DUMP=<dir>: the first differing outputs, both sides, raw.

#define VK_NO_PROTOTYPES
#include <algorithm>
#include <atomic>
#include <vulkan/vulkan.h>

#include "ppfx_native.h"
#include "shader_discovery.h"   // M9.2a: the inventory checks recorded recipes (recipe_views)

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <unordered_map>
#include <vector>
#include <unordered_set>
#include <regex>
#ifdef _WIN32
#include <windows.h>
#endif

#include "rsx_dispatch.h"
#include "rsx_draw_engine.h"
#include "rsx_fp_decompiler.h"
#include "rsx_shader_spirv.h"
#include "rsx_texture_layout.h"
#include "rsx_vertex_compact.h"
#include "rsx_vertex_formats.h"
#include "rsx_vp_decompiler.h"
#include "rsx_vulkan_bridge.h"
#include "ps3emu/ps3_ftrace.h"   // the compile log's clock: the backend's (M9.0)

extern "C" uint8_t* vm_base;
extern "C" uint32_t cellGcmResolveLocated(int local, uint32_t offset);
extern "C" int g_dotheroes_native_present;   // main.cpp (R6)

// port/diag/game_log.h, in the game's executable: weak here, so a program linking this library without it still links
extern "C" int dh_log_session_active(void) __attribute__((weak));
// M11.0f: the developer tools' coverage (port/devtools): each pipeline built in play that the preparation had not made
extern "C" void (*g_ppfx_unforeseen_hook)(uint64_t key, const char* kind, double ms);
extern "C" void dh_log(int level, const char* tag, const char* fmt, ...) __attribute__((weak, format(printf, 3, 4)));

namespace ppfx {
namespace {
// R7 (docs/NATIVE_R7.md): defined with the R7 operations below
int r7_on();
int occ_legacy();
void r7_unmodelled(const Raster& ra, uint32_t prim);

// ---- Vulkan entry points ------------------------------------------------------

#define PPFX_VK_DEVICE(X) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) \
    X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateBuffer) X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateSampler) \
    X(vkCreateRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) X(vkCreateShaderModule) \
    X(vkDestroyShaderModule) X(vkCreateGraphicsPipelines) X(vkCreatePipelineLayout) \
    X(vkCreateDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkResetDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) \
    X(vkResetCommandBuffer) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCmdBeginRenderPass) \
    X(vkCmdEndRenderPass) X(vkCmdBindPipeline) X(vkCmdSetViewport) X(vkCmdSetScissor) \
    X(vkCmdSetStencilReference) X(vkCmdSetDepthBias) X(vkCmdSetBlendConstants) X(vkCmdBindDescriptorSets) \
    X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) X(vkCmdDraw) X(vkCmdPipelineBarrier) \
    X(vkCmdCopyImage) X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdCopyBuffer) \
    X(vkCmdClearAttachments) X(vkCmdWriteTimestamp) X(vkCmdResetQueryPool) X(vkCreateQueryPool) \
    X(vkGetQueryPoolResults) X(vkCreateFence) X(vkGetFenceStatus) X(vkResetFences) X(vkWaitForFences) \
    X(vkQueueSubmit) X(vkCreateSemaphore) X(vkCmdBlitImage) X(vkCmdBeginQuery) X(vkCmdEndQuery) \
    X(vkCreatePipelineCache) X(vkDestroyPipelineCache) X(vkGetPipelineCacheData) X(vkDestroyPipeline)

struct Fn {
#define X(f) PFN_##f f;
    PPFX_VK_DEVICE(X)
#undef X
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
    PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties;
} F;

// R5: asp's consecutive draws into the same targets share one render pass
// (DOTHEROES_ASP_PASS_MERGE=0: a pass a draw, as before). The pass is left
// open after a draw; anything that must be recorded outside a render pass
// -- a barrier, a copy, a clear of an image, a query reset, another pass,
// the command buffer's end -- ends it first: those entry points of F are
// wrapped at init. A command buffer reset forgets it; a framebuffer
// destroyed while its pass is open ends it.
int asp_native();
int pass_merge()
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("DOTHEROES_ASP_PASS_MERGE"); on = asp_native() && !(e && *e == '0'); }
    return on;
}
struct OpenPass { VkCommandBuffer cb; VkRenderPass rp; VkFramebuffer fb; uint32_t w, h; } s_open = {};
uint64_t s_pass_merged = 0;
PFN_vkCmdEndRenderPass s_real_end_pass;
void end_open_pass(VkCommandBuffer cb)
{
    if (s_open.cb && s_open.cb == cb) { s_open.cb = VK_NULL_HANDLE; s_real_end_pass(cb); }
}
#define PASS_WRAP(name, params, args) \
    PFN_##name s_real_##name; \
    VKAPI_ATTR void VKAPI_CALL w_##name params { end_open_pass(cb); s_real_##name args; }
PASS_WRAP(vkCmdPipelineBarrier, (VkCommandBuffer cb, VkPipelineStageFlags a, VkPipelineStageFlags b, VkDependencyFlags c, uint32_t d,
                                 const VkMemoryBarrier* e, uint32_t f, const VkBufferMemoryBarrier* g, uint32_t h,
                                 const VkImageMemoryBarrier* i), (cb, a, b, c, d, e, f, g, h, i))
PASS_WRAP(vkCmdCopyImage, (VkCommandBuffer cb, VkImage a, VkImageLayout b, VkImage c, VkImageLayout d, uint32_t e, const VkImageCopy* f),
          (cb, a, b, c, d, e, f))
PASS_WRAP(vkCmdCopyImageToBuffer, (VkCommandBuffer cb, VkImage a, VkImageLayout b, VkBuffer c, uint32_t d, const VkBufferImageCopy* e),
          (cb, a, b, c, d, e))
PASS_WRAP(vkCmdCopyBufferToImage, (VkCommandBuffer cb, VkBuffer a, VkImage b, VkImageLayout c, uint32_t d, const VkBufferImageCopy* e),
          (cb, a, b, c, d, e))
PASS_WRAP(vkCmdClearColorImage, (VkCommandBuffer cb, VkImage a, VkImageLayout b, const VkClearColorValue* c, uint32_t d,
                                 const VkImageSubresourceRange* e), (cb, a, b, c, d, e))
PASS_WRAP(vkCmdClearDepthStencilImage, (VkCommandBuffer cb, VkImage a, VkImageLayout b, const VkClearDepthStencilValue* c, uint32_t d,
                                        const VkImageSubresourceRange* e), (cb, a, b, c, d, e))
PASS_WRAP(vkCmdCopyBuffer, (VkCommandBuffer cb, VkBuffer a, VkBuffer b, uint32_t c, const VkBufferCopy* d), (cb, a, b, c, d))
PASS_WRAP(vkCmdResetQueryPool, (VkCommandBuffer cb, VkQueryPool a, uint32_t b, uint32_t c), (cb, a, b, c))
PASS_WRAP(vkCmdBlitImage, (VkCommandBuffer cb, VkImage a, VkImageLayout b, VkImage c, VkImageLayout d, uint32_t e, const VkImageBlit* f,
                           VkFilter g), (cb, a, b, c, d, e, f, g))
PASS_WRAP(vkCmdBeginRenderPass, (VkCommandBuffer cb, const VkRenderPassBeginInfo* a, VkSubpassContents b), (cb, a, b))
#undef PASS_WRAP
PFN_vkEndCommandBuffer s_real_vkEndCommandBuffer;
VKAPI_ATTR VkResult VKAPI_CALL w_vkEndCommandBuffer(VkCommandBuffer cb)
{
    end_open_pass(cb);
    return s_real_vkEndCommandBuffer(cb);
}
PFN_vkResetCommandBuffer s_real_vkResetCommandBuffer;
VKAPI_ATTR VkResult VKAPI_CALL w_vkResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f)
{
    if (s_open.cb == cb) s_open.cb = VK_NULL_HANDLE;
    return s_real_vkResetCommandBuffer(cb, f);
}
PFN_vkDestroyFramebuffer s_real_vkDestroyFramebuffer;
VKAPI_ATTR void VKAPI_CALL w_vkDestroyFramebuffer(VkDevice dev, VkFramebuffer fb, const VkAllocationCallbacks* a)
{
    if (s_open.cb && s_open.fb == fb) end_open_pass(s_open.cb);
    s_real_vkDestroyFramebuffer(dev, fb, a);
}
void pass_wrap_install()
{
    if (!pass_merge()) return;
    s_real_end_pass = F.vkCmdEndRenderPass;
#define W(f) s_real_##f = F.f; F.f = w_##f;
    W(vkCmdPipelineBarrier) W(vkCmdCopyImage) W(vkCmdCopyImageToBuffer) W(vkCmdCopyBufferToImage) W(vkCmdClearColorImage)
    W(vkCmdClearDepthStencilImage) W(vkCmdCopyBuffer) W(vkCmdResetQueryPool) W(vkCmdBlitImage) W(vkCmdBeginRenderPass) W(vkEndCommandBuffer)
    W(vkResetCommandBuffer) W(vkDestroyFramebuffer)
#undef W
}

rsx_vk_bridge_dev D;
VkPhysicalDeviceMemoryProperties s_mem;
float s_ts_period = 1.0f;
std::atomic<int> s_ready{0};
// R6: the vertex constants as the records so far set them (Rec::cdelta, or
// a whole copy), applied in record order by this thread
uint32_t s_vc[512][4];
void apply_vconst(const Rec* r)
{
    if (r->vc_full) { memcpy(s_vc, r->vconst, sizeof s_vc); return; }
    const uint32_t* p = r->cdelta.data();
    const uint32_t* e = p + r->cdelta.size();
    while (p < e) {
        const uint32_t start = *p >> 16, count = *p & 0xFFFFu;
        p++;
        if (start + count <= 512 && p + 4 * count <= e) memcpy(&s_vc[start][0], p, 16u * count);
        p += 4 * count;
    }
}
VkSemaphore s_present_sem[2];   // R6: the present's submission waits on one; the next-but-one present reuses it
int s_occ_on = -1;              // R6: DOTHEROES_R6_OCCLUSION
uint32_t s_present_n = 0;
int s_full = 0;   // DOTHEROES_PPFX_BARRIERS=full: R3's full barriers, every image in GENERAL
char s_dump[512];   // DOTHEROES_PPFX_DUMP: where the first differing outputs go
std::atomic<int> s_draining{0};   // render_drain: the engine has stopped (exit)
std::atomic<int> s_stop{0}, s_stopped{0};   // R6: render_drain asks the native thread to end; it has
// R6 (a diagnostic for a request that times out): where the native thread is
// -- 1 recording, 2 idle (waiting for the walker), 3 waiting for an engine
// signal before a submission, 4 serving a readback, 5 presenting -- and the
// next record it takes
std::atomic<int> s_where{0};
std::atomic<uint64_t> s_next{0};

uint64_t now_ns()
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void fail(const char* what, VkResult r)
{
    char line[160];
    snprintf(line, sizeof line, "render: %s failed (%d)", what, (int)r);
    report_add(line);
    fprintf(stderr, "[ppfx] %s\n", line);
}

uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < s_mem.memoryTypeCount; i++)
        if ((bits >> i & 1) && (s_mem.memoryTypes[i].propertyFlags & want) == want) return i;
    return ~0u;
}

// ---- buffers and images ----------------------------------------------------------

struct Buf { VkBuffer b = VK_NULL_HANDLE; VkDeviceMemory m = VK_NULL_HANDLE; uint8_t* p = nullptr; VkDeviceSize n = 0; };

// Host-visible memory; a buffer the CPU reads back (readback) is cached
// memory, which the CPU reads at its own speed -- write-combined memory read
// by the CPU costs hundreds of milliseconds a frame.
bool make_buffer(Buf& o, VkDeviceSize n, VkBufferUsageFlags usage, bool readback = false, bool device = false)
{
    VkBufferCreateInfo ci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    ci.size = n; ci.usage = usage; ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (F.vkCreateBuffer(D.device, &ci, nullptr, &o.b) != VK_SUCCESS) return false;
    VkMemoryRequirements rq;
    F.vkGetBufferMemoryRequirements(D.device, o.b, &rq);
    uint32_t t = ~0u;
    // the batches' uploads (vertices, constants) in video memory the CPU can
    // write (the default; DOTHEROES_PPFX_UPLOAD=host: system memory, R3's way, 0.45 ms
    // a frame more of GPU time), when the device has such memory
    if (device)
        t = mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (readback)
        t = mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                        VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (t == ~0u)
        t = mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = rq.size; ai.memoryTypeIndex = t;
    if (t == ~0u || F.vkAllocateMemory(D.device, &ai, nullptr, &o.m) != VK_SUCCESS) return false;
    if (device) {   // which memory the uploads got, for the report
        static int said = 0;
        if (!said++) report_add((s_mem.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                                    ? "render: uploads in device-local memory the CPU writes"
                                    : "render: uploads in system memory (no device-local host-visible memory)");
    }
    F.vkBindBufferMemory(D.device, o.b, o.m, 0);
    void* p = nullptr;
    F.vkMapMemory(D.device, o.m, 0, VK_WHOLE_SIZE, 0, &p);
    o.p = (uint8_t*)p; o.n = n;
    return true;
}

struct Img {
    VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE;
    VkFormat fmt = VK_FORMAT_UNDEFINED; uint32_t w = 0, h = 0, levels = 1, bpp = 0;
    uint32_t gw = 0, gh = 0; float sc = 1.0f;          // M11.2f: a target's size in the guest's pixels, and the scale it
                                                       // is drawn at (the rendering resolution: w = gw * sc)
    uint32_t layers = 1;                               // M11.1: 6 for a cube map (a cube-compatible image, a cube view)
    VkFramebuffer fb = VK_NULL_HANDLE;
    std::unordered_map<uint64_t, VkImageView> views;   // (remap, format byte) -> a view with that crossbar
    uint32_t written = 0;                              // records have written it (or a handoff filled it)
    bool depth_only = false;                           // beta.7 G6: a depth target drawn with no colour (a shadow map)
    uint32_t wgen = 0;                                 // beta.7 G0: bumped by every write (an area copy's freshness)
    // R7's target watch (DOTHEROES_R7_TARGET_WATCH=1, development): the
    // guest range of a local-memory target and the write-watch poll after
    // its last native write -- a CPU write there since means the guest's
    // bytes are newer than the image
    uint32_t ww_epoch = 0, guest_ea = 0, guest_len = 0;
    VkDeviceSize bytes = 0;                            // its memory
    // the hazard tracking (the native queue's view of it): its layout, the
    // stage and access of its last write, the stages that read it since
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkPipelineStageFlags wstage = 0, rstages = 0;
    VkAccessFlags waccess = 0;
    bool external = false;                             // a slot: the engine's queue writes it, a semaphore orders it
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;   // R5: a depth image's depth (and stencil) aspects
    uint32_t asp_frame = 0;                            // R5: 1 + the frame asp's records last drew into it
    uint8_t main_dirty = 0;                            // R6: a main-memory target drawn since its last write-back
    uint32_t guest_pitch = 0;                          // R6: its pitch in guest memory
};

VkImageView make_view(VkImage img, VkFormat fmt, uint32_t levels, VkComponentMapping map, uint32_t layers = 1)
{
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = img; vi.viewType = layers == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    vi.components = map;
    vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, layers };
    VkImageView v = VK_NULL_HANDLE;
    F.vkCreateImageView(D.device, &vi, nullptr, &v);
    return v;
}

Img* make_image(VkFormat fmt, uint32_t w, uint32_t h, uint32_t levels, uint32_t bpp, bool target, uint32_t layers = 1)
{
    Img* o = new Img;
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent = { w, h, 1 }; ci.mipLevels = levels;
    ci.arrayLayers = layers; ci.flags = layers == 6 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               (target ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0);
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (F.vkCreateImage(D.device, &ci, nullptr, &o->img) != VK_SUCCESS) { delete o; return nullptr; }
    VkMemoryRequirements rq;
    F.vkGetImageMemoryRequirements(D.device, o->img, &rq);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = rq.size;
    ai.memoryTypeIndex = mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == ~0u) ai.memoryTypeIndex = mem_type(rq.memoryTypeBits, 0);
    if (F.vkAllocateMemory(D.device, &ai, nullptr, &o->mem) != VK_SUCCESS) {
        F.vkDestroyImage(D.device, o->img, nullptr); delete o; return nullptr;
    }
    F.vkBindImageMemory(D.device, o->img, o->mem, 0);
    o->fmt = fmt; o->w = w; o->h = h; o->levels = levels; o->bpp = bpp; o->layers = layers; o->gw = w; o->gh = h;
    o->view = make_view(o->img, fmt, levels, { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                               VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY }, layers);
    o->bytes = rq.size;
    stats().n_images++;
    stats().n_image_bytes += rq.size;
    return o;
}

// R5: a depth (and stencil) image: an attachment asp's draws test and
// write, and a texture the shadow pass's readers sample (its depth aspect)
bool has_stencil(VkFormat f) { return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT; }
Img* make_depth_image(VkFormat fmt, uint32_t w, uint32_t h)
{
    Img* o = new Img;
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent = { w, h, 1 }; ci.mipLevels = 1;
    ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (F.vkCreateImage(D.device, &ci, nullptr, &o->img) != VK_SUCCESS) { delete o; return nullptr; }
    VkMemoryRequirements rq;
    F.vkGetImageMemoryRequirements(D.device, o->img, &rq);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = rq.size;
    ai.memoryTypeIndex = mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == ~0u) ai.memoryTypeIndex = mem_type(rq.memoryTypeBits, 0);
    if (F.vkAllocateMemory(D.device, &ai, nullptr, &o->mem) != VK_SUCCESS) {
        F.vkDestroyImage(D.device, o->img, nullptr); delete o; return nullptr;
    }
    F.vkBindImageMemory(D.device, o->img, o->mem, 0);
    o->fmt = fmt; o->w = w; o->h = h; o->levels = 1; o->bpp = 4; o->gw = w; o->gh = h;
    o->aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(fmt) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    // the attachment's view: both aspects; a sampled view: depth alone (made on use)
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = o->img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    vi.subresourceRange = { o->aspect, 0, 1, 0, 1 };
    F.vkCreateImageView(D.device, &vi, nullptr, &o->view);
    o->bytes = rq.size;
    stats().n_images++;
    stats().n_image_bytes += rq.size;
    return o;
}

// The depth image's view for sampling (its depth aspect)
VkImageView depth_sample_view(Img* o)
{
    auto it = o->views.find(~0ull);
    if (it != o->views.end()) return it->second;
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = o->img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = o->fmt;
    vi.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
    VkImageView v = VK_NULL_HANDLE;
    F.vkCreateImageView(D.device, &vi, nullptr, &v);
    return o->views[~0ull] = v;
}

void forget_framebuffers(Img* o);
void destroy_image(Img* o)
{
    if (!o) return;
    forget_framebuffers(o);
    for (auto& kv : o->views) F.vkDestroyImageView(D.device, kv.second, nullptr);
    if (o->fb) F.vkDestroyFramebuffer(D.device, o->fb, nullptr);
    if (o->view) F.vkDestroyImageView(D.device, o->view, nullptr);
    if (o->img) F.vkDestroyImage(D.device, o->img, nullptr);
    if (o->mem) F.vkFreeMemory(D.device, o->mem, nullptr);
    stats().n_images--;
    stats().n_image_bytes -= o->bytes;
    delete o;
}

// ---- synchronisation ---------------------------------------------------------------

// R3's way (DOTHEROES_PPFX_BARRIERS=full): a full barrier between operations
// (the engine's vk_cmd_after_everything).
void barrier_all(VkCommandBuffer cb)
{
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    F.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                           nullptr, 0, nullptr);
    stats().n_barriers++;
    stats().n_barriers_full++;
}

// One access to an image, with the barrier its hazard needs: read after
// write, write after read or write, a layout change (R2's r2_access). In
// full mode: the full barrier, and every image stays in GENERAL.
enum Use { kAttach, kSampled, kCopySrc, kCopyDst, kDepthAttach };
void access(VkCommandBuffer cb, Img* o, Use use)
{
    if (use == kAttach || use == kCopyDst || use == kDepthAttach) o->wgen++;   // beta.7 G0
    if (s_full) {
        if (o->layout != VK_IMAGE_LAYOUT_GENERAL) {
            VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            b.srcAccessMask = 0; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = o->img; b.subresourceRange = { o->aspect, 0, o->levels, 0, o->layers };
            F.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                                   nullptr, 0, nullptr, 1, &b);
            o->layout = VK_IMAGE_LAYOUT_GENERAL;
            stats().n_barriers++;
        }
        barrier_all(cb);
        return;
    }
    VkImageLayout want; VkPipelineStageFlags stage; VkAccessFlags acc; bool write;
    switch (use) {
    case kAttach: want = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                  acc = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; write = true; break;
    case kSampled: want = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                   acc = VK_ACCESS_SHADER_READ_BIT; write = false; break;
    case kDepthAttach: want = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                   stage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                   acc = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT; write = true; break;
    case kCopySrc: want = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
                   acc = VK_ACCESS_TRANSFER_READ_BIT; write = false; break;
    default: want = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
             acc = VK_ACCESS_TRANSFER_WRITE_BIT; write = true; break;
    }
    // a slot stays in GENERAL, as the engine's copy left it; the semaphore
    // has ordered the native queue after that copy
    if (o->external) want = VK_IMAGE_LAYOUT_GENERAL;
    VkPipelineStageFlags src = 0;
    VkAccessFlags srca = 0;
    bool need = false;
    if (o->layout != want) {                 // a transition: after every earlier access
        src |= o->wstage | o->rstages; srca |= o->waccess; need = true;
    } else if (write) {                      // WAW, WAR
        if (o->wstage || o->rstages) { src |= o->wstage | o->rstages; srca |= o->waccess; need = true; }
    } else if (o->wstage && !(o->rstages & stage)) {   // RAW, once per reading stage
        src |= o->wstage; srca |= o->waccess; need = true;
    }
    if (need) {
        VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.srcAccessMask = srca; b.dstAccessMask = acc;
        b.oldLayout = o->layout; b.newLayout = want;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = o->img; b.subresourceRange = { o->aspect, 0, o->levels, 0, o->layers };
        F.vkCmdPipelineBarrier(cb, src ? src : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, stage, 0, 0, nullptr, 0, nullptr, 1, &b);
        stats().n_barriers++;
    }
    if (write) { o->wstage = stage; o->waccess = acc; o->rstages = 0; }
    else if (need && o->layout != want) o->rstages = stage;
    else o->rstages |= stage;
    o->layout = want;
}

// The layout an image is sampled in.
VkImageLayout sampled_layout() { return s_full ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; }
VkImageLayout layout_of(const Img* o) { return o->layout; }

// ---- the bridge's slots ----------------------------------------------------------------
// Staging images (handoffs), buffers (the engine's outputs for comparison)
// and binary semaphores. The walker takes one (slot_*), the record names it,
// and the batch that used it gives it back once complete.

struct SlotImg { Img* im; bool busy; };
struct SlotBuf { Buf b; bool busy; int prio; };
struct SlotSem { VkSemaphore s; bool busy; };
std::mutex s_slot_lock;
std::vector<SlotImg> s_simg;
std::vector<SlotBuf> s_sbuf;
std::vector<SlotSem> s_ssem;
const size_t kMaxSlotImages = 128, kMaxSlotBuffers = 512, kMaxSlotSems = 64;
// Buffers kept back for the comparisons that must run: final composites (one
// a frame) and the frames after a structure change (an area's first frames).
const size_t kFinalReserve = 32, kChangeReserve = 160;
const VkDeviceSize kSlotBufferBytes = 768ull << 20;   // the engine-side reference buffers, at most
const VkDeviceSize kReadbackPoolBytes = 256ull << 20; // free native readback buffers kept for reuse

// ---- batches --------------------------------------------------------------------------

// What a stretch of a batch's GPU time went to: the time from one timestamp
// to the next goes to the operation recorded between them (its barriers
// included).
// kSectAo: beta.7 G6b; kSectHdr: beta.7 HDR H2
enum Sect : uint8_t { kSectDraw = 0, kSectCopy = 1, kSectReadback = 2, kSectOther = 3, kSectAo = 4, kSectHdr = 5 };
const uint32_t kQueries = 2048;

struct Batch {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkDescriptorPool dp = VK_NULL_HANDLE;
    VkQueryPool qp = VK_NULL_HANDLE;
    Buf up;
    VkDeviceSize used = 0;
    bool open = false, pending = false;
    uint32_t frame = 0, records = 0, sets = 0, nq = 0;
    std::vector<uint8_t> sect;                   // per timestamp after the first: its section
    std::vector<int> sems;                       // semaphore slots to wait on ...
    std::vector<long long> ords;                 // ... and their signals' ordinals
    std::vector<VkSemaphore> signals;            // R4: handbacks' semaphores this batch signals
    std::vector<int> release;                    // R4: handbacks' semaphore slots, free once this batch is done
    std::vector<std::function<void()>> done;     // after completion
    // R6: occlusion queries (DOTHEROES_R6_OCCLUSION=1): one a counted draw,
    // each with its global number; and the batch's place in submission order
    VkQueryPool occ = VK_NULL_HANDLE;
    uint32_t nocc = 0;
    std::vector<uint64_t> occ_gid;
    std::vector<float> occ_area;                 // M11.2f: each query's target scale squared (its counts / it)
    uint64_t seq = 0;
};
const int kBatches = 4;
const uint32_t kOcc = 1024;
uint64_t s_batch_seq = 0;   // R6: submissions so far (the batches retire in this order)
const VkDeviceSize kUpload = 16u << 20;
const uint32_t kSets = 1024;
Batch s_b[kBatches];
int s_cur = 0;
// M11.1b (B-006): a batch is submitted once a record leaves it past half its upload buffer, so one draw had the
// other half for its uploads; a map's first frames, every texture new, could need more, and such a draw was left out
// for that frame. Now the batch is submitted and the draw recorded again in the next one (draw_record):
// s_bfull_retry while a first attempt may be redone; s_bfull_tex when a texture's upload did not fit (the unit being
// looked up); s_bfull when the draw was given up for that reason; s_bfull_redo during the second attempt (what the
// first already recorded -- the clears before it, its semaphores' release -- not again).
bool s_bfull_retry = false, s_bfull_tex = false, s_bfull = false, s_bfull_redo = false;
uint64_t s_bfull_redraws = 0;
VkDeviceSize s_submit_at = kUpload / 2;   // DOTHEROES_PPFX_SUBMIT_KB=<n> (a test): submitted past n KB instead

VkCommandPool s_pool;
VkDescriptorSetLayout s_dsl;
VkPipelineLayout s_pl;
Img* s_dummy;
VkSampler s_dummy_smp;

// A timestamp: the GPU time since the one before goes to `s`.
void mark(Batch& b, Sect s)
{
    if (b.nq >= kQueries) return;
    F.vkCmdWriteTimestamp(b.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, b.qp, b.nq++);
    b.sect.push_back(s);
}

int pt_on();                                                    // beta.7 G0 (below)
void pt_account(uint32_t frame, uint8_t sect, uint64_t d);
uint64_t s_occ_val[1u << 16];   // R6: occlusion results by global number (mod 2^16), read at completion
bool s_occ_open = false;        // R6: a query begun for the draw being recorded
void retire(Batch& b)
{
    if (!b.pending) return;
    // R6: in submission order -- a later batch's completion work may use what
    // an earlier batch's completion reads (occlusion counts)
    for (Batch& o : s_b) if (&o != &b && o.pending && o.seq < b.seq) retire(o);
    F.vkWaitForFences(D.device, 1, &b.fence, VK_TRUE, UINT64_MAX);
    if (b.nocc) {
        std::vector<uint64_t> v(b.nocc);
        if (F.vkGetQueryPoolResults(D.device, b.occ, 0, b.nocc, v.size() * 8, v.data(), 8,
                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS)
            for (uint32_t i = 0; i < b.nocc; i++) {
                // M11.2f: a scaled target's samples counted as the guest's pixels (any at all: at least one)
                const float a = i < b.occ_area.size() ? b.occ_area[i] : 1.0f;
                uint64_t c = v[i];
                if (a != 1.0f && c) { c = (uint64_t)((double)c / a + 0.5); if (!c) c = 1; }
                s_occ_val[b.occ_gid[i] & 0xFFFFu] = c;
            }
        b.nocc = 0;
        b.occ_gid.clear();
        b.occ_area.clear();
    }
    if (b.qp && b.nq >= 2) {
        std::vector<uint64_t> ts(b.nq);
        if (F.vkGetQueryPoolResults(D.device, b.qp, 0, b.nq, ts.size() * 8, ts.data(), 8, VK_QUERY_RESULT_64_BIT) ==
            VK_SUCCESS) {
            Stats& st = stats();
            st.gpu_ns += (uint64_t)((double)(ts[b.nq - 1] - ts[0]) * s_ts_period);
            for (uint32_t i = 1; i < b.nq; i++) {
                const uint64_t d = (uint64_t)((double)(ts[i] - ts[i - 1]) * s_ts_period);
                const uint8_t sk = (uint8_t)b.sect[i - 1];
                if (pt_on()) pt_account(b.frame, sk, d);   // beta.7 G0: a PPFX pass's own section is 16 + its place
                switch (sk >= 16 ? kSectDraw : b.sect[i - 1]) {
                case kSectDraw: st.gpu_draw_ns += d; break;
                case kSectCopy: st.gpu_copy_ns += d; break;
                case kSectReadback: st.gpu_readback_ns += d; break;
                default: st.gpu_other_ns += d; break;
                }
            }
        }
    }
    for (auto& f : b.done) f();
    b.done.clear();
    {
        std::lock_guard<std::mutex> g(s_slot_lock);
        for (int s : b.sems) if (s >= 0 && (size_t)s < s_ssem.size()) s_ssem[s].busy = false;
        for (int s : b.release) if (s >= 0 && (size_t)s < s_ssem.size()) s_ssem[s].busy = false;
    }
    b.sems.clear();
    b.ords.clear();
    b.release.clear();
    b.pending = false;
}

bool retire_ready(Batch& b) { return b.pending && F.vkGetFenceStatus(D.device, b.fence) == VK_SUCCESS; }

Batch& batch(uint32_t frame)
{
    Batch& b = s_b[s_cur];
    if (b.open) return b;
    const int was = s_where.exchange(6);   // 6: waiting for a batch slot's previous use to complete
    retire(b);
    s_where = was;
    F.vkResetFences(D.device, 1, &b.fence);
    F.vkResetDescriptorPool(D.device, b.dp, 0);
    F.vkResetCommandBuffer(b.cb, 0);
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    F.vkBeginCommandBuffer(b.cb, &bi);
    F.vkCmdResetQueryPool(b.cb, b.qp, 0, kQueries);
    if (b.occ) F.vkCmdResetQueryPool(b.cb, b.occ, 0, kOcc);
    b.nocc = 0; b.occ_gid.clear(); b.occ_area.clear(); b.seq = ++s_batch_seq;
    b.nq = 0; b.sect.clear();
    F.vkCmdWriteTimestamp(b.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, b.qp, b.nq++);
    b.used = 0; b.open = true; b.frame = frame; b.records = 0; b.sets = 0;
    return b;
}

// R6 (docs/NATIVE_R6.md, synchronisation): a batch whose engine signal
// never came is not submitted -- its commands read what the engine's copies
// would have written, and waiting on a semaphore whose signal was never
// submitted is invalid (VUID-vkQueueSubmit-pWaitSemaphores-03238; R4/R5 did
// that at exit after 100 ms). It is cancelled instead: recorded but never
// run, its completion work done once every batch before it has completed,
// its slots given back. The semaphores it would have signalled stay
// unsignalled: only an engine submission made after its last one could wait
// on them, and at exit there is none.
uint64_t s_cancelled = 0;
void cancel(Batch& b)
{
    F.vkEndCommandBuffer(b.cb);
    for (Batch& o : s_b) if (&o != &b) retire(o);   // the GPU done with what the cancelled batch's completion frees
    for (auto& f : b.done) f();
    b.done.clear();
    {
        std::lock_guard<std::mutex> g(s_slot_lock);
        for (int k : b.sems) if (k >= 0 && (size_t)k < s_ssem.size()) s_ssem[k].busy = false;
        for (int k : b.release) if (k >= 0 && (size_t)k < s_ssem.size()) s_ssem[k].busy = false;
    }
    b.sems.clear(); b.ords.clear(); b.release.clear(); b.signals.clear();
    b.open = false; b.pending = false;
    s_cancelled++;
    s_cur = (s_cur + 1) % kBatches;
}

void submit()
{
    Batch& b = s_b[s_cur];
    if (!b.open) return;
    // the engine's submissions that signal what we wait on must be made
    // before ours waits (the engine submits at its own points: a frame at most)
    if (!b.ords.empty()) {
        const uint64_t t0 = now_ns();
        bool missing = false;
        uint64_t say = 10000000000ull;
        const int was = s_where.exchange(3);
        for (long long o : b.ords)
            while (!rsx_vk_bridge_submitted(o)) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                // at exit the engine may have stopped before its next
                // submission: after a short wait the batch is cancelled (counted)
                if (s_draining && now_ns() - t0 > 100000000ull) { stats().exit_signal_skips++; missing = true; break; }
                // in play: a bug (nothing the engine does any more waits a
                // frame to submit); said, and the wait goes on -- never a
                // submission that waits on an unsubmitted signal
                if (now_ns() - t0 > say) { fail("waiting for the engine's signal (still waiting)", VK_TIMEOUT); say += 10000000000ull; }
            }
        stats().wait_signal_us += (now_ns() - t0) / 1000;
        s_where = was;
        if (missing) { cancel(b); return; }
    }
    // the readback copies visible to the host for the comparisons
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    F.vkCmdPipelineBarrier(b.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr,
                           0, nullptr);
    mark(b, kSectOther);
    F.vkEndCommandBuffer(b.cb);
    std::vector<VkSemaphore> waits;
    std::vector<VkPipelineStageFlags> stages;
    {
        std::lock_guard<std::mutex> g(s_slot_lock);
        for (int s : b.sems) { waits.push_back(s_ssem[s].s); stages.push_back(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT); }
    }
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.waitSemaphoreCount = (uint32_t)waits.size(); si.pWaitSemaphores = waits.data();
    si.pWaitDstStageMask = stages.data();
    si.commandBufferCount = 1; si.pCommandBuffers = &b.cb;
    si.signalSemaphoreCount = (uint32_t)b.signals.size();
    si.pSignalSemaphores = b.signals.empty() ? nullptr : b.signals.data();
    rsx_vk_bridge_queue_lock();
    const VkResult r = F.vkQueueSubmit(D.queue, 1, &si, b.fence);
    rsx_vk_bridge_queue_unlock();
    b.signals.clear();
    b.open = false;
    if (r != VK_SUCCESS) {
        // nothing was submitted: its fence will never signal (R6: it was left
        // pending, and retiring it waited forever)
        fail("vkQueueSubmit", r);
        for (auto& f : b.done) f();   // a lost device: nothing runs any more
        b.done.clear(); b.sems.clear(); b.ords.clear(); b.release.clear();
        s_cur = (s_cur + 1) % kBatches;
        return;
    }
    b.pending = true;
    stats().n_batches++;
    s_cur = (s_cur + 1) % kBatches;
}

// Upload bytes into the batch's buffer; the offset, or ~0 when full.
VkDeviceSize upload(Batch& b, const void* p, VkDeviceSize n, VkDeviceSize align = 256)
{
    VkDeviceSize at = (b.used + align - 1) & ~(align - 1);
    if (at + n > b.up.n) return ~(VkDeviceSize)0;
    memcpy(b.up.p + at, p, (size_t)n);
    b.used = at + n;
    return at;
}

// ---- formats ----------------------------------------------------------------------------

VkFormat be_vkformat(rsx_be_format f, uint32_t* bpp)
{
    switch (f) {   // the backend's vk_eng_format
    case RSX_BE_FMT_R8: *bpp = 1; return VK_FORMAT_R8_UNORM;
    case RSX_BE_FMT_R8G8: *bpp = 2; return VK_FORMAT_R8G8_UNORM;
    case RSX_BE_FMT_R8G8B8A8: *bpp = 4; return VK_FORMAT_R8G8B8A8_UNORM;
    case RSX_BE_FMT_R16: *bpp = 2; return VK_FORMAT_R16_UNORM;
    case RSX_BE_FMT_R16G16: *bpp = 4; return VK_FORMAT_R16G16_UNORM;
    case RSX_BE_FMT_R16G16F: *bpp = 4; return VK_FORMAT_R16G16_SFLOAT;
    case RSX_BE_FMT_R16G16B16A16F: *bpp = 8; return VK_FORMAT_R16G16B16A16_SFLOAT;
    case RSX_BE_FMT_R32F: *bpp = 4; return VK_FORMAT_R32_SFLOAT;
    case RSX_BE_FMT_R32G32B32A32F: *bpp = 16; return VK_FORMAT_R32G32B32A32_SFLOAT;
    case RSX_BE_FMT_BC1: *bpp = 8; return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;   // per block (R5: asp's DXT textures)
    case RSX_BE_FMT_BC2: *bpp = 16; return VK_FORMAT_BC2_UNORM_BLOCK;
    case RSX_BE_FMT_BC3: *bpp = 16; return VK_FORMAT_BC3_UNORM_BLOCK;
    default: *bpp = 0; return VK_FORMAT_UNDEFINED;
    }
}

rsx_be_format texfmt_be(rsx_texfmt f)
{
    switch (f) {   // the engine's eng_texfmt
    case RSX_TEXFMT_R8: return RSX_BE_FMT_R8;
    case RSX_TEXFMT_R8G8: return RSX_BE_FMT_R8G8;
    case RSX_TEXFMT_R8G8B8A8: return RSX_BE_FMT_R8G8B8A8;
    case RSX_TEXFMT_R16: return RSX_BE_FMT_R16;
    case RSX_TEXFMT_R16G16: return RSX_BE_FMT_R16G16;
    case RSX_TEXFMT_R16G16F: return RSX_BE_FMT_R16G16F;
    case RSX_TEXFMT_R16G16B16A16F: return RSX_BE_FMT_R16G16B16A16F;
    case RSX_TEXFMT_R32F: return RSX_BE_FMT_R32F;
    case RSX_TEXFMT_R32G32B32A32F: return RSX_BE_FMT_R32G32B32A32F;
    case RSX_TEXFMT_BC1: return RSX_BE_FMT_BC1;
    case RSX_TEXFMT_BC2: return RSX_BE_FMT_BC2;
    case RSX_TEXFMT_BC3: return RSX_BE_FMT_BC3;
    default: return RSX_BE_FMT_NONE;
    }
}

VkComponentSwizzle remap_sel(uint8_t s)
{
    switch (s) {   // the backend's vk_remap_sel
    case 0: return VK_COMPONENT_SWIZZLE_R;
    case 1: return VK_COMPONENT_SWIZZLE_G;
    case 2: return VK_COMPONENT_SWIZZLE_B;
    case 3: return VK_COMPONENT_SWIZZLE_A;
    case RSX_REMAP_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    default: return VK_COMPONENT_SWIZZLE_ZERO;
    }
}

// A texture's view swizzle: its CellGcmTexture.remap crossbar, as the asset
// helper reads it for the texture's format.
VkComponentMapping remap(uint32_t crossbar, uint32_t fmt)
{
    uint8_t sel[4];
    rsx_texture_component_remap(crossbar, fmt & 0x9Fu, sel);
    return { remap_sel(sel[1]), remap_sel(sel[2]), remap_sel(sel[3]), remap_sel(sel[0]) };
}

VkSamplerAddressMode gcm_wrap(uint32_t w)
{
    switch (w & 0xFu) {   // CELL_GCM_TEXTURE_WRAP, _MIRROR, _CLAMP_TO_EDGE ... (the backend's vk_gcm_wrap)
    case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

std::map<uint64_t, VkSampler> s_samplers;

// DOTHEROES_PPFX_ANISO=1: anisotropic filtering at the ratio the game sets
// for each unit (SET_TEXTURE_CONTROL0's max_aniso: 1, 2, 4, 6, 8, 10, 12 or
// 16 to 1, as RPCS3 expands it). Neither this renderer nor the old engine
// modelled it, so a texture the game asks to filter anisotropically is seen
// at a slant through blurrier mip levels than on the PS3. Not the first
// dungeon's sparkling hero (the game sets 1 to 1 on its units, 2026-11-07).
// A switch until a scene that uses it is compared with RPCS3; needs the
// device's samplerAnisotropy (rsx_vk_aniso_ok), otherwise off with a line.
extern "C" int rsx_vk_aniso_ok(void);
static int aniso_on()
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("DOTHEROES_PPFX_ANISO");
        on = e && *e == '1';
        if (on && !rsx_vk_aniso_ok()) {
            fprintf(stderr, "[ppfx] DOTHEROES_PPFX_ANISO: the device has no samplerAnisotropy; off\n");
            on = 0;
        }
        if (on) fprintf(stderr, "[ppfx] anisotropic filtering at the game's ratios (DOTHEROES_PPFX_ANISO)\n");
    }
    return on;
}

// beta.7 G5: Settings > Graphics > Texture filtering (DOTHEROES_TEXTURE_FILTERING: game, 2, 4, 8 or 16; live) -- the
// player's anisotropy ratio, a floor under the game's own, for the scene's 3D draws' textures that are filtered
// linearly both ways and mipmapped (asp_draw decides: never the HUD's 2D draws, a render target or a nearest filter).
// Clamped to the device's maxSamplerAnisotropy; nothing without samplerAnisotropy. Samplers are made on demand and
// bound through the descriptor sets, so a change is live and makes no pipeline.
std::atomic<int> s_texfilt{ -1 };
int texfilt_now()
{
    int v = s_texfilt.load(std::memory_order_relaxed);
    if (v < 0) {
        const char* e = getenv("DOTHEROES_TEXTURE_FILTERING");
        const int n = e ? atoi(e) : 0;
        v = n >= 16 ? 16 : n >= 8 ? 8 : n >= 4 ? 4 : n >= 2 ? 2 : 1;
        s_texfilt.store(v, std::memory_order_relaxed);
    }
    return v;
}
uint32_t aniso_max()
{
    static uint32_t m = 0;
    if (!m) {
        m = 1;
        if (rsx_vk_aniso_ok()) {
            VkPhysicalDeviceProperties p;
            F.GetPhysicalDeviceProperties(D.phys, &p);
            m = p.limits.maxSamplerAnisotropy >= 16.0f ? 16u :
                p.limits.maxSamplerAnisotropy >= 1.0f ? (uint32_t)p.limits.maxSamplerAnisotropy : 1u;
        }
        fprintf(stderr, "[ppfx] texture filtering: up to %ux on this device%s\n", m,
                rsx_vk_aniso_ok() ? "" : " (no samplerAnisotropy: the setting has no effect)");
    }
    return m;
}

// A sampler from cellGcmSetTextureFilter's filters and cellGcmSetTextureControl's
// levels of detail and cellGcmSetTextureAddress's wrap modes (the engine's
// eng_decode_sampler and the backend's vk_eng_sampler). floor: beta.7 G5's ratio
// for the units asp_draw found eligible (1 otherwise).
VkSampler sampler(const Sampler& s, uint32_t floor = 1)
{
    static const uint8_t kAniso[8] = { 1, 2, 4, 6, 8, 10, 12, 16 };
    uint32_t aniso = aniso_on() && (s.min_filter == 2 || s.min_filter == 4 || s.min_filter == 6) ? kAniso[s.max_aniso & 7] : 1;
    if (floor > aniso) aniso = floor;
    if (aniso > 1 && aniso > aniso_max()) aniso = aniso_max();
    const uint32_t minf = s.min_filter, magf = s.mag_filter;
    const int min_linear = minf == 2 || minf == 4 || minf == 6, mag_linear = magf == 2;
    const int mip_present = minf >= 3, mip_linear = minf == 5 || minf == 6;
    float min_lod = (float)s.min_lod / 256.0f;
    float max_lod = mip_present ? (float)s.max_lod / 256.0f : 0.0f;
    if (max_lod < min_lod) max_lod = min_lod;
    if (!mip_present) max_lod = min_lod;
    uint32_t lo, hi;
    memcpy(&lo, &min_lod, 4); memcpy(&hi, &max_lod, 4);
    const uint64_t key = (uint64_t)min_linear | (uint64_t)mag_linear << 1 | (uint64_t)mip_linear << 2 |
                         (uint64_t)mip_present << 3 | (uint64_t)(s.wrap_s & 0xF) << 4 | (uint64_t)(s.wrap_t & 0xF) << 8 |
                         (uint64_t)(s.wrap_r & 0xF) << 12 | (uint64_t)(lo >> 16) << 16 | (uint64_t)(hi >> 16) << 32 |
                         (uint64_t)(aniso & 0x1F) << 48;
    auto it = s_samplers.find(key);
    if (it != s_samplers.end()) return it->second;
    VkSamplerCreateInfo ci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    ci.magFilter = mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.minFilter = min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.mipmapMode = mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = gcm_wrap(s.wrap_s); ci.addressModeV = gcm_wrap(s.wrap_t); ci.addressModeW = gcm_wrap(s.wrap_r);
    ci.minLod = min_lod; ci.maxLod = max_lod;
    if (aniso > 1) { ci.anisotropyEnable = VK_TRUE; ci.maxAnisotropy = (float)aniso; }
    ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    VkSampler v = VK_NULL_HANDLE;
    F.vkCreateSampler(D.device, &ci, nullptr, &v);
    return s_samplers[key] = v;
}

// The translators' per-unit texture parameters, from the record's texture
// and sampler (what rsx_texture_gamma_mask, rsx_texture_expand_mask and
// rsx_fp_shadow_desc_from_texture compute, on the explicit fields).
uint8_t gamma_mask(const Texture& t, const Sampler& s)
{
    switch (t.format & 0x9Fu) {
    case 0x81: case 0x82: case 0x83: case 0x84: case 0x85:
    case 0x86: case 0x87: case 0x88: case 0x8B: case 0x8D: case 0x8E: case 0x8F:
    case 0x97: case 0x9D: case 0x9E: break;
    default: return 0;
    }
    uint8_t gamma = s.gamma & 15u;
    if (!gamma) return 0;
    uint32_t crossbar = t.remap & 0xFFFFu;
    if (!crossbar) crossbar = 0xAAE4u;
    uint8_t sel[4]; rsx_texture_component_remap(crossbar, t.format, sel);
    static const uint8_t rgba_lane[4] = { 3, 0, 1, 2 };
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t source = (crossbar >> (2u * i)) & 3u;
        if (sel[i] < RSX_REMAP_ZERO && (s.filter_signed >> source & 1u)) gamma &= (uint8_t)~(1u << rgba_lane[i]);
    }
    return gamma;
}

uint8_t expand_mask(const Texture& t, const Sampler& s)
{
    switch (t.format & 0x9Fu) {
    case 0x81: case 0x82: case 0x83: case 0x84: case 0x85:
    case 0x86: case 0x87: case 0x88: case 0x8B: case 0x8D: case 0x8E: case 0x8F:
    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x98:
    case 0x97: case 0x9D: case 0x9E: break;
    default: return 0;
    }
    if (!(s.unsigned_remap & 1u)) return 0;   // CELL_GCM_TEXTURE_UNSIGNED_REMAP_NORMAL
    uint32_t crossbar = t.remap & 0xFFFFu;
    if (!crossbar) crossbar = 0xAAE4u;
    uint8_t sel[4]; rsx_texture_component_remap(crossbar, t.format, sel);
    static const uint8_t rgba_lane[4] = { 3, 0, 1, 2 };
    uint8_t mask = 0;
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t source = (crossbar >> (2u * i)) & 3u;
        if (sel[i] < RSX_REMAP_ZERO && !(s.filter_signed >> source & 1u)) mask |= (uint8_t)(1u << rgba_lane[i]);
    }
    if (mask && ((t.format & 0x9Fu) == 0x94u || (t.format & 0x9Fu) == 0x95u)) mask |= 0x10u;
    return mask;
}

void shadow_desc(rsx_fp_shadow_desc* out, const Texture& t, const Sampler& s)
{
    memset(out, 0, sizeof *out);
    const uint32_t base = t.format & 0x9Fu, func = s.zfunc & 15u;
    if (!s.enable || (base != 0x90 && base != 0x91 && base != 0x92 && base != 0x93) || func == 0 || func == 7) return;
    const uint32_t minf = s.min_filter, magf = s.mag_filter;
    const int minlin = minf == 2 || minf == 4 || minf == 6;
    const int maglin = magf == 2;
    out->enabled = (base == 0x91 || base == 0x93 || func > 7 || t.dimension != 2 || t.cubemap || t.mipmap > 1 ||
                    minf < 1 || minf > 6 || magf < 1 || magf > 2 || minlin != maglin) ? 2 : 1;
    out->func = (uint8_t)func;
    out->linear = (uint8_t)minlin;
    out->unnormalized = (uint8_t)((t.format & 0x40u) != 0);
}

std::map<VkFormat, VkRenderPass> s_rps;

std::recursive_mutex s_rp_mu;   // M9.2d: the warm-up makes pipelines beside the draws

VkRenderPass render_pass(VkFormat f)
{
    std::lock_guard<std::recursive_mutex> lk(s_rp_mu);
    auto it = s_rps.find(f);
    if (it != s_rps.end()) return it->second;
    const VkImageLayout l = s_full ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentDescription a = {};
    a.format = f; a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = l; a.finalLayout = l;
    VkAttachmentReference ar = { 0, l };
    VkSubpassDescription sp = {};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &ar;
    VkRenderPassCreateInfo ci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    ci.attachmentCount = 1; ci.pAttachments = &a; ci.subpassCount = 1; ci.pSubpasses = &sp;
    VkRenderPass rp = VK_NULL_HANDLE;
    F.vkCreateRenderPass(D.device, &ci, nullptr, &rp);
    return s_rps[f] = rp;
}

VkFramebuffer framebuffer(Img* o)
{
    if (o->fb) return o->fb;
    VkFramebufferCreateInfo ci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    ci.renderPass = render_pass(o->fmt); ci.attachmentCount = 1; ci.pAttachments = &o->view;
    ci.width = o->w; ci.height = o->h; ci.layers = 1;
    F.vkCreateFramebuffer(D.device, &ci, nullptr, &o->fb);
    return o->fb;
}

// R5: a pass with a colour attachment, a depth (and stencil) attachment, or
// both -- asp's draws; both loaded and stored, as the guest's surfaces are
std::map<std::pair<VkFormat, VkFormat>, VkRenderPass> s_rps2;
VkRenderPass render_pass2(VkFormat c, VkFormat d)
{
    std::lock_guard<std::recursive_mutex> lk(s_rp_mu);
    auto it = s_rps2.find({ c, d });
    if (it != s_rps2.end()) return it->second;
    VkAttachmentDescription a[2] = {};
    VkAttachmentReference cr = {}, dr = {};
    uint32_t n = 0;
    VkSubpassDescription sp = {};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (c != VK_FORMAT_UNDEFINED) {
        const VkImageLayout l = s_full ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        a[n].format = c; a[n].samples = VK_SAMPLE_COUNT_1_BIT;
        a[n].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; a[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a[n].initialLayout = l; a[n].finalLayout = l;
        cr = { n, l };
        sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr;
        n++;
    }
    if (d != VK_FORMAT_UNDEFINED) {
        const VkImageLayout l = s_full ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        a[n].format = d; a[n].samples = VK_SAMPLE_COUNT_1_BIT;
        a[n].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; a[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a[n].stencilLoadOp = has_stencil(d) ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a[n].stencilStoreOp = has_stencil(d) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a[n].initialLayout = l; a[n].finalLayout = l;
        dr = { n, l };
        sp.pDepthStencilAttachment = &dr;
        n++;
    }
    VkRenderPassCreateInfo ci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    ci.attachmentCount = n; ci.pAttachments = a; ci.subpassCount = 1; ci.pSubpasses = &sp;
    VkRenderPass rp = VK_NULL_HANDLE;
    F.vkCreateRenderPass(D.device, &ci, nullptr, &rp);
    return s_rps2[{ c, d }] = rp;
}

// The framebuffer of a colour image and a depth image (either may be null),
// kept until either is destroyed (with the colour image's, or the depth's
// when there is no colour)
std::map<std::pair<Img*, Img*>, VkFramebuffer> s_fbs2;
VkFramebuffer framebuffer2(Img* c, Img* d)
{
    auto it = s_fbs2.find({ c, d });
    if (it != s_fbs2.end()) return it->second;
    VkImageView v[2]; uint32_t n = 0;
    if (c) v[n++] = c->view;
    if (d) v[n++] = d->view;
    VkFramebufferCreateInfo ci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    ci.renderPass = render_pass2(c ? c->fmt : VK_FORMAT_UNDEFINED, d ? d->fmt : VK_FORMAT_UNDEFINED);
    ci.attachmentCount = n; ci.pAttachments = v;
    ci.width = c ? c->w : d->w; ci.height = c ? c->h : d->h; ci.layers = 1;
    if (c && d) { ci.width = c->w < d->w ? c->w : d->w; ci.height = c->h < d->h ? c->h : d->h; }
    VkFramebuffer fb = VK_NULL_HANDLE;
    F.vkCreateFramebuffer(D.device, &ci, nullptr, &fb);
    return s_fbs2[{ c, d }] = fb;
}
// An image going away: its framebuffers with it
void forget_framebuffers(Img* o)
{
    for (auto it = s_fbs2.begin(); it != s_fbs2.end();)
        if (it->first.first == o || it->first.second == o) { F.vkDestroyFramebuffer(D.device, it->second, nullptr); it = s_fbs2.erase(it); }
        else ++it;
}

// ---- the registries -------------------------------------------------------------------------

std::unordered_map<uint64_t, Img*> s_targets;     // a surface address PPFX renders to, or other work's surface handed over
struct StaticTex { Img* img; uint32_t frame; };
std::unordered_map<uint64_t, StaticTex> s_static;  // static textures by content, with the frame of their last use
std::map<std::tuple<VkFormat, uint32_t, uint32_t>, Img*> s_snap;   // own-target snapshots
std::vector<Img*> s_retired;                      // destroyed once the batches in flight are done

uint64_t akey(uint32_t loc, uint32_t off) { return (uint64_t)loc << 32 | off; }

// ---- M11.2f: the rendering resolution ------------------------------------------------------------
// The game draws its frame at its display buffers' size (1280x720); the player's rendering resolution draws it at a
// scale of that. A local-memory target is made at the scale (w = gw * sc) unless it is one of the post-effects' reduced
// copies of the frame (smaller than the frame and its shape: their taps sit at the game's texel offsets, their output
// is blurred -- kept at the game's size) or tiny; a main-memory target (the CPU reads it) never is. The game's own
// numbers (its viewport transform, texel offsets, scissors) stay in its pixels: the viewport, scissor and clear
// rectangles, the depth bias's slope, occlusion counts and WPOS are scaled here, and whatever goes back into guest
// memory (transfers, the snapshot's reads) is made at the game's size. A change takes effect between two frames
// (rescale_targets): every scaled target made again, its picture carried over.
// beta.7 (issue #19): a reduced copy's draw that samples a scaled target reads an area-filtered copy of it at the
// game's size instead (area_copy, by the PPFX draw): the game's reductions take their taps at its own texel
// offsets, which on a scaled frame read only some of its pixels (at 3x, 1 in 9) -- the rest skipped, so fine
// regular detail (the voxel grid, grass) folded into wide stripes in the blur and the bloom. Every pixel is
// averaged instead, as the game's own 2x2 reduction does at its size. At scale 1 nothing changes.
// DOTHEROES_PPFX_AREA_COPY=0 turns it off (comparisons).
float s_scale = 1.0f;                                   // the scale targets are made at now
uint32_t s_frame_gw = 1280, s_frame_gh = 720;           // the game's frame (its flips' size)
int s_chain_scaled = -1;                                // DOTHEROES_RES_SCALE_CHAIN=1: the reduced copies scaled too
std::atomic<uint64_t> s_res_req{ (uint64_t)1280 << 32 | 720 };   // the resolution asked for: w << 32 | h, 0 = the output's
std::atomic<uint32_t> s_res_now{ 0x3F800000u };         // the scale in use (a float's bits), for the menus' report
std::atomic<uint32_t> s_res_why{ 0 };                   // 1: lowered to the device's image limits, 2: to its memory
float s_res_pending = 0.0f; uint64_t s_res_since = 0;  // the output's size settling (a window being resized)

uint32_t sdim(uint32_t g, float s) { const long v = lroundf((float)g * s); return v < 1 ? 1u : (uint32_t)v; }
uint32_t spos(uint32_t g, float s) { return s == 1.0f ? g : (uint32_t)lroundf((float)g * s); }

bool scalable(uint32_t loc, uint32_t w, uint32_t h)
{
    if (loc != 0 || w < 16 || h < 16) return false;
    if (s_chain_scaled < 0) { const char* e = getenv("DOTHEROES_RES_SCALE_CHAIN"); s_chain_scaled = e && *e == '1'; }
    if (!s_chain_scaled && w < s_frame_gw && h < s_frame_gh) {
        const float a = (float)w / (float)h, fa = (float)s_frame_gw / (float)s_frame_gh;
        if (fabsf(a - fa) <= 0.08f * fa) return false;
    }
    return true;
}
float target_scale(uint32_t loc, uint32_t w, uint32_t h) { return s_scale != 1.0f && scalable(loc, w, h) ? s_scale : 1.0f; }

// beta.7 G6a: the shadow maps' detail -- Settings > Graphics > Shadow detail (DOTHEROES_SHADOW_DETAIL: standard, the
// default and the original, or high), live in the in-game menu. High draws the depth-only square targets (the game's
// shadow maps) at max(the rendering resolution's scale, 2) of the game's size; standard leaves them to the rendering
// resolution, as before. A change takes effect at each map's next use: depth_image retires a target of another scale
// (destroyed once no batch in flight uses it) and makes it again, its clear included (the clear takes the same rule).
std::atomic<int> s_shadow_detail{ -1 };   // 0 standard, 1 high
std::atomic<uint64_t> s_shadow_switches{ 0 };
float shadow_factor()
{
    int v = s_shadow_detail.load(std::memory_order_relaxed);
    if (v < 0) {
        const char* e = getenv("DOTHEROES_SHADOW_DETAIL");
        v = e && !strcmp(e, "high") ? 1 : 0;
        s_shadow_detail.store(v, std::memory_order_relaxed);
        if (v) fprintf(stderr, "[ppfx] shadow detail: high (the shadow maps at twice the game's size)\n");
    }
    return v ? 2.0f : 1.0f;
}
float shadow_scale(uint32_t loc, uint32_t w, uint32_t h)
{
    const float base = target_scale(loc, w, h), f = shadow_factor();
    return f > base && loc == 0 && w == h && w >= 256 ? f : base;
}
std::mutex s_shadow_lock;
std::set<std::string> s_shadow_sizes;   // the depth-only targets made: "WxH (game gw x gh)"

// A rectangle in the guest's pixels, in an image's own (scaled; clipped to nw x nh)
void scale_rect(float s, const uint32_t in[4], uint32_t nw, uint32_t nh, uint32_t out[4])
{
    uint32_t x0 = spos(in[0], s), y0 = spos(in[1], s), x1 = spos(in[0] + in[2], s), y1 = spos(in[1] + in[3], s);
    if (x1 > nw) x1 = nw;
    if (y1 > nh) y1 = nh;
    if (x0 > x1) x0 = x1;
    if (y0 > y1) y0 = y1;
    out[0] = x0; out[1] = y0; out[2] = x1 - x0; out[3] = y1 - y0;
}

Img* target_image(uint32_t loc, uint32_t off, VkFormat fmt, uint32_t bpp, uint32_t w, uint32_t h)
{
    Img*& t = s_targets[akey(loc, off)];
    if (t && t->fmt == fmt && t->gw >= w && t->gh >= h) return t;
    // new, or other than this record needs: a new image (resource reuse); the
    // old one goes once nothing in flight can use it
    if (t) { s_retired.push_back(t); stats().n_retired++; }
    float sc = target_scale(loc, w, h);
    t = make_image(fmt, sdim(w, sc), sdim(h, sc), 1, bpp, true);
    if (!t && sc != 1.0f) {   // M11.2f: no memory for it at the scale: at the game's size, and the scale given up
        sc = 1.0f;
        t = make_image(fmt, w, h, 1, bpp, true);
        s_res_why = 2;
        s_res_req = (uint64_t)s_frame_gw << 32 | s_frame_gh;
        report_add("render: the rendering resolution: a target could not be made at its scale -- back to the game's size");
    }
    if (t) { t->gw = w; t->gh = h; t->sc = sc; }
    return t;
}

// ---- programs and pipelines -----------------------------------------------------------------

// M9.2g: dyn -- linked from graphics pipeline libraries (gpl_make), its depth, stencil, cull and winding dynamic,
// set from ds at each draw (gpl_dyn) until the whole pipeline replaces it (gpl_swap)
struct PipeState;
struct Pipe { VkPipeline p; uint32_t nconst; uint8_t dyn; const PipeState* ds; };
std::unordered_map<uint64_t, Pipe> s_pipes;

// M9.2: everything a pipeline is made from besides its two programs' text -- what the two creation sites read
// (PPFX's: its layout, target and a few raster bits; asp's: the guest's whole render state). Kept with the
// programs' text as a recipe in the install's own shader folder, so a preparation pass can make the pipeline
// again before play (after a driver or GPU change, or a new build) without the game. Plain words, one layout:
// the recipes file is this machine's own and its format is versioned (kRecipeFormat).
enum : uint32_t { kPipePpfx = 1, kPipeAsp = 2 };
struct PipeState {
    uint32_t kind, rt, df, stride, count, lines;
    uint32_t color_mask, front_face, zminmax, cull, cull_face, blend;
    uint32_t blend_sf_rgb, blend_df_rgb, blend_sf_a, blend_df_a, blend_eq_rgb, blend_eq_a;
    uint32_t depth_test, depth_write, depth_func;
    uint32_t stencil_test, stencil_func, stencil_func_mask, stencil_write_mask, stencil_fail, stencil_zfail, stencil_zpass;
    uint32_t nconst, reserved[3];
};
static_assert(sizeof(PipeState) == 32 * 4, "the recipes' record");
VkPipelineCache s_pcache = VK_NULL_HANDLE;   // M9.2: the native renderer's own, kept on disk (pcache_open)
bool warm_take(uint64_t key, struct Pipe* out);   // M9.2d (below)
// M9.2g (below): graphics pipeline libraries for a pipeline not made before its first draw
int gpl_mode();
VkResult gpl_make(uint64_t key, const PipeState& s, const std::string& vs, const std::string& ps, VkShaderModule vsm,
                  VkShaderModule fsm, Pipe* P);
void gpl_swap(uint64_t key, Pipe& P);
void gpl_dyn(VkCommandBuffer cb, const PipeState& s);
bool gpl_use(uint64_t key);   // linked from libraries: a pipeline the preparation did not make (all: DOTHEROES_GPL=link)
void warm_start(const std::string& dir);
using PipeCreator = VkResult (*)(VkGraphicsPipelineCreateInfo& gci, void* ctx, VkPipeline* out);
VkResult make_pipeline(const PipeState& s, VkShaderModule vsm, VkShaderModule fsm, VkPipeline* out,
                       PipeCreator create = nullptr, void* ctx = nullptr);
struct ProgParams;
void recipe_record(uint64_t key, const PipeState& s, const ProgParams& pp);

// The engine's eng_programs_text, step for step, under the translators' lock.
struct ProgParams {
    const uint8_t* vp; uint32_t vp_bytes; const uint8_t* fp; uint32_t fp_size;
    uint32_t fp_ctrl, cube_mask, vol_mask, vtex_mask, layout_mask, vp_branch_bits, ucp, srgb_output, alpha_test,
             alpha_func, unnorm_mask, shadow_mask, gamma_units, expand_units;
    uint32_t wpos[2]; int wpos_scaled;
    const rsx_fp_shadow_desc* shadow; const uint8_t* gamma_masks; const uint8_t* expand_masks;
    const uint32_t (*unnorm_dim)[3];
};

// M9.2: ProgParams by value (its arrays copied in, its programs' bytes kept beside it): what a recipe keeps, so the
// preparation pass translates the programs with the build that will run them -- a recipe outlives a change of the
// translator, where kept text would not
struct ProgFixed {
    uint32_t fp_ctrl, cube_mask, vol_mask, vtex_mask, layout_mask, vp_branch_bits, ucp, srgb_output, alpha_test,
             alpha_func, unnorm_mask, shadow_mask, gamma_units, expand_units, wpos[2], wpos_scaled, has_shadow,
             has_gamma, has_expand, has_unnorm, reserved[3];
    rsx_fp_shadow_desc shadow[16];
    uint8_t gamma[16], expand[16];
    uint32_t unnorm[16][3];
};

ProgFixed prog_fixed(const ProgParams& p)
{
    ProgFixed f = {};
    f.fp_ctrl = p.fp_ctrl; f.cube_mask = p.cube_mask; f.vol_mask = p.vol_mask; f.vtex_mask = p.vtex_mask;
    f.layout_mask = p.layout_mask; f.vp_branch_bits = p.vp_branch_bits; f.ucp = p.ucp; f.srgb_output = p.srgb_output;
    f.alpha_test = p.alpha_test; f.alpha_func = p.alpha_func; f.unnorm_mask = p.unnorm_mask;
    f.shadow_mask = p.shadow_mask; f.gamma_units = p.gamma_units; f.expand_units = p.expand_units;
    f.wpos[0] = p.wpos[0]; f.wpos[1] = p.wpos[1]; f.wpos_scaled = (uint32_t)p.wpos_scaled;
    if ((f.has_shadow = p.shadow != nullptr)) memcpy(f.shadow, p.shadow, sizeof f.shadow);
    if ((f.has_gamma = p.gamma_masks != nullptr)) memcpy(f.gamma, p.gamma_masks, sizeof f.gamma);
    if ((f.has_expand = p.expand_masks != nullptr)) memcpy(f.expand, p.expand_masks, sizeof f.expand);
    if ((f.has_unnorm = p.unnorm_dim != nullptr)) memcpy(f.unnorm, p.unnorm_dim, sizeof f.unnorm);
    return f;
}

ProgParams prog_params(const ProgFixed& f, const std::string& vp, const std::string& fp)
{
    ProgParams p = { (const uint8_t*)vp.data(), (uint32_t)vp.size(), (const uint8_t*)fp.data(), (uint32_t)fp.size(),
                     f.fp_ctrl, f.cube_mask, f.vol_mask, f.vtex_mask, f.layout_mask, f.vp_branch_bits, f.ucp,
                     f.srgb_output, f.alpha_test, f.alpha_func, f.unnorm_mask, f.shadow_mask, f.gamma_units,
                     f.expand_units, { f.wpos[0], f.wpos[1] }, (int)f.wpos_scaled,
                     f.has_shadow ? f.shadow : nullptr, f.has_gamma ? f.gamma : nullptr,
                     f.has_expand ? f.expand : nullptr, f.has_unnorm ? (const uint32_t (*)[3])f.unnorm : nullptr };
    return p;
}

// M9.2b: each program's text on its own (a program translated before play without a partner), under the
// translators' lock: their buffers and the vertex translator's branch bits are shared
bool vp_text(const ProgParams& p, std::string& vs_out)
{
    static char vs[16384];
    rsx_shader_text_lock();
    rsx_vp_set_branch_bits(p.vp_branch_bits);
    int vi = rsx_vp_decompile_compact_ex(p.vp, p.vp_bytes, p.vtex_mask, p.layout_mask, vs, sizeof vs);
    if (vi > 0 && p.ucp && rsx_vp_apply_user_clip(vs, sizeof vs, p.ucp) < 0) vi = -1;
    if (vi > 0) vs_out = vs;
    rsx_shader_text_unlock();
    return vi > 0;
}

bool fp_text(const ProgParams& p, std::string& ps_out, uint32_t* nconst)
{
    static char ps[65536];
    rsx_shader_text_lock();
    int fi = rsx_fp_decompile_buffered_shadow_color_expand_vol_ex(p.fp, p.fp_size, p.fp_ctrl, p.cube_mask, p.vol_mask,
            p.shadow_mask ? p.shadow : nullptr, p.gamma_masks, p.expand_units ? p.expand_masks : nullptr, ps, sizeof ps,
            nconst);
    if (fi > 0 && p.wpos_scaled && rsx_fp_apply_wpos_grid(ps, sizeof ps, p.wpos[0], p.wpos[1]) < 0) fi = -1;
    if (fi > 0 && rsx_fp_apply_unnorm_scale(ps, sizeof ps, p.unnorm_mask, p.unnorm_dim, p.cube_mask, p.vol_mask) < 0)
        fi = -1;
    if (fi > 0 && p.srgb_output && rsx_fp_apply_srgb_output(ps, sizeof ps) < 0) fi = -1;
    if (fi > 0 && p.alpha_test && rsx_fp_apply_alpha_test_buffered(ps, sizeof ps, p.alpha_func) < 0) fi = -1;
    if (fi > 0) ps_out = ps;
    rsx_shader_text_unlock();
    return fi > 0;
}

bool programs_text(const ProgParams& p, std::string& vs_out, std::string& ps_out, uint32_t* nconst)
{
    std::string vs, ps;
    if (!vp_text(p, vs) || !fp_text(p, ps, nconst)) return false;
    vs_out = std::move(vs);
    ps_out = std::move(ps);
    return true;
}

// M9.2c (docs/M92_SHADER_PLAN.md): state the GPU ignores, zeroed, so draws that differ only in it share one
// pipeline -- Vulkan reads none of a disabled stencil test's functions and operations, a disabled blend's factors
// and equations, a disabled depth test's function and write, a disabled cull's face, a missing colour target's
// mask, a missing depth target's depth and stencil state. PPFX's pipelines read none of these. The same in
// tools/pipeline_profiles.py's canon().
PipeState canon(PipeState s)
{
    if (s.kind != kPipeAsp) return s;
    const bool has_rt = s.rt != VK_FORMAT_UNDEFINED, has_df = s.df != VK_FORMAT_UNDEFINED;
    if (!has_df || !s.stencil_test || !has_stencil((VkFormat)s.df))
        s.stencil_test = s.stencil_func = s.stencil_func_mask = s.stencil_write_mask = s.stencil_fail = s.stencil_zfail =
            s.stencil_zpass = 0;
    if (!has_rt || !s.blend)
        s.blend = s.blend_sf_rgb = s.blend_df_rgb = s.blend_sf_a = s.blend_df_a = s.blend_eq_rgb = s.blend_eq_a = 0;
    if (!has_df || !s.depth_test) s.depth_test = s.depth_write = s.depth_func = 0;
    if (!s.cull) s.cull_face = 0;
    if (!has_rt) s.color_mask = 0;
    return s;
}

// M9.2c: the translation's parameters a pipeline's key holds -- one key function for the draws and for a recipe
// (recipe_key), so a pipeline prepared from a recipe is the one a draw looks up
struct Tr {
    uint32_t fp_ctrl, srgb, cube, vol, shadow_mask, unnorm_mask, gamma_units, expand_units, layout_mask, alpha_test,
             alpha_func;
    const uint8_t* gamma; const uint8_t* expand; const uint32_t (*unnorm)[3]; const rsx_fp_shadow_desc* shadow;
};

Tr tr_of(const ProgFixed& f)
{
    return { f.fp_ctrl, f.srgb_output, f.cube_mask, f.vol_mask, f.shadow_mask, f.unnorm_mask, f.gamma_units,
             f.expand_units, f.layout_mask, f.alpha_test, f.alpha_func, f.gamma, f.expand,
             (const uint32_t (*)[3])f.unnorm, f.shadow };
}

uint64_t key_arrays(const Tr& t, uint64_t k)
{
    k = fnv(t.gamma, 16, k); k = fnv(t.expand, 16, k);
    k = fnv(t.unnorm, 16 * 3 * sizeof(uint32_t), k); k = fnv(t.shadow, 16 * sizeof(rsx_fp_shadow_desc), k);
    return k;
}

// PPFX's: the vertex program's bytes, the fragment program's structure, the translation, the target
uint64_t key_ppfx(const uint8_t* vp, uint32_t vpn, const uint8_t* fp, uint32_t fpn, const PipeState& s, const Tr& t)
{
    uint64_t k = fnv(vp, vpn);
    k = rsx_fp_structural_hash(fp, fpn, k);
    const uint32_t ints[] = { t.fp_ctrl & 0x4Eu, t.srgb, t.cube, t.vol, t.shadow_mask, t.unnorm_mask, t.gamma_units,
                              t.expand_units, t.layout_mask, s.stride, s.rt, s.color_mask, s.front_face, s.zminmax };
    k = fnv(ints, sizeof ints, k);
    if (s.blend) {   // the depth of field's composite blended by its strength (below 100%): its own pipeline; every
                     // other PPFX pipeline (no blending) keeps its key and its prepared pipeline
        const uint32_t bl[] = { s.blend, s.blend_sf_rgb, s.blend_df_rgb, s.blend_sf_a, s.blend_df_a, s.blend_eq_rgb, s.blend_eq_a };
        k = fnv(bl, sizeof bl, k);
    }
    return key_arrays(t, k);
}

// asp's: the programs' identities (Blob::hash and size; the structural hash, seed 0xF5), the translation, the
// normalised render state
uint64_t key_asp(uint64_t vph, uint32_t vpn, uint64_t fsh, const PipeState& c, const Tr& t)
{
    const uint64_t vk[2] = { vph, (uint64_t)vpn };
    uint64_t k = fnv(&fsh, 8, fnv(vk, sizeof vk, 0xA5Bull));
    const uint32_t ints[] = { t.fp_ctrl & 0x4Eu, t.srgb, t.cube, t.vol, t.shadow_mask, t.unnorm_mask, t.gamma_units,
                              t.expand_units, t.layout_mask, c.stride, c.rt, c.df, c.color_mask, c.front_face, c.cull,
                              c.cull_face, c.blend, c.blend_sf_rgb, c.blend_df_rgb, c.blend_sf_a, c.blend_df_a,
                              c.blend_eq_rgb, c.blend_eq_a, c.depth_test, c.depth_write, c.depth_func, c.stencil_test,
                              c.stencil_func, c.stencil_func_mask, c.stencil_write_mask, c.stencil_fail, c.stencil_zfail,
                              c.stencil_zpass, t.alpha_test, t.alpha_test ? t.alpha_func : 0u, c.zminmax, c.lines };
    return key_arrays(t, fnv(ints, sizeof ints, k));
}

// M9.0: the compile log (VK_COMPILE_LOG=1, as the backend's: tests/batch_report.py counts the lines per
// segment, on the trace's clock) and the totals in the report (stats(): pipe_*)
bool compile_log()
{
    static const bool on = getenv("VK_COMPILE_LOG") != nullptr;
    return on;
}

double compile_clock()
{
    return (double)(int64_t)(ps3_ft_now() - g_ps3_ft.base) / 1e9;
}

VkShaderModule spirv_module(const std::string& hlsl, int stage)
{
    static std::vector<uint32_t> words(262144);
    uint32_t n = 0;
    char log[2048];
    RsxSpirvCacheStats c0 = {}, c1 = {};
    rsx_hlsl_to_spirv_cache_stats(&c0);
    const uint64_t t0 = now_ns();
    const int bad = rsx_hlsl_to_spirv(hlsl.c_str(), stage, words.data(), (uint32_t)words.size(), &n, log, sizeof log);
    const uint64_t t1 = now_ns();
    rsx_hlsl_to_spirv_cache_stats(&c1);
    stats().pipe_spirv_ns += t1 - t0;
    const bool glslang = c1.translations != c0.translations;
    (glslang ? stats().n_spirv_glslang : stats().n_spirv_cached)++;
    if (compile_log())
        fprintf(stderr, "[vk-compile] t=%.3f translate %s %u words %.2f ms %s\n", compile_clock(),
                stage == RSX_SHADER_STAGE_VERTEX ? "vertex" : "fragment", n, (t1 - t0) / 1e6,
                glslang ? "glslang" : c1.disk_hits != c0.disk_hits ? "disk" : "memory");
    if (bad || !n) {
        report_add((std::string("render: SPIR-V translation failed: ") + log).c_str());
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    ci.codeSize = n * 4u; ci.pCode = words.data();
    VkShaderModule m = VK_NULL_HANDLE;
    F.vkCreateShaderModule(D.device, &ci, nullptr, &m);
    return m;
}

// M9.0: one pipeline's first use, accounted: its text and SPIR-V (counted in programs_text's caller and
// spirv_module), the driver's part, the whole from c_start; with VK_COMPILE_LOG a line per pipeline (the
// backend's format: tests/batch_report.py takes the driver's milliseconds)
// M9.2d: the keys of the pipelines the last preparation made (prepared-keys.bin, read with the pipeline cache when
// that cache is valid here: pcache_open), and what the frame being drawn has spent building pipelines
std::unordered_set<uint64_t> s_prepared;
uint64_t s_frame_build_ns = 0, s_last_present_ns = 0;
uint32_t s_frame_builds = 0, s_frame_unforeseen = 0;

void compile_account(const char* kind, uint64_t key, uint64_t c_start, uint64_t c_driver, uint64_t c_end)
{
    Stats& s = stats();
    const bool prepared = s_prepared.count(key) != 0;
    (prepared ? s.n_pipe_prepared : s.n_pipe_unforeseen)++;
    (prepared ? s.pipe_prepared_ns : s.pipe_unforeseen_ns) += c_end - c_start;
    s_frame_build_ns += c_end - c_start;
    s_frame_builds++;
    if (!prepared) s_frame_unforeseen++;
    if (!prepared && g_ppfx_unforeseen_hook) g_ppfx_unforeseen_hook(key, kind, (c_end - c_start) / 1e6);
    s.pipe_driver_ns += c_end - c_driver;
    const uint64_t all = c_end - c_start;
    uint64_t m = s.pipe_max_ns.load();
    while (all > m && !s.pipe_max_ns.compare_exchange_weak(m, all)) {}
    if (all > 4000000u) s.n_pipe_over_4ms++;
    if (all > 16000000u) s.n_pipe_over_16ms++;
    if (compile_log())
        fprintf(stderr, "[vk-compile] t=%.3f pipeline %s key %016llX total %.2f ms driver %.2f ms %s\n", compile_clock(),
                kind, (unsigned long long)key, all / 1e6, (c_end - c_driver) / 1e6, prepared ? "prepared" : "unforeseen");
    /* M9.2d: in a game session's log (port/diag/game_log.h), every pipeline built during play with its time --
     * one the preparation had not made at Info (compiled now; recorded for the next preparation), one it had made
     * at Debug (taken from the prepared cache); its frame's whole time at present_native */
    else if (dh_log_session_active && dh_log_session_active()) {
        if (!prepared)
            dh_log(2, "shader", "a pipeline not prepared before play was built: %.1f ms (%s; recorded for the next "
                   "preparation)", all / 1e6, kind);
        else
            dh_log(3, "shader", "a prepared pipeline was built from the cache: %.1f ms (%s)", all / 1e6, kind);
    }
}

// M9.2d: at each frame's end, a frame that built pipelines: its whole time beside the building's, in the session log
// (Info when a pipeline in it was not prepared, or it held 4 ms or more of building), and the worst such frame
void frame_builds_end()
{
    const uint64_t now = now_ns();
    const uint64_t frame = s_last_present_ns ? now - s_last_present_ns : 0;
    s_last_present_ns = now;
    if (!s_frame_builds) return;
    Stats& s = stats();
    s.n_build_frames++;
    uint64_t m = s.build_frame_max_ns.load();
    if (frame > m) { s.build_frame_max_ns = frame; s.build_frame_max_build_ns = s_frame_build_ns; }
    if (dh_log_session_active && dh_log_session_active() && (s_frame_unforeseen || s_frame_build_ns >= 4000000u))
        dh_log(s_frame_unforeseen ? 2 : 3, "shader", "a frame of %.1f ms built %u pipeline(s) in %.1f ms (%u not prepared)",
               frame / 1e6, s_frame_builds, s_frame_build_ns / 1e6, s_frame_unforeseen);
    s_frame_build_ns = 0;
    s_frame_builds = s_frame_unforeseen = 0;
}

// The fragment translator's control word, made from the program's
// CgBinaryFragmentProgram fields (registerCount, outputFromH0, depthReplace,
// pixelKill) and the bind's txp: the translator's parameter, as libgcm's
// cellGcmSetFragmentProgram makes it.
uint32_t fp_control(const FragmentProgram& f)
{
    return (uint32_t)(f.reg_count < 2 ? 2 : f.reg_count) << 24 | (uint32_t)f.txp << 15 | 0x400u |
           (f.output_from_h0 ? 0 : 0x40u) | (f.depth_replace ? 0xEu : 0) | (f.pixel_kill ? 0x80u : 0);
}

// The colour write mask, from cellGcmSetColorMask's (or asp's) CELL_GCM_COLOR_MASK bits.
VkColorComponentFlags write_mask(uint32_t m)
{
    VkColorComponentFlags wm = 0;
    if (m >> 16 & 0xFF) wm |= VK_COLOR_COMPONENT_R_BIT;
    if (m >> 8 & 0xFF) wm |= VK_COLOR_COMPONENT_G_BIT;
    if (m & 0xFF) wm |= VK_COLOR_COMPONENT_B_BIT;
    if (m >> 24 & 0xFF) wm |= VK_COLOR_COMPONENT_A_BIT;
    return wm;
}

// The depth clamp, per draw, from its z min/max control (cellGcmSetZMinMaxControl:
// near/far culling | zclamp << 4 | ignore-w << 8) as RPCS3 decides it
// (VKGSRender, decode_rsx_state): clamped to the viewport's range, not clipped
// at the near and far planes, where the control's zclamp is set or its
// near/far culling is off. 3D Dot Game Heroes' frame-start reset sets 0x11
// every frame (docs/NATIVE_R7.md section 9), so every draw clamps: neither
// the old engine nor this renderer modelled it until 2026-11-09, and the
// castle hall's floor reflection lost the stair walls RPCS3 shows (at
// RPCS3's own camera, the reflection's mean difference 4.4 -> 1.7 of 255).
// It needs the 24-bit depth surfaces (depth_vkformat): a float surface's
// bias scales with the unclipped primitive's depth.
//   DOTHEROES_PPFX_DEPTH_CLAMP=0: clipped as before; =2: every draw clamped.
// Needs the device's depthClamp (rsx_vk_depth_clamp_ok), else clipped, said.
extern "C" int rsx_vk_depth_clamp_ok(void);
static VkBool32 depth_clamp(uint32_t zminmax)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("DOTHEROES_PPFX_DEPTH_CLAMP");
        on = !e || !*e ? 1 : *e == '0' ? 0 : *e == '2' ? 2 : 1;
        if (on && !rsx_vk_depth_clamp_ok()) {
            report_add("render: the device has no depthClamp: depth clipped at the near and far planes, not clamped");
            on = 0;
        }
        if (on == 2) fprintf(stderr, "[ppfx] every draw's depth clamped (DOTHEROES_PPFX_DEPTH_CLAMP=2)\n");
        if (!on) fprintf(stderr, "[ppfx] depth clipped, not clamped\n");
    }
    if (on == 2) return VK_TRUE;
    if (on == 1) return (zminmax >> 4 & 0xFu) || !(zminmax & 0xFu) ? VK_TRUE : VK_FALSE;
    return VK_FALSE;
}


// The pipeline for this record: its programs as the engine makes them, with
// the record's texture, sampler and surface parameters, and its render state.
// 0 when it cannot be made.
const Pipe* hl_pipeline(uint64_t k, const PipeState& s, const ProgParams& pp, const rsx_fp_constant_block& consts);
const Pipe* pipeline(const Rec* r, const rsx_vertex_layout_plan& layout, VkFormat rt, rsx_fp_constant_block* consts,
                     bool dof_fold = false, bool hl = false)
{
    const State& st = r->st;
    const uint8_t* vp = r->vp->bytes.data();
    const uint32_t vp_bytes = (uint32_t)r->vp->bytes.size();
    const uint8_t* fp = r->fp->bytes.data();
    const uint32_t fp_size = (uint32_t)r->fp->bytes.size();
    const uint32_t fp_ctrl = fp_control(st.fp);
    const uint32_t srgb = rsx_fp_srgb_output_enabled(st.fp.gamma, fp_ctrl, st.surface.color_format & 0x1Fu);
    const uint32_t sampled = rsx_fp_texture_units(fp, fp_size);
    uint32_t cube = 0, vol = 0, shadow_mask = 0, unnorm_mask = 0;
    rsx_fp_shadow_desc shadow[16] = {};
    uint8_t gamma[16] = {}, expand[16] = {};
    uint32_t unnorm[16][3] = {};
    for (uint32_t u = 0; u < 16; u++) {
        const Texture& t = st.tex[u];
        const Sampler& s = st.samp[u];
        if (!s.enable) continue;
        if (t.cubemap && t.width && t.width == t.height) cube |= 1u << u;
        if (!t.cubemap && t.dimension == 3 && t.depth > 1 && t.width && t.height) vol |= 1u << u;
        gamma[u] = gamma_mask(t, s);
        expand[u] = expand_mask(t, s);
        if (sampled >> u & 1) {
            shadow_desc(&shadow[u], t, s);
            if (shadow[u].enabled) shadow_mask |= 1u << u;
        }
        if ((t.format & RSX_TEX_FMT_UNNORM) && t.width && t.height) {
            unnorm_mask |= 1u << u;
            unnorm[u][0] = t.width; unnorm[u][1] = t.height; unnorm[u][2] = t.depth;
        }
    }
    const uint32_t gamma_units = rsx_fp_texture_gamma_units(fp, fp_size, gamma);
    for (uint32_t u = 0; u < 16; u++) if (!(gamma_units >> u & 1)) gamma[u] = 0;
    const uint32_t expand_units = rsx_fp_texture_expand_units(fp, fp_size, expand);
    for (uint32_t u = 0; u < 16; u++) if (!(expand_units >> u & 1)) expand[u] = 0;
    unnorm_mask &= sampled & ~shadow_mask;
    // M11.1: a texture's kind matters only where the program samples it -- a cube map or volume left enabled on a
    // unit it does not read made another pipeline and another translation of the same draw (docs/M11_PLAN.md 15)
    cube &= sampled;
    vol &= sampled;
    for (uint32_t u = 0; u < 16; u++) if (!(unnorm_mask >> u & 1)) unnorm[u][0] = unnorm[u][1] = unnorm[u][2] = 0;
    consts->count = 0;
    if (rsx_fp_collect_constants(fp, fp_size, consts) < 0) return nullptr;
    // vertex textures, branch bits, user clip planes: never set by PPFX (the
    // explicit state has none); a single-sample surface: no position grid
    const uint32_t vtex = 0, bb = 0, ucp = 0;
    const uint32_t wpos[2] = { 1u, 1u };
    const Raster& ra = st.raster;
    // identity: everything the translation and the pipeline are made from (M9.2c: key_ppfx, as a recipe's)
    PipeState s = {};   // M9.2: what make_pipeline builds it from (kept, with the programs, for preparation)
    s.kind = kPipePpfx; s.rt = (uint32_t)rt; s.stride = layout.stride; s.count = layout.count;
    s.color_mask = ra.color_mask; s.front_face = ra.front_face; s.zminmax = ra.zminmax;
    if (dof_fold) {   // the depth of field's composite drawn over the sharp frame it samples, by its strength
        s.blend = 1;
        s.blend_sf_rgb = s.blend_sf_a = 0x8003;   // CONSTANT_ALPHA: the composite's share (the strength)
        s.blend_df_rgb = s.blend_df_a = 0x8004;   // ONE_MINUS_CONSTANT_ALPHA: the sharp frame's
        s.blend_eq_rgb = s.blend_eq_a = 0x8006;   // ADD
    }
    const Tr tr = { fp_ctrl, srgb, cube, vol, shadow_mask, unnorm_mask, gamma_units, expand_units, layout.mask, 0u, 0u,
                    gamma, expand, (const uint32_t (*)[3])unnorm, shadow };
    const uint64_t k = key_ppfx(vp, vp_bytes, fp, fp_size, s, tr) ^ (hl ? 0x4844523248494C31ull : 0ull);
    if (hl) {   // beta.7 HDR H2: the composite's program stopped at its tone curve (hl_transform), ours alone
        const ProgParams hp = { vp, vp_bytes, fp, fp_size, fp_ctrl, cube, vol, vtex, layout.mask, bb, ucp, srgb,
                                0u, 0u, unnorm_mask, shadow_mask, gamma_units, expand_units,
                                { wpos[0], wpos[1] }, 0, shadow, gamma, expand, (const uint32_t (*)[3])unnorm };
        return hl_pipeline(k, s, hp, *consts);
    }
    auto it = s_pipes.find(k);
    if (it != s_pipes.end()) {
        if (it->second.dyn) gpl_swap(k, it->second);   // M9.2g: the whole pipeline, once made, replaces the linked one
        return it->second.p ? &it->second : nullptr;
    }
    Pipe& P = s_pipes[k];
    P.p = VK_NULL_HANDLE;
    ProgParams pp = { vp, vp_bytes, fp, fp_size, fp_ctrl, cube, vol, vtex, layout.mask, bb, ucp, srgb,
                      0u, 0u, unnorm_mask, shadow_mask, gamma_units, expand_units,
                      { wpos[0], wpos[1] }, 0, shadow, gamma, expand, (const uint32_t (*)[3])unnorm };
    // beta.7 G2 (development): DOTHEROES_PPFX_HLSL_DUMP=<dir> writes each PPFX program's translated text at its first
    // use, named by the hash the pass map prints (ppfx_fp_<hash>.hlsl) -- the game's own program: never kept in git
    if (const char* hd = getenv("DOTHEROES_PPFX_HLSL_DUMP")) {
        std::string v2, p2;
        uint32_t n2 = 0;
        if (*hd && r->fp && programs_text(pp, v2, p2, &n2)) {
            char path[600];
            snprintf(path, sizeof path, "%s/ppfx_fp_%016llX.hlsl", hd, (unsigned long long)r->fp->hash);
            if (FILE* f = fopen(path, "wb")) { fwrite(p2.data(), 1, p2.size(), f); fclose(f); }
        }
    }
    if (gpl_mode() != 2 && warm_take(k, &P)) {   // M9.2d: made by the warm-up before the draw; recorded as play met it
        s.nconst = P.nconst;
        recipe_record(k, s, pp);
        return &P;
    }
    std::string vs, ps;
    uint32_t nconst = 0;
    const uint64_t c_start = now_ns();   // M9.0: the pipeline's first use, from here (compile_account)
    const bool text_ok = programs_text(pp, vs, ps, &nconst);
    stats().pipe_text_ns += now_ns() - c_start;
    if (!text_ok || nconst != consts->count) {
        report_add("render: a record's programs did not translate");
        return nullptr;
    }
    VkShaderModule vsm = spirv_module(vs, RSX_SHADER_STAGE_VERTEX), fsm = spirv_module(ps, RSX_SHADER_STAGE_FRAGMENT);
    if (!vsm || !fsm) return nullptr;
    s.nconst = nconst;
    const uint64_t c_driver = now_ns();
    const VkResult res = gpl_use(k) ? gpl_make(k, s, vs, ps, vsm, fsm, &P) : make_pipeline(s, vsm, fsm, &P.p);
    compile_account("ppfx", k, c_start, c_driver, now_ns());
    F.vkDestroyShaderModule(D.device, vsm, nullptr);
    F.vkDestroyShaderModule(D.device, fsm, nullptr);
    if (res != VK_SUCCESS) { fail("vkCreateGraphicsPipelines", res); P.p = VK_NULL_HANDLE; return nullptr; }
    recipe_record(k, s, pp);
    P.nconst = nconst;
    stats().n_pipelines++;
    return &P;
}

// ---- R5: asp's pipelines ---------------------------------------------------------------------
// libgcm's constants (CELL_GCM_*, as the record keeps them) to Vulkan's
VkCompareOp gcm_compare(uint32_t f) { return (VkCompareOp)((f - 0x0200u) & 7u); }   // NEVER..ALWAYS in the same order
VkBlendFactor gcm_blend_factor(uint32_t f)
{
    switch (f) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}
// beta.7 (issue #20): a draw's blend constants, from the blend colour words its state holds (Raster::blend_color),
// read as the RSX reads them for the draw's target: on a 16-bit float target (CELL_GCM_SURFACE_F_W16Z16Y16X16) two half
// floats a word -- red, green from the first, blue, alpha from the second, each the word's low half first -- on any
// other an ARGB8 word, each component a byte of 255. Before, every constant-colour blend drew with 0.
float half_to_float(uint16_t h)
{
    const uint32_t s = (uint32_t)(h & 0x8000u) << 16, e = h >> 10 & 0x1Fu, m = h & 0x3FFu;
    uint32_t x;
    if (e == 0x1Fu) x = s | 0x7F800000u | m << 13;                  // infinity, NaN
    else if (e) x = s | (e + 112u) << 23 | m << 13;
    else if (!m) x = s;                                             // zero
    else {                                                          // a subnormal: normalized
        uint32_t ee = 113u, mm = m;
        while (!(mm & 0x400u)) { mm <<= 1; ee--; }
        x = s | ee << 23 | (mm & 0x3FFu) << 13;
    }
    float f;
    memcpy(&f, &x, 4);
    return f;
}
void blend_constants(const State& st, float out[4])
{
    const Raster& ra = st.raster;
    if ((st.surface.color_format & 0x1Fu) == RSX_SURFACE_FMT_F_W16Z16Y16X16) {
        out[0] = half_to_float((uint16_t)ra.blend_color); out[1] = half_to_float((uint16_t)(ra.blend_color >> 16));
        out[2] = half_to_float((uint16_t)ra.blend_color2); out[3] = half_to_float((uint16_t)(ra.blend_color2 >> 16));
    } else {
        out[0] = (float)(ra.blend_color >> 16 & 0xFFu) / 255.0f; out[1] = (float)(ra.blend_color >> 8 & 0xFFu) / 255.0f;
        out[2] = (float)(ra.blend_color & 0xFFu) / 255.0f; out[3] = (float)(ra.blend_color >> 24) / 255.0f;
    }
}

VkBlendOp gcm_blend_op(uint32_t e)
{
    switch (e) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}
VkStencilOp gcm_stencil_op(uint32_t o)
{
    switch (o) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

// DOTHEROES_ASP_DESCRIBE=<seq> (a diagnostic): the record's translated
// programs, its fragment constants, vertex inputs and sampled textures,
// into the dump directory (only when its pipeline is made: a fresh one)
void asp_describe(const Rec* r, const std::string& vs, const std::string& ps, const rsx_vertex_layout_plan& layout,
                  const rsx_fp_constant_block* fc)
{
    static long long want = -2;
    if (want == -2) { const char* e = getenv("DOTHEROES_ASP_DESCRIBE"); want = e && *e ? atoll(e) : -1; }
    if (want < 0 || (long long)r->seq < want || !s_dump[0]) return;
    want = -1;   // the first fresh pipeline at or after it
    char path[600];
    snprintf(path, sizeof path, "%s/describe_r%llu.txt", s_dump, (unsigned long long)r->seq);
    FILE* f = fopen(path, "w");
    if (!f) return;
    const State& st = r->st;
    fprintf(f, "record %llu frame %u prim %u count %u vcount %u idx %08X type %u\n", (unsigned long long)r->seq, r->frame,
            r->prim, r->count, r->vcount, r->idx_ea, r->idx_type);
    fprintf(f, "fp offset %08X ctl reg %u h0 %u txp %u kill %u input %08X tex %04X 2d %04X\n", st.fp.offset, st.fp.reg_count,
            st.fp.output_from_h0, st.fp.txp, st.fp.pixel_kill, st.fp.input_mask, st.fp.tex_mask, st.fp.tex_2d);
    for (uint32_t i = 0; i < 16; i++)
        if (st.vin[i].size)
            fprintf(f, "vin%u size %u type %u stride %u loc %u off %08X freq %u\n", i, st.vin[i].size, st.vin[i].type,
                    st.vin[i].stride, st.vin[i].location, st.vin[i].offset, st.vin[i].frequency);
    fprintf(f, "layout mask %04X stride %u count %u\n", layout.mask, layout.stride, layout.count);
    for (uint32_t u = 0; u < 16; u++)
        if (st.samp[u].enable)
            fprintf(f, "tex%u fmt %02X %ux%u mips %u remap %08X loc %u off %08X | min %u mag %u wrap %u/%u\n", u, st.tex[u].format,
                    st.tex[u].width, st.tex[u].height, st.tex[u].mipmap, st.tex[u].remap, st.tex[u].location, st.tex[u].offset,
                    st.samp[u].min_filter, st.samp[u].mag_filter, st.samp[u].wrap_s, st.samp[u].wrap_t);
    for (uint32_t k = 0; k < fc->count; k++)
        fprintf(f, "fpconst %u: %g %g %g %g\n", k, fc->values[k][0], fc->values[k][1], fc->values[k][2], fc->values[k][3]);
    fprintf(f, "raster blend %u %04X/%04X alpha %u %04X ref %u depth %u/%u %04X cull %u %04X/%04X cmask %08X\n",
            st.raster.blend, st.raster.blend_sf_rgb, st.raster.blend_df_rgb, st.raster.alpha_test, st.raster.alpha_func,
            st.raster.alpha_ref, st.raster.depth_test, st.raster.depth_write, st.raster.depth_func, st.raster.cull,
            st.raster.cull_face, st.raster.front_face, st.raster.color_mask);
    fprintf(f, "\n---- vertex program (HLSL)\n%s\n---- fragment program (HLSL)\n%s\n", vs.c_str(), ps.c_str());
    fclose(f);
}

// The pipeline for an asp record: its programs as for PPFX's (pipeline()),
// with the alpha test in the fragment program, and its whole render state:
// blend, depth, stencil, cull, polygon offset (dynamic), the colour mask;
// a colour format of VK_FORMAT_UNDEFINED for a depth-only pass. Null when it
// cannot be made.
// R5: what asp's draws read from a fragment program's bytes, once a
// program -- records' programs are interned by content, so a blob's hash
// names its bytes: the units it samples, its structural hash, its buffered
// constants, and (by the textures' gamma and expansion masks) the units
// those apply to
struct FpInfo {
    uint32_t sampled = 0;
    bool ok = false;
    uint64_t shash = 0;
    uint32_t nconst = 0;
    std::vector<uint32_t> consts;
    std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> units;
};
std::unordered_map<uint64_t, FpInfo> s_fpinfo;
FpInfo& fp_info(const Blob* b)
{
    const uint64_t key = b->hash ^ ((uint64_t)b->bytes.size() << 40);
    auto it = s_fpinfo.find(key);
    if (it != s_fpinfo.end()) return it->second;
    if (s_fpinfo.size() > 8192) s_fpinfo.clear();
    FpInfo& f = s_fpinfo[key];
    const uint8_t* fp = b->bytes.data();
    const uint32_t n = (uint32_t)b->bytes.size();
    f.sampled = rsx_fp_texture_units(fp, n);
    f.shash = rsx_fp_structural_hash(fp, n, 0xF5ull);
    rsx_fp_constant_block cb;
    cb.count = 0;
    f.ok = rsx_fp_collect_constants(fp, n, &cb) >= 0;
    if (f.ok) { f.nconst = cb.count; f.consts.assign(&cb.values[0][0], &cb.values[0][0] + (size_t)cb.count * 4); }
    return f;
}
// a vertex program's inputs (the layout's mask), once a program
std::unordered_map<uint64_t, uint32_t> s_vpmask;

// DOTHEROES_PPFX_HOT=<t> (a diagnostic): an asp draw's colour output with a
// component that is not finite or whose magnitude exceeds t is written as
// (0, 0, 64, 1), bright blue -- to find which draws put the extreme values in
// the scene that PPFX's glare draws stars from (the first dungeon's sparkling
// hero, 2026-11-07). The translator otherwise writes a NaN output as 0.
static void asp_hot_mark(std::string& ps)
{
    static float hot = -2.0f;
    if (hot == -2.0f) {
        const char* e = getenv("DOTHEROES_PPFX_HOT");
        hot = e && *e ? (float)atof(e) : -1.0f;
        if (hot > 0) fprintf(stderr, "[ppfx] DOTHEROES_PPFX_HOT: asp outputs beyond %g or not finite show blue\n", hot);
    }
    // DOTHEROES_PPFX_PS_SUB=<from>@@<to>[##<from>@@<to>...] (a diagnostic, the
    // same place): text substitutions in the translated pixel shader -- a term
    // switched off to see what it puts on screen (the dungeon hero, 2026-11-07)
    static std::vector<std::pair<std::string, std::string>> subs;
    static int subs_read = 0;
    if (!subs_read) {
        subs_read = 1;
        const char* e = getenv("DOTHEROES_PPFX_PS_SUB");
        std::string all = e ? e : "";
        for (size_t at = 0; at < all.size();) {
            size_t end = all.find("##", at);
            if (end == std::string::npos) end = all.size();
            const std::string one = all.substr(at, end - at);
            const size_t mid = one.find("@@");
            if (mid != std::string::npos) subs.emplace_back(one.substr(0, mid), one.substr(mid + 2));
            at = end + 2;
        }
        if (!subs.empty()) fprintf(stderr, "[ppfx] DOTHEROES_PPFX_PS_SUB: %zu substitutions\n", subs.size());
    }
    for (const auto& s : subs)
        for (size_t k = ps.find(s.first); k != std::string::npos && !s.first.empty(); k = ps.find(s.first, k + s.second.size()))
            ps.replace(k, s.first.size(), s.second);
    // DOTHEROES_PPFX_SHOW_UNIT=<u> (a diagnostic, the same place): a program
    // that samples unit u at tc0 outputs that sample, unlit -- which image the
    // unit really has (the dungeon hero's colour texture, 2026-11-07)
    static int show = -2;
    if (show == -2) {
        const char* e = getenv("DOTHEROES_PPFX_SHOW_UNIT");
        show = e && *e ? atoi(e) : -1;
        if (show >= 0) fprintf(stderr, "[ppfx] DOTHEROES_PPFX_SHOW_UNIT: unit %d's sample at tc0 is the output\n", show);
    }
    if (show >= 0 && show < 16) {
        char smp[96];
        snprintf(smp, sizeof smp, "rsx_tex[%d].Sample(rsx_samp[%d], ((input.tc0).xyzw).xy)", show, show);
        if (ps.find(smp) != std::string::npos) {
            for (int n = -1; n < 4; n++) {
                char v[8], from[64];
                if (n < 0) snprintf(v, sizeof v, "_o"); else snprintf(v, sizeof v, "_o%d", n);
                snprintf(from, sizeof from, "(%s == %s) ? %s : (float4)0", v, v, v);
                const std::string to = std::string("float4((") + smp + ").rgb, 1.0)";
                for (size_t k = ps.find(from); k != std::string::npos; k = ps.find(from, k + to.size()))
                    ps.replace(k, strlen(from), to);
            }
        }
    }
    if (hot <= 0) return;
    size_t at = ps.find("PSOutput main(");
    if (at == std::string::npos) at = ps.find("float4 main(");
    if (at == std::string::npos) return;
    char def[320];
    snprintf(def, sizeof def, "float4 _rsx_hot(float4 o) { float4 a = abs(o); return (a.x <= %.9g && a.y <= %.9g && "
             "a.z <= %.9g && a.w <= %.9g) ? o : float4(0, 0, 64, 1); }\n", hot, hot, hot, hot);
    ps.insert(at, def);
    // the outputs: "(_oN == _oN) ? _oN : (float4)0" and "(_o == _o) ? _o : (float4)0"
    for (int n = -1; n < 4; n++) {
        char v[8], from[64], to[32];
        if (n < 0) snprintf(v, sizeof v, "_o"); else snprintf(v, sizeof v, "_o%d", n);
        snprintf(from, sizeof from, "(%s == %s) ? %s : (float4)0", v, v, v);
        snprintf(to, sizeof to, "_rsx_hot(%s)", v);
        for (size_t k = ps.find(from); k != std::string::npos; k = ps.find(from, k + strlen(to)))
            ps.replace(k, strlen(from), to);
    }
}

// R8: lines -- the character editor's grid (LINES, LINE_LOOP, LINE_STRIP: 2, 3, 4). Drawn as a Vulkan line
// list, width 1 (the width the game sets; a wider one is counted, r7_unmodelled), the strip and the loop
// unrolled into pairs. Points (1) are not drawn yet: none has been seen.
static inline bool prim_lines(uint32_t prim) { return prim >= 2u && prim <= 4u; }
static uint32_t line_index_count(uint32_t prim, uint32_t n)
{
    if (n < 2) return 0;
    return prim == 2u ? n - n % 2u : prim == 4u ? 2u * (n - 1u) : 2u * n;
}
static void line_indices(uint32_t prim, uint32_t n, const uint32_t* v, uint32_t* out)
{
    if (n < 2) return;
    if (prim == 2u) { for (uint32_t i = 0; i < n - n % 2u; i++) out[i] = v[i]; return; }
    uint32_t k = 0;
    for (uint32_t i = 0; i + 1 < n; i++) { out[k++] = v[i]; out[k++] = v[i + 1]; }
    if (prim == 3u) { out[k++] = v[n - 1]; out[k++] = v[0]; }
}

const Pipe* pipeline_asp(const Rec* r, const rsx_vertex_layout_plan& layout, VkFormat rt, VkFormat df,
                         rsx_fp_constant_block* consts)
{
    const State& st = r->st;
    const uint8_t* vp = r->vp->bytes.data();
    const uint32_t vp_bytes = (uint32_t)r->vp->bytes.size();
    const uint8_t* fp = r->fp->bytes.data();
    const uint32_t fp_size = (uint32_t)r->fp->bytes.size();
    const uint32_t fp_ctrl = fp_control(st.fp);
    const uint32_t srgb = rt != VK_FORMAT_UNDEFINED ? rsx_fp_srgb_output_enabled(st.fp.gamma, fp_ctrl, st.surface.color_format & 0x1Fu) : 0;
    FpInfo& fi = fp_info(r->fp.get());
    const uint32_t sampled = fi.sampled;
    uint32_t cube = 0, vol = 0, shadow_mask = 0, unnorm_mask = 0;
    rsx_fp_shadow_desc shadow[16] = {};
    uint8_t gamma[16] = {}, expand[16] = {};
    uint32_t unnorm[16][3] = {};
    for (uint32_t u = 0; u < 16; u++) {
        const Texture& t = st.tex[u];
        const Sampler& sm = st.samp[u];
        if (!sm.enable) continue;
        if (t.cubemap && t.width && t.width == t.height) cube |= 1u << u;
        if (!t.cubemap && t.dimension == 3 && t.depth > 1 && t.width && t.height) vol |= 1u << u;
        gamma[u] = gamma_mask(t, sm);
        expand[u] = expand_mask(t, sm);
        if (sampled >> u & 1) {
            shadow_desc(&shadow[u], t, sm);
            if (shadow[u].enabled) shadow_mask |= 1u << u;
        }
        if ((t.format & RSX_TEX_FMT_UNNORM) && t.width && t.height) {
            unnorm_mask |= 1u << u;
            unnorm[u][0] = t.width; unnorm[u][1] = t.height; unnorm[u][2] = t.depth;
        }
    }
    uint32_t gamma_units, expand_units;
    {
        const uint64_t gk = fnv(gamma, sizeof gamma, fnv(expand, sizeof expand));
        auto gt = fi.units.find(gk);
        if (gt != fi.units.end()) { gamma_units = gt->second.first; expand_units = gt->second.second; }
        else {
            gamma_units = rsx_fp_texture_gamma_units(fp, fp_size, gamma);
            expand_units = rsx_fp_texture_expand_units(fp, fp_size, expand);
            if (fi.units.size() < 64) fi.units[gk] = { gamma_units, expand_units };
        }
    }
    for (uint32_t u = 0; u < 16; u++) if (!(gamma_units >> u & 1)) gamma[u] = 0;
    for (uint32_t u = 0; u < 16; u++) if (!(expand_units >> u & 1)) expand[u] = 0;
    unnorm_mask &= sampled & ~shadow_mask;
    // M11.1: a texture's kind matters only where the program samples it -- a cube map or volume left enabled on a
    // unit it does not read made another pipeline and another translation of the same draw (docs/M11_PLAN.md 15)
    cube &= sampled;
    vol &= sampled;
    for (uint32_t u = 0; u < 16; u++) if (!(unnorm_mask >> u & 1)) unnorm[u][0] = unnorm[u][1] = unnorm[u][2] = 0;
    consts->count = 0;
    if (fi.ok) { consts->count = fi.nconst; if (fi.nconst) memcpy(consts->values, fi.consts.data(), (size_t)fi.nconst * 16); }
    if (!fi.ok) {
        static int said = 0;
        if (said++ < 4) {
            char line[200];
            snprintf(line, sizeof line, "render: asp: the fragment program's constants could not be collected (%u bytes, first %02X%02X%02X%02X)",
                     fp_size, fp[0], fp[1], fp[2], fp[3]);
            report_add(line);
        }
        return nullptr;
    }
    const Raster& ra = st.raster;
    const uint32_t alpha_test = ra.alpha_test ? 1u : 0u, alpha_func = ra.alpha_func;
    // M9.2: what make_pipeline builds it from (kept, with the programs, for preparation); M9.2c: normalised, and
    // keyed by key_asp, as a recipe's
    PipeState s = {};
    s.kind = kPipeAsp; s.rt = (uint32_t)rt; s.df = (uint32_t)df; s.stride = layout.stride; s.count = layout.count;
    s.lines = prim_lines(r->prim) ? 1u : 0u;
    s.color_mask = ra.color_mask; s.front_face = ra.front_face; s.zminmax = ra.zminmax;
    s.cull = ra.cull; s.cull_face = ra.cull_face; s.blend = ra.blend;
    s.blend_sf_rgb = ra.blend_sf_rgb; s.blend_df_rgb = ra.blend_df_rgb; s.blend_sf_a = ra.blend_sf_a;
    s.blend_df_a = ra.blend_df_a; s.blend_eq_rgb = ra.blend_eq_rgb; s.blend_eq_a = ra.blend_eq_a;
    s.depth_test = ra.depth_test; s.depth_write = ra.depth_write; s.depth_func = ra.depth_func;
    s.stencil_test = ra.stencil_test; s.stencil_func = ra.stencil_func; s.stencil_func_mask = ra.stencil_func_mask;
    s.stencil_write_mask = ra.stencil_write_mask; s.stencil_fail = ra.stencil_fail; s.stencil_zfail = ra.stencil_zfail;
    s.stencil_zpass = ra.stencil_zpass;
    s = canon(s);
    const Tr tr = { fp_ctrl, srgb, cube, vol, shadow_mask, unnorm_mask, gamma_units, expand_units, layout.mask,
                    alpha_test, alpha_func, gamma, expand, (const uint32_t (*)[3])unnorm, shadow };
    const uint64_t k = key_asp(r->vp->hash, vp_bytes, fi.shash, s, tr);
    auto it = s_pipes.find(k);
    if (it != s_pipes.end()) {
        if (it->second.dyn) gpl_swap(k, it->second);   // M9.2g: the whole pipeline, once made, replaces the linked one
        return it->second.p ? &it->second : nullptr;
    }
    Pipe& P = s_pipes[k];
    P.p = VK_NULL_HANDLE;
    const uint32_t wpos[2] = { 1u, 1u };
    ProgParams pp = { vp, vp_bytes, fp, fp_size, fp_ctrl, cube, vol, 0u, layout.mask, 0u, 0u, srgb,
                      alpha_test, alpha_func, unnorm_mask, shadow_mask, gamma_units, expand_units,
                      { wpos[0], wpos[1] }, 0, shadow, gamma, expand, (const uint32_t (*)[3])unnorm };
    if (gpl_mode() != 2 && warm_take(k, &P)) {   // M9.2d: made by the warm-up before the draw; recorded as play met it
        s.nconst = P.nconst;
        recipe_record(k, s, pp);
        return &P;
    }
    std::string vs, ps;
    uint32_t nconst = 0;
    const uint64_t c_start = now_ns();   // M9.0: the pipeline's first use, from here (compile_account)
    const bool text_ok = programs_text(pp, vs, ps, &nconst);
    stats().pipe_text_ns += now_ns() - c_start;
    if (!text_ok || nconst != consts->count) {
        report_add("render: an asp record's programs did not translate");
        return nullptr;
    }
    asp_describe(r, vs, ps, layout, consts);
    asp_hot_mark(ps);
    VkShaderModule vsm = spirv_module(vs, RSX_SHADER_STAGE_VERTEX), fsm = spirv_module(ps, RSX_SHADER_STAGE_FRAGMENT);
    if (!vsm || !fsm) return nullptr;
    s.nconst = nconst;
    const uint64_t c_driver = now_ns();
    const VkResult res = gpl_use(k) ? gpl_make(k, s, vs, ps, vsm, fsm, &P) : make_pipeline(s, vsm, fsm, &P.p);
    compile_account("asp", k, c_start, c_driver, now_ns());
    F.vkDestroyShaderModule(D.device, vsm, nullptr);
    F.vkDestroyShaderModule(D.device, fsm, nullptr);
    if (res != VK_SUCCESS) { fail("vkCreateGraphicsPipelines (asp)", res); P.p = VK_NULL_HANDLE; return nullptr; }
    recipe_record(k, s, pp);
    P.nconst = nconst;
    stats().n_pipelines++;
    return &P;
}

// ---- M9.2: one pipeline from its state; the pipeline cache; the recipes; the preparation pass -----------
// (docs/M9_LAUNCHER_PLAN.md section 11, docs/SHADER_PREPARATION.md steps 1-3)

// the pipeline the two creation sites made inline until M9.2, from the state they read: PPFX's (no depth, no
// blending, culling off) and asp's (the guest's whole render state), through the pipeline cache
VkResult make_pipeline(const PipeState& in, VkShaderModule vsm, VkShaderModule fsm, VkPipeline* out,
                       PipeCreator create, void* ctx)
{
    const PipeState s = canon(in);   // M9.2c: a recipe recorded before the normalisation makes the same pipeline
    const VkFormat rt = (VkFormat)s.rt, df = (VkFormat)s.df;
    const bool asp = s.kind == kPipeAsp;
    VkPipelineShaderStageCreateInfo stg[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vsm, "main", nullptr },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fsm, "main", nullptr } };
    VkVertexInputBindingDescription vb = { 0, s.stride, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[16];
    const uint32_t count = s.count < 16 ? s.count : 16;
    for (uint32_t i = 0; i < count; i++) va[i] = { i, 0, VK_FORMAT_R32G32B32A32_SFLOAT, i * 16u };
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = count; vi.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    // every primitive rebuilt as a triangle list, but asp's lines: a line list
    ia.topology = asp && s.lines ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vps.viewportCount = 1; vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo ras = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    ras.polygonMode = VK_POLYGON_MODE_FILL;
    ras.depthClampEnable = depth_clamp(s.zminmax);
    // PPFX: culling off (checked by the caller). asp, as the engine (rsx_vulkan_backend.c): CULL_FACE FRONT and
    // FRONT_AND_BACK cull front faces; the winding judged on screen after the vertex stage's Y flip
    ras.cullMode = !asp || !s.cull ? VK_CULL_MODE_NONE
                 : (s.cull_face == 0x0404u || s.cull_face == 0x0408u) ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
    ras.frontFace = s.front_face == 0x0901u ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (asp) {   // DOTHEROES_ASP_CULL_FLIP=1 (a test of the winding's orientation): the other face front
        static const bool flip = [] { const char* e = getenv("DOTHEROES_ASP_CULL_FLIP"); return e && *e == '1'; }();
        if (flip) ras.frontFace = ras.frontFace == VK_FRONT_FACE_CLOCKWISE ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    }
    ras.depthBiasEnable = VK_TRUE; ras.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkStencilOpState face = {};
    face.failOp = gcm_stencil_op(s.stencil_fail); face.depthFailOp = gcm_stencil_op(s.stencil_zfail);
    face.passOp = gcm_stencil_op(s.stencil_zpass); face.compareOp = gcm_compare(s.stencil_func);
    face.compareMask = s.stencil_func_mask; face.writeMask = s.stencil_write_mask; face.reference = 0;   // dynamic
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = df != VK_FORMAT_UNDEFINED && s.depth_test ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = ds.depthTestEnable && s.depth_write ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp = gcm_compare(s.depth_func);
    ds.stencilTestEnable = df != VK_FORMAT_UNDEFINED && has_stencil(df) && s.stencil_test ? VK_TRUE : VK_FALSE;
    ds.front = face; ds.back = face;
    ds.minDepthBounds = 0.0f; ds.maxDepthBounds = 1.0f;
    VkPipelineColorBlendAttachmentState cba = {};
    cba.blendEnable = s.blend ? VK_TRUE : VK_FALSE;   // a PPFX pipeline's only for the depth of field's fold (below)
    if (asp || s.blend) {
        cba.srcColorBlendFactor = gcm_blend_factor(s.blend_sf_rgb); cba.dstColorBlendFactor = gcm_blend_factor(s.blend_df_rgb);
        cba.colorBlendOp = gcm_blend_op(s.blend_eq_rgb);
        cba.srcAlphaBlendFactor = gcm_blend_factor(s.blend_sf_a); cba.dstAlphaBlendFactor = gcm_blend_factor(s.blend_df_a);
        cba.alphaBlendOp = gcm_blend_op(s.blend_eq_a);
    }
    cba.colorWriteMask = write_mask(s.color_mask);
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = !asp || rt != VK_FORMAT_UNDEFINED ? 1u : 0u; cb.pAttachments = &cba;
    const VkDynamicState dyn[5] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                    VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = 5; dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gci.stageCount = 2; gci.pStages = stg; gci.pVertexInputState = &vi; gci.pInputAssemblyState = &ia;
    gci.pViewportState = &vps; gci.pRasterizationState = &ras; gci.pMultisampleState = &ms; gci.pColorBlendState = &cb;
    gci.pDepthStencilState = asp ? &ds : nullptr; gci.pDynamicState = &dy; gci.layout = s_pl;
    gci.renderPass = asp ? render_pass2(rt, df) : render_pass(rt);
    if (create) return create(gci, ctx, out);   // M9.2d: the graphics pipeline library probe
    return F.vkCreateGraphicsPipelines(D.device, s_pcache, 1, &gci, nullptr, out);
}

// The pipeline cache: <shader folder>/native-pipelines.vkpc, used for the same renderer (kPipeVersion: raised
// when make_pipeline's pipelines change), GPU, driver version and driver cache UUID only, its data checked by a
// checksum (a damaged file is not handed to the driver), at most kPcMaxBytes; saved by a thread of its own when it
// has grown, after a preparation pass, at exit and at a test's stop. Anything else: the cache starts empty and the
// report says why.
constexpr uint32_t kPcMagic = 0x4350564Eu;   // "NVPC"
constexpr uint32_t kPcFormat = 1, kPipeVersion = 4;   // 2 (M9.2c): the ignored render state normalised; 3 (M11.1):
                                                      // texture kinds only of the units a program samples; 4 (M11.1b,
                                                      // B-008): the layout's per-unit texture bindings 17-31
constexpr uint32_t kPcMaxBytes = 256u << 20;
struct PcHeader {
    uint32_t magic, format, renderer, vendor, device, driver;
    uint8_t uuid[VK_UUID_SIZE];
    uint32_t bytes, reserved;
    uint64_t sum;
};
std::string s_pc_path, s_pc_state = "none";
size_t s_pc_saved = 0, s_pc_loaded = 0;
std::mutex s_pc_mu;

uint64_t fnv64(const void* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001b3ull; }
    return h;
}

std::string cache_dir()
{
    const char* d = getenv("PS3RECOMP_SPIRV_CACHE");
    return d && *d && strcmp(d, "off") && strcmp(d, "0") ? std::string(d) : std::string();
}

void pcache_save()
{
    std::lock_guard<std::mutex> lk(s_pc_mu);
    if (!s_pcache || s_pc_path.empty()) return;
    size_t n = 0;
    if (F.vkGetPipelineCacheData(D.device, s_pcache, &n, nullptr) != VK_SUCCESS || !n || n == s_pc_saved ||
        n > kPcMaxBytes)
        return;
    std::vector<uint8_t> d(n);
    if (F.vkGetPipelineCacheData(D.device, s_pcache, &n, d.data()) != VK_SUCCESS) return;
    d.resize(n);
    VkPhysicalDeviceProperties p;
    F.GetPhysicalDeviceProperties(D.phys, &p);
    PcHeader h = { kPcMagic, kPcFormat, kPipeVersion, p.vendorID, p.deviceID, p.driverVersion, {}, (uint32_t)n, 0,
                   fnv64(d.data(), n) };
    memcpy(h.uuid, p.pipelineCacheUUID, VK_UUID_SIZE);
    const std::string tmp = s_pc_path + ".part";
    FILE* f = fopen(tmp.c_str(), "wb");
    bool ok = f && fwrite(&h, sizeof h, 1, f) == 1 && fwrite(d.data(), 1, n, f) == n;
    if (f) ok = fclose(f) == 0 && ok;
#ifdef _WIN32
    if (ok) remove(s_pc_path.c_str());
#endif
    if (ok && rename(tmp.c_str(), s_pc_path.c_str()) == 0) s_pc_saved = n;
    else remove(tmp.c_str());
}

void pcache_open()
{
    const std::string dir = cache_dir();
    VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    std::vector<uint8_t> data;
    const char* why = nullptr;
    if (dir.empty()) {
        why = "no cache folder (PS3RECOMP_SPIRV_CACHE)";
    } else {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        s_pc_path = dir + "/native-pipelines.vkpc";
        VkPhysicalDeviceProperties p;
        F.GetPhysicalDeviceProperties(D.phys, &p);
        FILE* f = fopen(s_pc_path.c_str(), "rb");
        PcHeader h = {};
        if (!f) why = "none yet";
        else if (fread(&h, sizeof h, 1, f) != 1 || h.magic != kPcMagic || h.format != kPcFormat)
            why = "not a pipeline cache of this format";
        else if (h.renderer != kPipeVersion) why = "made by another version of the renderer";
        else if (h.vendor != p.vendorID || h.device != p.deviceID) why = "made on another GPU";
        else if (h.driver != p.driverVersion) why = "made with another driver version";
        else if (memcmp(h.uuid, p.pipelineCacheUUID, VK_UUID_SIZE)) why = "the driver's cache UUID differs";
        else if (!h.bytes || h.bytes > kPcMaxBytes) why = "its size is out of bounds";
        else {
            data.resize(h.bytes);
            if (fread(data.data(), 1, h.bytes, f) != h.bytes) why = "short";
            else if (fnv64(data.data(), data.size()) != h.sum) why = "damaged (its checksum differs)";
        }
        if (f) fclose(f);
    }
    if (!why) { ci.initialDataSize = data.size(); ci.pInitialData = data.data(); }
    if (F.vkCreatePipelineCache(D.device, &ci, nullptr, &s_pcache) != VK_SUCCESS) {
        s_pcache = VK_NULL_HANDLE;
        if (ci.pInitialData) {
            why = "the driver refused the saved data";
            ci.initialDataSize = 0;
            ci.pInitialData = nullptr;
            if (F.vkCreatePipelineCache(D.device, &ci, nullptr, &s_pcache) != VK_SUCCESS) s_pcache = VK_NULL_HANDLE;
        }
    }
    s_pc_loaded = why ? 0 : data.size();
    s_pc_saved = s_pc_loaded;
    char line[600];
    if (why) snprintf(line, sizeof line, "render: pipeline cache %s: starting empty (%s)", s_pc_path.c_str(), why);
    else snprintf(line, sizeof line, "render: pipeline cache %s: %.1f MB for this GPU and driver, reused",
                  s_pc_path.c_str(), data.size() / 1048576.0);
    s_pc_state = why ? why : "reused";
    report_add(line);
    // M9.2d: the keys the last preparation made -- prepared, as long as the cache they were made into is valid here
    if (!why) {
        FILE* kf = fopen((dir + "/prepared-keys.bin").c_str(), "rb");
        uint32_t head[2] = {};
        if (kf && fread(head, sizeof head, 1, kf) == 1 && head[0] == 0x31594B50u && head[1] < (1u << 22)) {
            std::vector<uint64_t> keys(head[1]);
            if (!keys.empty() && fread(keys.data(), 8, keys.size(), kf) == keys.size()) s_prepared.insert(keys.begin(), keys.end());
        }
        if (kf) fclose(kf);
        warm_start(dir);   // M9.2d
    }
    fprintf(stderr, "[%s]\n", line);
    if (!s_pc_path.empty() && s_pcache) {
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(10));
                pcache_save();
            }
        }).detach();
    }
}

// The recipes: native-recipes.bin (DOTHEROES_RECIPES: an install's data/cache/, shared by every build; else the
// shader folder), appended as pipelines are first made -- each a record (its key, its state, the translation's
// parameters, the two programs' bytes as the game gave them) and a checksum; a record cut short by a crash ends
// the file there. The programs are the player's own game's: the file stays in their install (never distributed).
// Format 2 (M9.2): the programs, not their text, so a later build's translator makes the text again.
constexpr uint32_t kRecipeMagic = 0x32504352u;   // "RCP2"
constexpr uint32_t kRecipeFormat = 2;
constexpr uint64_t kRecipeMaxBytes = 128ull << 20;
struct RecipeHead { uint32_t magic, format; uint64_t key; PipeState s; ProgFixed f; uint32_t vp_len, fp_len; };
struct Recipe { uint64_t key; PipeState s; ProgFixed f; std::string vp, fp; };
VkFormat depth_vkformat(uint32_t depth_format);

// M11.4: a recipe's depth target in this device's one depth format (depth_vkformat), as its draws have it -- a
// recipe recorded where the device has D24 (D24_UNORM_S8: the manifest's, the profiles') read where it has not
// (AMD: D32_SFLOAT_S8), or back; else no pipeline prepared from it is the one a draw looks up
void recipe_host_depth(PipeState& s)
{
    // no device yet (`--shader-inventory --recipes`, before ppfx::init: the review's W-3): the recipe as recorded
    if (!D.phys || !F.GetPhysicalDeviceFormatProperties) return;
    if (s.kind == kPipeAsp && s.df != VK_FORMAT_UNDEFINED) s.df = (uint32_t)depth_vkformat(0);
}

// M9.2c: the key a draw would look this recipe's pipeline up by (key_ppfx / key_asp, as the draws make it): a
// recipe's stored key is not trusted -- one recorded before the normalisation, or made before play from the
// player's disc (key 0), gets its key here
uint64_t recipe_key(const Recipe& r)
{
    const PipeState c = canon(r.s);
    const Tr t = tr_of(r.f);
    const uint8_t* vp = (const uint8_t*)r.vp.data();
    const uint8_t* fp = (const uint8_t*)r.fp.data();
    if (r.s.kind == kPipeAsp)
        return key_asp(program_hash(vp, r.vp.size()), (uint32_t)r.vp.size(),
                       rsx_fp_structural_hash(fp, (uint32_t)r.fp.size(), 0xF5ull), c, t);
    return key_ppfx(vp, (uint32_t)r.vp.size(), fp, (uint32_t)r.fp.size(), c, t);
}
std::mutex s_rc_mu;
FILE* s_rc = nullptr;
std::unordered_set<uint64_t> s_rc_keys;
uint64_t s_rc_bytes = 0;
uint32_t s_rc_loaded = 0, s_rc_new = 0, s_rc_keymiss = 0;

std::string recipes_path()
{
    const char* e = getenv("DOTHEROES_RECIPES");
    if (e && *e) return e;
    const std::string dir = cache_dir();
    return dir.empty() ? std::string() : dir + "/native-recipes.bin";
}

uint32_t recipe_sum(const RecipeHead& h, const std::string& vp, const std::string& fp)
{
    uint64_t x = fnv64(&h, sizeof h) ^ (fnv64(vp.data(), vp.size()) * 31) ^ (fnv64(fp.data(), fp.size()) * 131);
    return (uint32_t)(x ^ (x >> 32));
}

// every whole record of the file (and where the whole ones end); a record of another format ends the reading
std::vector<Recipe> recipes_read(const std::string& path, long* good_end)
{
    std::vector<Recipe> out;
    *good_end = 0;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return out;
    for (;;) {
        RecipeHead h;
        if (fread(&h, sizeof h, 1, f) != 1 || h.magic != kRecipeMagic || h.format != kRecipeFormat ||
            h.vp_len > (1u << 20) || h.fp_len > (1u << 20))
            break;
        Recipe r{ h.key, h.s, h.f, std::string(h.vp_len, '\0'), std::string(h.fp_len, '\0') };
        uint32_t sum = 0;
        if ((h.vp_len && fread(&r.vp[0], 1, h.vp_len, f) != h.vp_len) ||
            (h.fp_len && fread(&r.fp[0], 1, h.fp_len, f) != h.fp_len) || fread(&sum, 4, 1, f) != 1 ||
            sum != recipe_sum(h, r.vp, r.fp))
            break;
        // M11.1: texture kinds only of the units the fragment program samples, as the draws key them now (a recipe
        // recorded before kept a cube map or volume left enabled on a unit the program never reads)
        const uint32_t units = r.fp.empty() ? 0u : rsx_fp_texture_units((const uint8_t*)r.fp.data(), (uint32_t)r.fp.size());
        r.f.cube_mask &= units;
        r.f.vol_mask &= units;
        recipe_host_depth(r.s);
        out.push_back(std::move(r));
        *good_end = ftell(f);
    }
    fclose(f);
    return out;
}

void recipes_open()
{
    const std::string path = recipes_path();
    if (path.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    long end = 0;
    const std::vector<Recipe> rs = recipes_read(path, &end);
    for (const Recipe& r : rs) s_rc_keys.insert(recipe_key(r));   // M9.2c: as the draws key them now
    s_rc_loaded = (uint32_t)s_rc_keys.size();
    if (std::filesystem::exists(path, ec) && (uintmax_t)end != std::filesystem::file_size(path, ec))
        std::filesystem::resize_file(path, (uintmax_t)end, ec);   // a record cut short, or an older format: rewritten
    s_rc_bytes = (uint64_t)end;
    s_rc = fopen(path.c_str(), "ab");
}

void recipe_record(uint64_t key, const PipeState& s, const ProgParams& pp)
{
    std::lock_guard<std::mutex> lk(s_rc_mu);
    if (!s_rc || s_rc_keys.count(key) || s_rc_bytes > kRecipeMaxBytes) return;
    const std::string vp((const char*)pp.vp, pp.vp_bytes), fp((const char*)pp.fp, pp.fp_size);
    RecipeHead h = { kRecipeMagic, kRecipeFormat, key, s, prog_fixed(pp), (uint32_t)vp.size(), (uint32_t)fp.size() };
    {   // M9.2c: the key made again from what is kept must be the draw's, or a prepared pipeline would never be found
        const Recipe r{ key, s, h.f, vp, fp };
        if (recipe_key(r) != key && s_rc_keymiss++ < 4) {
            char line[160];
            snprintf(line, sizeof line, "render: a recipe's key made again differs from its draw's (kind %u)", s.kind);
            report_add(line);
        }
    }
    const uint32_t sum = recipe_sum(h, vp, fp);
    bool ok = fwrite(&h, sizeof h, 1, s_rc) == 1 && fwrite(vp.data(), 1, vp.size(), s_rc) == vp.size() &&
              fwrite(fp.data(), 1, fp.size(), s_rc) == fp.size() && fwrite(&sum, 4, 1, s_rc) == 1;
    fflush(s_rc);
    if (ok) {
        s_rc_keys.insert(key);
        s_rc_bytes += sizeof h + vp.size() + fp.size() + 4;
        s_rc_new++;
    }
}

// The preparation pass (`dotheroes --prepare`, main.cpp; M9.2, comprehensive since M9.2b/c, docs/M92_SHADER_PLAN.md):
// the pipelines to make -- this install's recipes (recorded in play, and the first-session manifest's) and, with the
// player's disc (DOTHEROES_PREPARE_USRDIR) and the pass profiles (DOTHEROES_PIPELINE_PROFILES), one for each shader
// package record by its group's profiles -- and every program the disc holds, each translated by this build to
// SPIR-V (the translation cache) on several threads; then every pipeline made through the pipeline cache on several
// threads, so the driver compiles it now and keeps it, not when the game first draws with it.
struct PrepareResult {
    uint32_t recipes, made, failed, translated, from_cache, threads;
    uint32_t static_recipes, static_made, static_failed;       // the pipelines made from the disc and the profiles
    uint32_t texts, text_failed, spirv_failed;                 // every distinct translation: made, failed
    uint32_t programs_vp, programs_fp, programs_failed;        // the disc's programs translated on their own
    uint32_t pairs, pairs_group, pairs_class, pairs_none;      // package records: profiles by group, class, none
    double ms, ms_translate, ms_pipelines;
    std::string failures;                                      // JSON objects: what did not translate or make
    std::string probe;                                         // M9.2d: the pipeline library probe's figures (JSON)
};

// a pass profile (tools/pipeline_profiles.py): a normalised pipeline state, the alpha test, the shadow sampler template
struct Profile { PipeState s; uint32_t alpha_test, alpha_func; rsx_fp_shadow_desc shadow[16]; };
struct Profiles { std::map<uint32_t, std::vector<Profile>> group, keyc, cls; uint32_t n = 0; };   // keyc: M9.2g

// a group's class for groups no recording reached: scene materials by the top four bits, the rest by those and the
// second byte (tools/pipeline_profiles.py's group_class())
uint32_t group_class(uint32_t g)
{
    const uint32_t top = g >> 28;
    return top >= 2 ? top << 8 : (top << 8 | (g >> 8 & 0xFFu));
}

// M9.2g: a record's class by what its key says of the pass (the decoded key: docs/M92_SHADER_PLAN.md section 2h) --
// a shadow caster (the lighting field 0xE80, 0xF00, 0xF01), the depth-of-field output (K61: the HDR scene) or
// neither -- and of its lighting (per-pixel, K0; unlit, 0xFFF); K60, the preferred variant, ignored
// (tools/pipeline_profiles.py's key_class())
uint32_t key_class(uint32_t g, uint32_t id)
{
    const uint64_t k = ((uint64_t)g << 32 | id) & ~(1ull << 60);
    const uint32_t L = (uint32_t)(k >> 24) & 0xFFFu;
    const uint32_t pass = L == 0xE80u || L == 0xF00u || L == 0xF01u ? 1u : (k >> 61 & 1) ? 2u : 0u;
    return 0x100u | pass | (uint32_t)(k & 1) << 4 | (L == 0xFFFu ? 1u : 0u) << 5;
}

bool unhex(const std::string& h, void* out, size_t n)
{
    if (h.size() != n * 2) return false;
    uint8_t* o = (uint8_t*)out;
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        if (sscanf(h.c_str() + 2 * i, "%2x", &v) != 1) return false;
        o[i] = (uint8_t)v;
    }
    return true;
}

Profiles profiles_read(const char* path)
{
    Profiles pf;
    FILE* f = path && *path ? fopen(path, "r") : nullptr;
    if (!f) return pf;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        char kind = 0, id[16], st[300], sh[160];
        unsigned at = 0, af = 0, seen = 0;
        if (line[0] == '#' || sscanf(line, "%c %15s %299s %u %u %159s %u", &kind, id, st, &at, &af, sh, &seen) != 7)
            continue;
        Profile p = {};
        if (!unhex(st, &p.s, sizeof p.s) || !unhex(sh, p.shadow, sizeof p.shadow) || p.s.kind != kPipeAsp) continue;
        p.alpha_test = at; p.alpha_func = af;
        const uint32_t key = (uint32_t)strtoul(id, nullptr, 16);
        if (kind == 'g') pf.group[key].push_back(p);
        else if (kind == 'k') pf.keyc[key].push_back(p);   // M9.2g
        else if (kind == 'c') pf.cls[key].push_back(p);
        else continue;
        pf.n++;
    }
    fclose(f);
    return pf;
}

// M9.2c: a recipe for each package record and each profile of its group (else its group's class): its programs
// from the disc, its translation's parameters from them (the vertex layout from the program's analysis, the
// fragment control word from its header, a shadow sampler where the profile has one and the program samples that
// unit), its render state from the profile. What the draws would key it by decides duplicates.
std::vector<Recipe> static_recipes(const sd::Inventory& inv, const Profiles& pf, std::unordered_set<uint64_t>& seen,
                                   PrepareResult& out)
{
    std::vector<Recipe> rs;
    for (const sd::Pair& pr : inv.pairs) {
        const sd::Program& vp = inv.programs[pr.vp];
        const sd::Program& fp = inv.programs[pr.fp];
        out.pairs++;
        const std::vector<Profile>* ps = nullptr;
        auto g = pf.group.find(pr.group);
        if (g != pf.group.end()) { ps = &g->second; out.pairs_group++; }
        else if (auto k = pf.keyc.find(key_class(pr.group, pr.id)); k != pf.keyc.end()) {   // M9.2g
            ps = &k->second; out.pairs_class++;
        } else {
            auto c = pf.cls.find(group_class(pr.group));
            if (c != pf.cls.end()) { ps = &c->second; out.pairs_class++; }
        }
        if (!ps || !vp.ok || !fp.ok || !vp.inputs_exact) { out.pairs_none++; continue; }
        rsx_vertex_layout_plan layout;
        rsx_vertex_layout_plan_init(&layout, vp.inputs);
        for (const Profile& p : *ps) {
            Recipe r = {};
            r.s = p.s;
            r.s.kind = kPipeAsp; r.s.stride = layout.stride; r.s.count = layout.count; r.s.nconst = fp.consts;
            recipe_host_depth(r.s);
            r.f.fp_ctrl = fp.fp_ctrl; r.f.layout_mask = layout.mask;
            r.f.alpha_test = p.alpha_test; r.f.alpha_func = p.alpha_func;
            for (uint32_t u = 0; u < 16; u++)
                if ((fp.units >> u & 1) && p.shadow[u].enabled) { r.f.shadow[u] = p.shadow[u]; r.f.shadow_mask |= 1u << u; }
            r.f.wpos[0] = r.f.wpos[1] = 1;
            r.f.has_shadow = r.f.has_gamma = r.f.has_expand = r.f.has_unnorm = 1;
            r.vp = vp.code; r.fp = fp.code;
            r.key = recipe_key(r);
            if (seen.insert(r.key).second) rs.push_back(std::move(r));
        }
    }
    return rs;
}

void json_escape_into(std::string& j, const char* s, size_t max)
{
    for (size_t i = 0; s[i] && i < max; i++) {
        const char c = s[i];
        if (c == '"' || c == '\\') { j += '\\'; j += c; }
        else if ((unsigned char)c >= 0x20) j += c;
        else j += ' ';
    }
}

// A thread pool over [0, n): fn(i) on `threads` threads; tick() after each on the calling thread's progress
template <class Fn> void parallel_for(uint32_t n, uint32_t threads, Fn fn, std::atomic<uint32_t>& done)
{
    std::atomic<uint32_t> next{0};
    auto work = [&] { for (uint32_t i; (i = next++) < n;) { fn(i); done++; } };
    std::vector<std::thread> ts;
    for (uint32_t t = 1; t < threads; t++) ts.emplace_back(work);
    work();
    for (std::thread& t : ts) t.join();
}

// ---- M9.2d: graphics pipeline libraries measured (docs/M92_SHADER_PLAN.md) ------------------------------------
// DOTHEROES_GPL_PROBE=full|gpl with PS3RECOMP_VK_GPL_PROBE=1 (the device made with the libraries), in a preparation
// pass, on one thread, no pipeline cache (the driver's own pointed at an empty folder by the caller): for the first
// DOTHEROES_GPL_PROBE_N recipes, "full" makes each pipeline whole; "gpl" makes its four parts as libraries (vertex
// input, pre-rasterisation with the vertex shader, the fragment shader, fragment output) and links them, fast
// (unoptimised) and optimised. Separate processes, so neither is warmed by the other. Nothing is kept.
extern "C" int rsx_vk_gpl_ok(void);
struct GplProbe { bool gpl = false; std::vector<double> full, vi, pr, fs, fo, link, lto; uint32_t failed = 0; };

VkResult gpl_probe_create(VkGraphicsPipelineCreateInfo& g, void* vctx, VkPipeline* out)
{
    GplProbe& c = *(GplProbe*)vctx;
    *out = VK_NULL_HANDLE;
    auto ms = [](uint64_t a) { return (now_ns() - a) / 1e6; };
    if (!c.gpl) {
        VkPipeline p = VK_NULL_HANDLE;
        const uint64_t t = now_ns();
        const VkResult r = F.vkCreateGraphicsPipelines(D.device, VK_NULL_HANDLE, 1, &g, nullptr, &p);
        if (r != VK_SUCCESS) { c.failed++; return r; }
        c.full.push_back(ms(t));
        F.vkDestroyPipeline(D.device, p, nullptr);
        return VK_SUCCESS;
    }
    auto lib = [&](VkGraphicsPipelineLibraryFlagsEXT what, VkGraphicsPipelineCreateInfo li, std::vector<double>& into) {
        VkGraphicsPipelineLibraryCreateInfoEXT gl = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT };
        gl.flags = what;
        li.pNext = &gl;
        li.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
        li.pDynamicState = g.pDynamicState;
        VkPipeline p = VK_NULL_HANDLE;
        const uint64_t t = now_ns();
        if (F.vkCreateGraphicsPipelines(D.device, VK_NULL_HANDLE, 1, &li, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
        into.push_back(ms(t));
        return p;
    };
    VkGraphicsPipelineCreateInfo l1 = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    l1.pVertexInputState = g.pVertexInputState; l1.pInputAssemblyState = g.pInputAssemblyState;
    VkGraphicsPipelineCreateInfo l2 = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    l2.stageCount = 1; l2.pStages = &g.pStages[0]; l2.pViewportState = g.pViewportState;
    l2.pRasterizationState = g.pRasterizationState; l2.layout = g.layout; l2.renderPass = g.renderPass;
    VkGraphicsPipelineCreateInfo l3 = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    l3.stageCount = 1; l3.pStages = &g.pStages[1]; l3.pDepthStencilState = g.pDepthStencilState;
    l3.pMultisampleState = g.pMultisampleState; l3.layout = g.layout; l3.renderPass = g.renderPass;
    VkGraphicsPipelineCreateInfo l4 = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    l4.pColorBlendState = g.pColorBlendState; l4.pMultisampleState = g.pMultisampleState; l4.renderPass = g.renderPass;
    VkPipeline L[4] = {
        lib(VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, l1, c.vi),
        lib(VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, l2, c.pr),
        lib(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, l3, c.fs),
        lib(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, l4, c.fo) };
    VkResult r = L[0] && L[1] && L[2] && L[3] ? VK_SUCCESS : VK_ERROR_UNKNOWN;
    if (r == VK_SUCCESS) {
        VkPipelineLibraryCreateInfoKHR pl = { VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, nullptr, 4, L };
        for (int lto = 0; lto < 2 && r == VK_SUCCESS; lto++) {
            VkGraphicsPipelineCreateInfo lk = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pl };
            lk.layout = g.layout;
            lk.flags = lto ? VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT : 0;
            VkPipeline p = VK_NULL_HANDLE;
            const uint64_t t = now_ns();
            r = F.vkCreateGraphicsPipelines(D.device, VK_NULL_HANDLE, 1, &lk, nullptr, &p);
            (lto ? c.lto : c.link).push_back(ms(t));
            if (p) F.vkDestroyPipeline(D.device, p, nullptr);
        }
    }
    for (VkPipeline p : L) if (p) F.vkDestroyPipeline(D.device, p, nullptr);
    if (r != VK_SUCCESS) c.failed++;
    return r;
}

// ---- M9.2g: graphics pipeline libraries for the pipelines not made before their first draw ---------------------
// (docs/M92_SHADER_PLAN.md section 2h). Where the runtime enabled them (PS3RECOMP_VK_GPL=1, and the device has the
// libraries, fast linking and extended dynamic state: rsx_vk_gpl_ok), a pipeline neither prepared nor warmed is
// linked from four libraries -- vertex input; pre-rasterisation (the vertex shader); the fragment shader; fragment
// output -- made from make_pipeline's own state, with depth, stencil, cull and winding dynamic: the two shader
// libraries then depend on the programs and the render pass alone and serve every render state those programs are
// drawn with. Libraries are kept in memory by what they are made of, through the pipeline cache (a preparation makes
// the shader libraries of every pipeline it makes with DOTHEROES_GPL_PREPARE=1). The whole pipeline -- the one a
// preparation makes, static state -- is made on a background thread and replaces the linked one at a later draw.
// DOTHEROES_GPL: 0 off; 1 (the default where the runtime enabled them) the pipelines not made before their first draw;
// "link" every pipeline linked and kept (a test of the libraries' rendering: no warm-up, no replacement). Without
// the runtime's libraries nothing here runs: the pipelines are made as before.
extern "C" int rsx_vk_gpl_core_eds(void);
struct GplStat {
    uint64_t n = 0, ns = 0, max_ns = 0;
    void add(uint64_t d) { n++; ns += d; if (d > max_ns) max_ns = d; }
};
struct GplJob { uint64_t key; PipeState s; std::string vs, ps; };
struct GplCtx { uint64_t vh, fh; bool parts_only; };
struct Gpl {
    std::mutex mu;
    std::unordered_map<uint64_t, VkPipeline> part[4];   // vertex input, pre-rasterisation, fragment shader, output
    GplStat made[4], link, whole_made, fallback;
    uint64_t reused[4] = {}, swapped = 0;
    std::deque<GplJob> jobs;
    std::unordered_map<uint64_t, VkPipeline> whole;     // made by the background thread, not yet swapped in
    std::vector<VkPipeline> retired;                    // linked pipelines replaced (command buffers may hold them)
    std::condition_variable cv;
    bool worker = false;
    PFN_vkCmdSetCullModeEXT cull = nullptr;
    PFN_vkCmdSetFrontFaceEXT front = nullptr;
    PFN_vkCmdSetDepthTestEnableEXT dtest = nullptr;
    PFN_vkCmdSetDepthWriteEnableEXT dwrite = nullptr;
    PFN_vkCmdSetDepthCompareOpEXT dcmp = nullptr;
    PFN_vkCmdSetStencilTestEnableEXT stest = nullptr;
    PFN_vkCmdSetStencilOpEXT sop = nullptr;
    PFN_vkCmdSetStencilCompareMask scm = nullptr;
    PFN_vkCmdSetStencilWriteMask swm = nullptr;
};
Gpl& gpl() { static Gpl* g = new Gpl; return *g; }
int s_gpl_mode = 0;

int gpl_mode()
{
    static std::once_flag once;
    std::call_once(once, [] {
        if (!rsx_vk_gpl_ok()) return;
        const char* e = getenv("DOTHEROES_GPL");
        if (e && *e == '0') return;
        Gpl& g = gpl();
        const bool core = rsx_vk_gpl_core_eds() != 0;
        auto ld = [&](const char* name) { return D.get_device_proc(D.device, name); };
        g.cull = (PFN_vkCmdSetCullModeEXT)ld(core ? "vkCmdSetCullMode" : "vkCmdSetCullModeEXT");
        g.front = (PFN_vkCmdSetFrontFaceEXT)ld(core ? "vkCmdSetFrontFace" : "vkCmdSetFrontFaceEXT");
        g.dtest = (PFN_vkCmdSetDepthTestEnableEXT)ld(core ? "vkCmdSetDepthTestEnable" : "vkCmdSetDepthTestEnableEXT");
        g.dwrite = (PFN_vkCmdSetDepthWriteEnableEXT)ld(core ? "vkCmdSetDepthWriteEnable" : "vkCmdSetDepthWriteEnableEXT");
        g.dcmp = (PFN_vkCmdSetDepthCompareOpEXT)ld(core ? "vkCmdSetDepthCompareOp" : "vkCmdSetDepthCompareOpEXT");
        g.stest = (PFN_vkCmdSetStencilTestEnableEXT)ld(core ? "vkCmdSetStencilTestEnable" : "vkCmdSetStencilTestEnableEXT");
        g.sop = (PFN_vkCmdSetStencilOpEXT)ld(core ? "vkCmdSetStencilOp" : "vkCmdSetStencilOpEXT");
        g.scm = (PFN_vkCmdSetStencilCompareMask)ld("vkCmdSetStencilCompareMask");
        g.swm = (PFN_vkCmdSetStencilWriteMask)ld("vkCmdSetStencilWriteMask");
        if (!g.cull || !g.front || !g.dtest || !g.dwrite || !g.dcmp || !g.stest || !g.sop || !g.scm || !g.swm) {
            report_add("render: graphics pipeline libraries not used: the dynamic state functions are missing");
            return;
        }
        s_gpl_mode = e && !strcmp(e, "link") ? 2 : 1;
        report_add(s_gpl_mode == 2 ? "render: graphics pipeline libraries: every pipeline linked (DOTHEROES_GPL=link)"
                                   : "render: graphics pipeline libraries for the pipelines not made before play");
    });
    return s_gpl_mode;
}

// A library, made through the pipeline cache, or found made (kept in memory by the key of what it is made of)
const VkDynamicState kGplDynPre[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS,
                                      VK_DYNAMIC_STATE_CULL_MODE_EXT, VK_DYNAMIC_STATE_FRONT_FACE_EXT };
const VkDynamicState kGplDynFrag[] = { VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                                       VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT,
                                       VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT,
                                       VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT, VK_DYNAMIC_STATE_STENCIL_OP_EXT };
const VkDynamicState kGplDynOut[] = { VK_DYNAMIC_STATE_BLEND_CONSTANTS };
VkPipeline gpl_part(int i, uint64_t key, VkGraphicsPipelineCreateInfo li, VkGraphicsPipelineLibraryFlagsEXT what,
                    const VkDynamicState* ds, uint32_t nds)
{
    Gpl& G = gpl();
    {
        std::lock_guard<std::mutex> lk(G.mu);
        auto it = G.part[i].find(key);
        if (it != G.part[i].end()) { G.reused[i]++; return it->second; }
    }
    VkGraphicsPipelineLibraryCreateInfoEXT gl = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT };
    gl.flags = what;
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = nds; dy.pDynamicStates = ds;
    li.pNext = &gl;
    li.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    li.pDynamicState = nds ? &dy : nullptr;
    VkPipeline p = VK_NULL_HANDLE;
    const uint64_t t = now_ns();
    if (F.vkCreateGraphicsPipelines(D.device, s_pcache, 1, &li, nullptr, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
    const uint64_t dt = now_ns() - t;
    std::lock_guard<std::mutex> lk(G.mu);
    auto ins = G.part[i].emplace(key, p);
    if (!ins.second) { F.vkDestroyPipeline(D.device, p, nullptr); G.reused[i]++; return ins.first->second; }
    G.made[i].add(dt);
    return p;
}

// The two shader libraries, from what they are made of alone: the state their dynamic state covers is set to one
// value (cull, winding; depth and stencil), so the library a preparation makes ahead and the one a pipeline in play
// asks for are the same -- to the in-memory key and to the driver's pipeline cache
VkPipeline gpl_pre(uint64_t vh, VkShaderModule vsm, VkRenderPass rp, VkBool32 clamp)
{
    const uint64_t k[5] = { vh, (uint64_t)rp, clamp, (uint64_t)VK_POLYGON_MODE_FILL, VK_TRUE };
    VkPipelineShaderStageCreateInfo st = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                                           VK_SHADER_STAGE_VERTEX_BIT, vsm, "main", nullptr };
    VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vps.viewportCount = 1; vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo ras = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    ras.polygonMode = VK_POLYGON_MODE_FILL; ras.depthClampEnable = clamp; ras.cullMode = VK_CULL_MODE_NONE;
    ras.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; ras.depthBiasEnable = VK_TRUE; ras.lineWidth = 1.0f;
    VkGraphicsPipelineCreateInfo li = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    li.stageCount = 1; li.pStages = &st; li.pViewportState = &vps; li.pRasterizationState = &ras;
    li.layout = s_pl; li.renderPass = rp;
    return gpl_part(1, fnv64(k, sizeof k), li, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
                    kGplDynPre, 5);
}
VkPipeline gpl_frag(uint64_t fh, VkShaderModule fsm, VkRenderPass rp, bool with_ds)
{
    const uint64_t k[3] = { fh, (uint64_t)rp, with_ds };
    VkPipelineShaderStageCreateInfo st = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                                           VK_SHADER_STAGE_FRAGMENT_BIT, fsm, "main", nullptr };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.minDepthBounds = 0.0f; ds.maxDepthBounds = 1.0f;
    VkGraphicsPipelineCreateInfo li = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    li.stageCount = 1; li.pStages = &st; li.pDepthStencilState = with_ds ? &ds : nullptr; li.pMultisampleState = &ms;
    li.layout = s_pl; li.renderPass = rp;
    return gpl_part(2, fnv64(k, sizeof k), li, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, kGplDynFrag, 8);
}

// make_pipeline's creator: the four libraries (made, or found made) and their fast link; with parts_only (a
// preparation) the two shader libraries only, kept, nothing linked
VkResult gpl_create(VkGraphicsPipelineCreateInfo& g, void* vctx, VkPipeline* out)
{
    Gpl& G = gpl();
    const GplCtx& c = *(const GplCtx*)vctx;
    *out = VK_NULL_HANDLE;
    const uint64_t rp = (uint64_t)g.renderPass;
    const VkPipelineVertexInputStateCreateInfo& vi = *g.pVertexInputState;
    const VkPipelineColorBlendStateCreateInfo& cb = *g.pColorBlendState;
    const uint64_t kvi[3] = { vi.vertexBindingDescriptionCount ? vi.pVertexBindingDescriptions[0].stride : 0u,
                              vi.vertexAttributeDescriptionCount, (uint64_t)g.pInputAssemblyState->topology };
    uint64_t kfo[2 + sizeof(VkPipelineColorBlendAttachmentState) / 8 + 1] = { rp, cb.attachmentCount };
    if (cb.attachmentCount) memcpy(&kfo[2], cb.pAttachments, sizeof(VkPipelineColorBlendAttachmentState));
    VkGraphicsPipelineCreateInfo l1 = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    l1.pVertexInputState = g.pVertexInputState; l1.pInputAssemblyState = g.pInputAssemblyState;
    VkGraphicsPipelineCreateInfo l4 = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    l4.pColorBlendState = g.pColorBlendState; l4.pMultisampleState = g.pMultisampleState; l4.renderPass = g.renderPass;
    const VkPipeline pr = gpl_pre(c.vh, g.pStages[0].module, g.renderPass, g.pRasterizationState->depthClampEnable);
    const VkPipeline fs = gpl_frag(c.fh, g.pStages[1].module, g.renderPass, g.pDepthStencilState != nullptr);
    if (c.parts_only) return pr && fs ? VK_SUCCESS : VK_ERROR_UNKNOWN;
    auto part = [&](int i, const uint64_t* k, size_t n, VkGraphicsPipelineCreateInfo li,
                    VkGraphicsPipelineLibraryFlagsEXT what, const VkDynamicState* ds, uint32_t nds) {
        return gpl_part(i, fnv64(k, n), li, what, ds, nds);
    };
    const uint64_t* kv = kvi;
    const uint64_t* kf = kfo;
    const VkPipeline L[4] = { part(0, kv, sizeof kvi, l1, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT,
                                   nullptr, 0), pr, fs,
                              part(3, kf, sizeof kfo, l4, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT,
                                   kGplDynOut, 1) };
    if (!L[0] || !L[1] || !L[2] || !L[3]) return VK_ERROR_UNKNOWN;
    VkPipelineLibraryCreateInfoKHR pl = { VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, nullptr, 4, L };
    VkGraphicsPipelineCreateInfo lk = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pl };
    lk.layout = g.layout;
    const uint64_t t = now_ns();
    const VkResult r = F.vkCreateGraphicsPipelines(D.device, VK_NULL_HANDLE, 1, &lk, nullptr, out);
    std::lock_guard<std::mutex> lkk(G.mu);
    if (r == VK_SUCCESS) G.link.add(now_ns() - t);
    return r;
}

void gpl_worker()
{
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#endif
    Gpl& G = gpl();
    std::vector<uint32_t> words(262144);
    auto module = [&](const std::string& text, int stage) -> VkShaderModule {
        uint32_t nw = 0;
        char log[64];
        if (rsx_hlsl_to_spirv(text.c_str(), stage, words.data(), (uint32_t)words.size(), &nw, log, sizeof log) || !nw)
            return VK_NULL_HANDLE;
        VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        ci.codeSize = nw * 4u; ci.pCode = words.data();
        VkShaderModule m = VK_NULL_HANDLE;
        F.vkCreateShaderModule(D.device, &ci, nullptr, &m);
        return m;
    };
    for (;;) {
        GplJob j;
        {
            std::unique_lock<std::mutex> lk(G.mu);
            G.cv.wait(lk, [&] { return !G.jobs.empty(); });
            j = std::move(G.jobs.front());
            G.jobs.pop_front();
        }
        VkShaderModule vsm = module(j.vs, RSX_SHADER_STAGE_VERTEX), fsm = module(j.ps, RSX_SHADER_STAGE_FRAGMENT);
        VkPipeline p = VK_NULL_HANDLE;
        const uint64_t t = now_ns();
        if (vsm && fsm && make_pipeline(j.s, vsm, fsm, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
        const uint64_t dt = now_ns() - t;
        if (vsm) F.vkDestroyShaderModule(D.device, vsm, nullptr);
        if (fsm) F.vkDestroyShaderModule(D.device, fsm, nullptr);
        std::lock_guard<std::mutex> lk(G.mu);
        if (p) { G.whole[j.key] = p; G.whole_made.add(dt); }
    }
}

VkResult gpl_make(uint64_t key, const PipeState& s, const std::string& vs, const std::string& ps, VkShaderModule vsm,
                  VkShaderModule fsm, Pipe* P)
{
    Gpl& G = gpl();
    GplCtx c = { fnv64(vs.data(), vs.size()), fnv64(ps.data(), ps.size()), false };
    VkPipeline lp = VK_NULL_HANDLE;
    const uint64_t t0 = now_ns();
    if (make_pipeline(s, vsm, fsm, &lp, gpl_create, &c) == VK_SUCCESS && lp) {
        P->p = lp; P->dyn = 1; P->ds = new PipeState(canon(s));
        if (s_gpl_mode == 1) {
            std::lock_guard<std::mutex> lk(G.mu);
            G.jobs.push_back(GplJob{ key, s, vs, ps });
            if (!G.worker) { G.worker = true; std::thread(gpl_worker).detach(); }
            G.cv.notify_one();
        }
        return VK_SUCCESS;
    }
    {
        std::lock_guard<std::mutex> lk(G.mu);
        G.fallback.add(now_ns() - t0);
    }
    return make_pipeline(s, vsm, fsm, &P->p);   // as without the libraries
}

void gpl_swap(uint64_t key, Pipe& P)
{
    Gpl& G = gpl();
    if (!G.mu.try_lock()) return;   // the background thread holds it: at a later draw
    auto it = G.whole.find(key);
    if (it != G.whole.end()) {
        G.retired.push_back(P.p);
        P.p = it->second; P.dyn = 0;
        G.whole.erase(it);
        G.swapped++;
    }
    G.mu.unlock();
}

// the dynamic state a linked pipeline leaves to the draw: as make_pipeline would have made it static
void gpl_dyn(VkCommandBuffer cb, const PipeState& s)
{
    Gpl& g = gpl();
    static const bool flip = [] { const char* e = getenv("DOTHEROES_ASP_CULL_FLIP"); return e && *e == '1'; }();
    const bool asp = s.kind == kPipeAsp;
    const VkFormat df = (VkFormat)s.df;
    g.cull(cb, !asp || !s.cull ? VK_CULL_MODE_NONE
               : (s.cull_face == 0x0404u || s.cull_face == 0x0408u) ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT);
    VkFrontFace ff = s.front_face == 0x0901u ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (asp && flip) ff = ff == VK_FRONT_FACE_CLOCKWISE ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    g.front(cb, ff);
    const bool dt = df != VK_FORMAT_UNDEFINED && s.depth_test;
    g.dtest(cb, dt ? VK_TRUE : VK_FALSE);
    g.dwrite(cb, dt && s.depth_write ? VK_TRUE : VK_FALSE);
    g.dcmp(cb, gcm_compare(s.depth_func));
    g.stest(cb, df != VK_FORMAT_UNDEFINED && has_stencil(df) && s.stencil_test ? VK_TRUE : VK_FALSE);
    g.sop(cb, VK_STENCIL_FACE_FRONT_AND_BACK, gcm_stencil_op(s.stencil_fail), gcm_stencil_op(s.stencil_zpass),
          gcm_stencil_op(s.stencil_zfail), gcm_compare(s.stencil_func));
    g.scm(cb, VK_STENCIL_FACE_FRONT_AND_BACK, s.stencil_func_mask);
    g.swm(cb, VK_STENCIL_FACE_FRONT_AND_BACK, s.stencil_write_mask);
}

// A pipeline the preparation made comes from the pipeline cache whole, as without the libraries (a few ms: measured,
// section 2h -- a library made cold costs more than that); one it did not make is linked (its libraries made ahead,
// or from the cache, or made now)
bool gpl_use(uint64_t key)
{
    const int m = gpl_mode();
    return m == 2 || (m == 1 && !s_prepared.count(key));
}

// a preparation (DOTHEROES_GPL_PREPARE=1): the two shader libraries of a pipeline it makes, through the pipeline cache
bool gpl_prepare()
{
    static const bool on = [] { const char* e = getenv("DOTHEROES_GPL_PREPARE"); return e && (*e == '1' || !strcmp(e, "all")); }();
    return on && gpl_mode();
}
bool gpl_prepare_all()
{
    static const bool on = [] { const char* e = getenv("DOTHEROES_GPL_PREPARE"); return e && !strcmp(e, "all"); }();
    return on && gpl_mode();
}
void gpl_parts(const PipeState& s, VkShaderModule vsm, VkShaderModule fsm, const std::string& vs, const std::string& ps)
{
    GplCtx c = { fnv64(vs.data(), vs.size()), fnv64(ps.data(), ps.size()), true };
    VkPipeline unused = VK_NULL_HANDLE;
    make_pipeline(s, vsm, fsm, &unused, gpl_create, &c);
}

std::string gpl_report()
{
    Gpl& G = gpl();
    std::lock_guard<std::mutex> lk(G.mu);
    auto ms = [](const GplStat& x) { return x.n ? x.ns / 1e6 / x.n : 0.0; };
    char line[700];
    snprintf(line, sizeof line, "render: graphics pipeline libraries (%s): %llu linked (mean %.3f ms, max %.3f ms); "
             "libraries made: vertex input %llu (%.3f ms max), pre-rasterisation %llu (mean %.2f, max %.1f ms), fragment "
             "shader %llu (mean %.2f, max %.1f ms), output %llu (%.3f ms max); found made: %llu, %llu, %llu, %llu; whole "
             "pipelines made behind %llu (mean %.1f ms), swapped in %llu; failed to link %llu",
             s_gpl_mode == 2 ? "every pipeline" : "pipelines not made before play", (unsigned long long)G.link.n,
             ms(G.link), G.link.max_ns / 1e6, (unsigned long long)G.made[0].n, G.made[0].max_ns / 1e6,
             (unsigned long long)G.made[1].n, ms(G.made[1]), G.made[1].max_ns / 1e6, (unsigned long long)G.made[2].n,
             ms(G.made[2]), G.made[2].max_ns / 1e6, (unsigned long long)G.made[3].n, G.made[3].max_ns / 1e6,
             (unsigned long long)G.reused[0], (unsigned long long)G.reused[1], (unsigned long long)G.reused[2],
             (unsigned long long)G.reused[3], (unsigned long long)G.whole_made.n, ms(G.whole_made),
             (unsigned long long)G.swapped, (unsigned long long)G.fallback.n);
    return line;
}

std::string gpl_stats(const char* name, std::vector<double> v)
{
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (double x : v) sum += x;
    auto at = [&](double q) { return v.empty() ? 0.0 : v[(size_t)(q * (v.size() - 1) + 0.5)]; };
    char b[200];
    snprintf(b, sizeof b, "\"%s\":{\"n\":%zu,\"mean\":%.3f,\"median\":%.3f,\"p95\":%.3f,\"max\":%.3f}", name, v.size(),
             v.empty() ? 0.0 : sum / v.size(), at(0.5), at(0.95), v.empty() ? 0.0 : v.back());
    return b;
}

uint32_t prepare_threads()
{
    const char* e = getenv("DOTHEROES_PREPARE_THREADS");
    uint32_t n = e && *e ? (uint32_t)atoi(e) : 0;
    if (!n) {
        const uint32_t hw = std::thread::hardware_concurrency();
        n = hw > 1 ? hw - 1 : 1;   // the game is not running beside it (the launcher waits): all but one
    }
    return n < 1 ? 1 : n > 32 ? 32 : n;
}

PrepareResult prepare_run(void (*progress)(uint32_t done, uint32_t total, void* ctx), void* ctx)
{
    PrepareResult out = {};
    const uint64_t t0 = now_ns();
    out.threads = prepare_threads();
    // what to make: the recipes, then (with the disc and the profiles) the package's records
    std::vector<Recipe> rs;
    std::unordered_set<uint64_t> seen;
    {
        const std::string path = recipes_path();
        long end = 0;
        if (!path.empty())
            for (Recipe& r : recipes_read(path, &end)) {
                r.key = recipe_key(r);
                if (seen.insert(r.key).second) rs.push_back(std::move(r));
            }
    }
    out.recipes = (uint32_t)rs.size();
    const char* usr = getenv("DOTHEROES_PREPARE_USRDIR");
    sd::Inventory inv;
    const bool disc = usr && *usr && sd::discover(usr, inv);
    if (disc) {
        const Profiles pf = profiles_read(getenv("DOTHEROES_PIPELINE_PROFILES"));
        std::vector<Recipe> st = static_recipes(inv, pf, seen, out);
        out.static_recipes = (uint32_t)st.size();
        for (Recipe& r : st) rs.push_back(std::move(r));
    }
    // the translations: each recipe's two texts, and every program on the disc on its own
    struct Text { int stage; std::string text; std::string what; };
    std::vector<Text> texts;
    std::unordered_map<std::string, uint32_t> text_at;
    auto add_text = [&](int stage, std::string&& t, const std::string& what) -> uint32_t {
        std::string key(1, (char)('0' + stage));
        key += t;
        auto it = text_at.find(key);
        if (it != text_at.end()) return it->second;
        const uint32_t i = (uint32_t)texts.size();
        texts.push_back({ stage, std::move(t), what });
        text_at.emplace(std::move(key), i);
        return i;
    };
    std::vector<std::pair<uint32_t, uint32_t>> rtexts(rs.size(), { ~0u, ~0u });
    std::string& fails = out.failures;
    auto fail_json = [&](const char* what, const std::string& who, const char* why) {
        if (fails.size() > 6000) return;
        if (!fails.empty()) fails += ",";
        fails += "{\"what\":\"";
        json_escape_into(fails, what, 40);
        fails += "\",\"which\":\"";
        json_escape_into(fails, who.c_str(), 120);
        fails += "\",\"why\":\"";
        json_escape_into(fails, why, 200);
        fails += "\"}";
    };
    for (size_t i = 0; i < rs.size(); i++) {
        const Recipe& r = rs[i];
        const ProgParams pp = prog_params(r.f, r.vp, r.fp);
        std::string vs, ps;
        uint32_t nconst = 0;
        char who[64];
        snprintf(who, sizeof who, "%s pipeline %016llx", i < out.recipes ? "recorded" : "package",
                 (unsigned long long)r.key);
        if (!programs_text(pp, vs, ps, &nconst)) { out.text_failed++; fail_json("translate", who, "the translator"); continue; }
        rtexts[i] = { add_text(RSX_SHADER_STAGE_VERTEX, std::move(vs), who), add_text(RSX_SHADER_STAGE_FRAGMENT, std::move(ps), who) };
    }
    if (disc)
        for (const sd::Program& p : inv.programs) {
            char who[160];
            snprintf(who, sizeof who, "%s %s %u%s%s", sd::source_name(p.source), p.stage ? "fragment" : "vertex", p.index,
                     p.name.empty() ? "" : " ", p.name.c_str());
            if (!p.ok) { out.programs_failed++; fail_json("read", who, "its microcode's end was not found"); continue; }
            ProgFixed f = {};
            f.wpos[0] = f.wpos[1] = 1;
            f.has_shadow = f.has_gamma = f.has_expand = f.has_unnorm = 1;
            if (p.stage == 0) {
                rsx_vertex_layout_plan layout;
                rsx_vertex_layout_plan_init(&layout, p.inputs);
                f.layout_mask = layout.mask;
                const ProgParams pp = prog_params(f, p.code, std::string());
                std::string vs;
                if (!vp_text(pp, vs)) { out.programs_failed++; fail_json("translate", who, "the vertex translator"); continue; }
                add_text(RSX_SHADER_STAGE_VERTEX, std::move(vs), who);
                out.programs_vp++;
            } else {
                f.fp_ctrl = p.fp_ctrl; f.cube_mask = p.sampler_cube; f.vol_mask = p.sampler_3d;
                const ProgParams pp = prog_params(f, std::string(), p.code);
                std::string ps;
                uint32_t nconst = 0;
                if (!fp_text(pp, ps, &nconst)) { out.programs_failed++; fail_json("translate", who, "the fragment translator"); continue; }
                add_text(RSX_SHADER_STAGE_FRAGMENT, std::move(ps), who);
                out.programs_fp++;
                // M9.2g: the engine's programs also with the alpha test its blend presets use (alpha > 0, alpha >= 0.5:
                // the table at 0x00E18650; docs/M92_SHADER_PLAN.md section 2h) -- the translation a material with one
                // of those presets draws with. PPFX's programs draw with the alpha test off.
                if (p.source != sd::kEbootCg)
                    for (uint32_t af : { 0x204u, 0x206u }) {
                        ProgFixed fa = f;
                        fa.alpha_test = 1; fa.alpha_func = af;
                        std::string pa;
                        uint32_t na = 0;
                        if (fp_text(prog_params(fa, std::string(), p.code), pa, &na))
                            add_text(RSX_SHADER_STAGE_FRAGMENT, std::move(pa), who);
                    }
            }
        }
    out.texts = (uint32_t)texts.size();
    const uint32_t total = out.texts + (uint32_t)rs.size();
    std::atomic<uint32_t> done{0};
    std::atomic<bool> busy{true};
    std::thread reporter([&] {   // the progress, from one thread
        uint32_t last = ~0u;
        while (busy) {
            const uint32_t d = done.load();
            if (d != last && progress) progress(d, total, ctx);
            last = d;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });
    // SPIR-V for every distinct text, on several threads (the translation cache's own lock only around its map)
    RsxSpirvCacheStats c0 = {}, c1 = {};
    rsx_hlsl_to_spirv_cache_stats(&c0);
    std::vector<uint8_t> text_ok(texts.size(), 0);
    std::mutex fail_mu;
    const uint64_t t1 = now_ns();
    parallel_for((uint32_t)texts.size(), out.threads, [&](uint32_t i) {
        thread_local std::vector<uint32_t> words(262144);
        uint32_t n = 0;
        char log[512] = "";
        const int bad = rsx_hlsl_to_spirv(texts[i].text.c_str(), texts[i].stage, words.data(), (uint32_t)words.size(),
                                          &n, log, sizeof log);
        text_ok[i] = !bad && n;
        if (!text_ok[i]) {
            std::lock_guard<std::mutex> lk(fail_mu);
            out.spirv_failed++;
            fail_json("spirv", texts[i].what, log);
        }
    }, done);
    rsx_hlsl_to_spirv_cache_stats(&c1);
    out.translated = c1.translations - c0.translations;
    out.from_cache = (c1.disk_hits - c0.disk_hits) + (c1.memory_hits - c0.memory_hits);
    out.ms_translate = (now_ns() - t1) / 1e6;
    // M9.2d: the graphics pipeline library probe, instead of making the pipelines (DOTHEROES_GPL_PROBE)
    if (const char* probe = getenv("DOTHEROES_GPL_PROBE")) {
        GplProbe g;
        g.gpl = !strcmp(probe, "gpl");
        const char* ne = getenv("DOTHEROES_GPL_PROBE_N");
        const uint32_t n = std::min<uint32_t>((uint32_t)rs.size(), ne && *ne ? (uint32_t)atoi(ne) : 300u);
        depth_clamp(0);
        if (g.gpl && !rsx_vk_gpl_ok()) {
            out.probe = "{\"mode\":\"gpl\",\"error\":\"the device has no graphics pipeline libraries\"}";
        } else {
            std::vector<uint32_t> words(262144);
            for (uint32_t i = 0; i < n; i++) {
                auto module = [&](uint32_t ti) -> VkShaderModule {
                    uint32_t nw = 0;
                    char log[64];
                    if (ti == ~0u || !text_ok[ti] || rsx_hlsl_to_spirv(texts[ti].text.c_str(), texts[ti].stage, words.data(),
                                                                        (uint32_t)words.size(), &nw, log, sizeof log) || !nw)
                        return VK_NULL_HANDLE;
                    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
                    ci.codeSize = nw * 4u; ci.pCode = words.data();
                    VkShaderModule m = VK_NULL_HANDLE;
                    F.vkCreateShaderModule(D.device, &ci, nullptr, &m);
                    return m;
                };
                VkShaderModule vsm = module(rtexts[i].first), fsm = module(rtexts[i].second);
                VkPipeline unused = VK_NULL_HANDLE;
                if (vsm && fsm) make_pipeline(rs[i].s, vsm, fsm, &unused, gpl_probe_create, &g);
                if (vsm) F.vkDestroyShaderModule(D.device, vsm, nullptr);
                if (fsm) F.vkDestroyShaderModule(D.device, fsm, nullptr);
            }
            out.probe = std::string("{\"mode\":\"") + (g.gpl ? "gpl" : "full") + "\"," + gpl_stats("full", g.full) + "," +
                        gpl_stats("vertex_input", g.vi) + "," + gpl_stats("pre_raster", g.pr) + "," +
                        gpl_stats("fragment_shader", g.fs) + "," + gpl_stats("fragment_output", g.fo) + "," +
                        gpl_stats("link", g.link) + "," + gpl_stats("link_optimised", g.lto) + ",\"failed\":" +
                        std::to_string(g.failed) + "}";
        }
        busy = false;
        reporter.join();
        out.ms = (now_ns() - t0) / 1e6;
        return out;
    }
    // the pipelines, on several threads: what they share made first, on this one (render passes, switches read once)
    depth_clamp(0);
    for (const Recipe& r : rs) {
        if (r.s.kind == kPipeAsp) render_pass2((VkFormat)r.s.rt, (VkFormat)r.s.df);
        else render_pass((VkFormat)r.s.rt);
    }
    std::atomic<uint32_t> made{0}, failed{0}, smade{0}, sfailed{0};
    std::vector<uint8_t> made_at(rs.size(), 0);
    const uint64_t t2 = now_ns();
    parallel_for((uint32_t)rs.size(), out.threads, [&](uint32_t i) {
        const bool from_disc = i >= out.recipes;
        auto module = [&](uint32_t ti) -> VkShaderModule {
            thread_local std::vector<uint32_t> words(262144);
            uint32_t n = 0;
            char log[64];
            if (ti == ~0u || !text_ok[ti] ||
                rsx_hlsl_to_spirv(texts[ti].text.c_str(), texts[ti].stage, words.data(), (uint32_t)words.size(), &n,
                                  log, sizeof log) || !n)
                return VK_NULL_HANDLE;
            VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
            ci.codeSize = n * 4u; ci.pCode = words.data();
            VkShaderModule m = VK_NULL_HANDLE;
            F.vkCreateShaderModule(D.device, &ci, nullptr, &m);
            return m;
        };
        VkShaderModule vsm = module(rtexts[i].first), fsm = module(rtexts[i].second);
        VkPipeline pl = VK_NULL_HANDLE;
        const VkResult res = vsm && fsm ? make_pipeline(rs[i].s, vsm, fsm, &pl) : VK_ERROR_UNKNOWN;
        if (res == VK_SUCCESS && pl) {
            (from_disc ? smade : made)++; made_at[i] = 1;
            if (gpl_prepare()) gpl_parts(rs[i].s, vsm, fsm, texts[rtexts[i].first].text, texts[rtexts[i].second].text);
        } else {
            (from_disc ? sfailed : failed)++;
            if (vsm && fsm) {
                char who[64], why[64];
                snprintf(who, sizeof who, "pipeline %016llx", (unsigned long long)rs[i].key);
                snprintf(why, sizeof why, "vkCreateGraphicsPipelines %d", (int)res);
                std::lock_guard<std::mutex> lk(fail_mu);
                fail_json("pipeline", who, why);
            }
        }
        if (pl) F.vkDestroyPipeline(D.device, pl, nullptr);
        if (vsm) F.vkDestroyShaderModule(D.device, vsm, nullptr);
        if (fsm) F.vkDestroyShaderModule(D.device, fsm, nullptr);
    }, done);
    out.ms_pipelines = (now_ns() - t2) / 1e6;
    // M9.2g: DOTHEROES_GPL_PREPARE=all -- the two shader libraries of every translation above, for every render pass
    // the recipes draw into: the engine's programs (the package's, SAS, the EBOOT's CGB) into its passes, PPFX's (the
    // EBOOT's Cg programs) into PPFX's. A pipeline met in play whose programs are on the disc is then a link.
    if (gpl_prepare_all()) {
        std::vector<uint8_t> tk(texts.size(), 0);   // 1 the engine's, 2 PPFX's
        std::set<std::pair<VkRenderPass, VkBool32>> vs_rp[2];
        std::set<VkRenderPass> fs_rp[2];
        for (size_t i = 0; i < rs.size(); i++) {
            const bool asp = rs[i].s.kind == kPipeAsp;
            const int k = asp ? 0 : 1;
            if (rtexts[i].first != ~0u) tk[rtexts[i].first] |= (uint8_t)(1 << k);
            if (rtexts[i].second != ~0u) tk[rtexts[i].second] |= (uint8_t)(1 << k);
            const VkRenderPass rp = asp ? render_pass2((VkFormat)rs[i].s.rt, (VkFormat)rs[i].s.df)
                                        : render_pass((VkFormat)rs[i].s.rt);
            vs_rp[k].insert({ rp, depth_clamp(canon(rs[i].s).zminmax) });
            fs_rp[k].insert(rp);
        }
        for (size_t i = 0; i < texts.size(); i++)
            if (!tk[i]) tk[i] = texts[i].what.compare(0, 9, "eboot_cg ") == 0 ? 2 : 1;
        std::atomic<uint32_t> libs{0}, lfail{0}, ldone{0};
        const uint64_t t3 = now_ns();
        parallel_for((uint32_t)texts.size(), out.threads, [&](uint32_t i) {
            if (!text_ok[i]) return;
            thread_local std::vector<uint32_t> words(262144);
            uint32_t n = 0;
            char log[64];
            if (rsx_hlsl_to_spirv(texts[i].text.c_str(), texts[i].stage, words.data(), (uint32_t)words.size(), &n, log,
                                  sizeof log) || !n)
                return;
            VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
            ci.codeSize = n * 4u; ci.pCode = words.data();
            VkShaderModule m = VK_NULL_HANDLE;
            if (F.vkCreateShaderModule(D.device, &ci, nullptr, &m) != VK_SUCCESS) return;
            const uint64_t h = fnv64(texts[i].text.data(), texts[i].text.size());
            for (int k = 0; k < 2; k++) {
                if (!(tk[i] >> k & 1)) continue;
                if (texts[i].stage == RSX_SHADER_STAGE_VERTEX) {
                    for (const auto& p : vs_rp[k]) (gpl_pre(h, m, p.first, p.second) ? libs : lfail)++;
                } else {
                    for (VkRenderPass rp : fs_rp[k]) (gpl_frag(h, m, rp, k == 0) ? libs : lfail)++;
                }
            }
            F.vkDestroyShaderModule(D.device, m, nullptr);
        }, ldone);
        char line[200];
        snprintf(line, sizeof line, "render: graphics pipeline libraries for every program: %u made, %u failed, %.1f s "
                 "(render passes: the engine's %zu, PPFX's %zu)", libs.load(), lfail.load(), (now_ns() - t3) / 1e9,
                 fs_rp[0].size(), fs_rp[1].size());
        report_add(line);
        fprintf(stderr, "%s\n", line);
    }
    busy = false;
    reporter.join();
    if (progress) progress(done.load(), total, ctx);
    out.made = made; out.failed = failed; out.static_made = smade; out.static_failed = sfailed;
    out.ms = (now_ns() - t0) / 1e6;
    pcache_save();
    // M9.2c/d: the keys of every pipeline made, beside the pipeline cache (prepared-keys.bin: "PKY1", a count, the
    // keys): what a draw's pipeline is checked against -- prepared, or met for the first time in play
    const std::string dir = cache_dir();
    if (!dir.empty()) {
        std::vector<uint64_t> keys;
        for (size_t i = 0; i < rs.size(); i++) if (made_at[i]) keys.push_back(rs[i].key);
        std::sort(keys.begin(), keys.end());
        const std::string path = dir + "/prepared-keys.bin", tmp = path + ".part";
        FILE* f = fopen(tmp.c_str(), "wb");
        const uint32_t head[2] = { 0x31594B50u, (uint32_t)keys.size() };
        bool ok = f && fwrite(head, sizeof head, 1, f) == 1 &&
                  (keys.empty() || fwrite(keys.data(), 8, keys.size(), f) == keys.size());
        if (f) ok = fclose(f) == 0 && ok;
#ifdef _WIN32
        if (ok) remove(path.c_str());
#endif
        if (!ok || rename(tmp.c_str(), path.c_str()) != 0) remove(tmp.c_str());
        // M9.2d: the recipes made, as recipes (their keys as the draws make them), for the game's warm-up: the
        // player's own programs, kept in their shader folder (prepared-recipes.bin)
        const std::string rpath = dir + "/prepared-recipes.bin", rtmp = rpath + ".part";
        FILE* rf = fopen(rtmp.c_str(), "wb");
        bool rok = rf != nullptr;
        for (size_t i = 0; rok && i < rs.size(); i++) {
            if (!made_at[i]) continue;
            const Recipe& r = rs[i];
            RecipeHead h = { kRecipeMagic, kRecipeFormat, r.key, r.s, r.f, (uint32_t)r.vp.size(), (uint32_t)r.fp.size() };
            const uint32_t sum = recipe_sum(h, r.vp, r.fp);
            rok = fwrite(&h, sizeof h, 1, rf) == 1 && fwrite(r.vp.data(), 1, r.vp.size(), rf) == r.vp.size() &&
                  fwrite(r.fp.data(), 1, r.fp.size(), rf) == r.fp.size() && fwrite(&sum, 4, 1, rf) == 1;
        }
        if (rf) rok = fclose(rf) == 0 && rok;
#ifdef _WIN32
        if (rok) remove(rpath.c_str());
#endif
        if (!rok || rename(rtmp.c_str(), rpath.c_str()) != 0) remove(rtmp.c_str());
    }
    return out;
}

// ---- M9.2d: the warm-up -------------------------------------------------------------------------------------
// In the game (not a preparation), when the pipeline cache is valid here: the pipelines the last preparation
// made (prepared-recipes.bin), and those met in play before it had not made (the recipes), created again on
// low-priority threads from that cache during start-up and the title, so a draw finds its pipeline made
// (warm_take) instead of building it as it is first drawn. The same
// pipelines, the same keys; nothing is drawn differently, and a pipeline not yet warmed is built as before.
// DOTHEROES_WARM=0: off; DOTHEROES_WARM_THREADS (2).
bool s_no_warm = false;   // a preparation's process
std::mutex s_warm_mu;
std::unordered_map<uint64_t, Pipe> s_warm;
std::atomic<uint32_t> s_warm_total{0}, s_warm_made{0}, s_warm_failed{0}, s_warm_left{0};
std::atomic<uint64_t> s_warm_t0{0}, s_warm_t1{0};
uint32_t s_met_before = 0;   // of the warm-up's: met in play before, not prepared (set before its threads start)

bool warm_take(uint64_t key, Pipe* out)
{
    if (!s_warm_total.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lk(s_warm_mu);
    auto it = s_warm.find(key);
    if (it == s_warm.end()) return false;
    *out = it->second;
    s_warm.erase(it);
    stats().n_pipe_warm++;
    stats().n_pipelines++;
    return true;
}

void warm_start(const std::string& dir)
{
    const char* e = getenv("DOTHEROES_WARM");
    if (s_no_warm || (e && *e == '0') || getenv("DOTHEROES_PPFX_HOT") || getenv("DOTHEROES_ASP_DESCRIBE") || gpl_mode() == 2) return;
    long end = 0;
    auto rs = std::make_shared<std::vector<Recipe>>(recipes_read(dir + "/prepared-recipes.bin", &end));
    // M9.2f: and the pipelines met in play before that the preparation had not made (recorded in the recipes as
    // they were built; their pipelines in the cache since that session ended) -- known now, so made with the rest
    const std::string rp = recipes_path();
    if (!rp.empty())
        for (Recipe& r : recipes_read(rp, &end)) {
            r.key = recipe_key(r);
            if (s_prepared.insert(r.key).second) { rs->push_back(std::move(r)); s_met_before++; }
        }
    if (rs->empty()) return;
    const char* te = getenv("DOTHEROES_WARM_THREADS");
    const uint32_t n = te && *te ? (uint32_t)atoi(te) : 2u;
    depth_clamp(0);   // its switch read here, before any other thread reads it
    s_warm_total = (uint32_t)rs->size();
    s_warm_left = n < 1 ? 1 : n;
    s_warm_t0 = now_ns();
    for (uint32_t t = 0; t < (n < 1 ? 1 : n); t++)
        std::thread([rs, t, n] {
#ifdef _WIN32
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#endif
            thread_local std::vector<uint32_t> words(262144);
            auto module = [&](const std::string& text, int stage) -> VkShaderModule {
                uint32_t nw = 0;
                char log[64];
                if (rsx_hlsl_to_spirv(text.c_str(), stage, words.data(), (uint32_t)words.size(), &nw, log, sizeof log) || !nw)
                    return VK_NULL_HANDLE;
                VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
                ci.codeSize = nw * 4u; ci.pCode = words.data();
                VkShaderModule m = VK_NULL_HANDLE;
                F.vkCreateShaderModule(D.device, &ci, nullptr, &m);
                return m;
            };
            for (size_t i = t; i < rs->size(); i += (n < 1 ? 1 : n)) {
                const Recipe& r = (*rs)[i];
                const ProgParams pp = prog_params(r.f, r.vp, r.fp);
                std::string vs, ps;
                uint32_t nconst = 0;
                VkPipeline pl = VK_NULL_HANDLE;
                if (programs_text(pp, vs, ps, &nconst)) {
                    VkShaderModule vsm = module(vs, RSX_SHADER_STAGE_VERTEX), fsm = module(ps, RSX_SHADER_STAGE_FRAGMENT);
                    if (vsm && fsm && make_pipeline(r.s, vsm, fsm, &pl) != VK_SUCCESS) pl = VK_NULL_HANDLE;
                    if (vsm) F.vkDestroyShaderModule(D.device, vsm, nullptr);
                    if (fsm) F.vkDestroyShaderModule(D.device, fsm, nullptr);
                }
                if (!pl) { s_warm_failed++; continue; }
                std::lock_guard<std::mutex> lk(s_warm_mu);
                if (!s_warm.count(r.key)) { s_warm[r.key] = { pl, nconst }; s_warm_made++; }
                else F.vkDestroyPipeline(D.device, pl, nullptr);
            }
            if (--s_warm_left == 0) {   // the SPIR-V it read not kept resident: its files stay
                s_warm_t1 = now_ns();
                rsx_hlsl_to_spirv_cache_drop_memory();
            }
        }).detach();
}

// ---- a record's inputs ---------------------------------------------------------------------

// The vertex fetch reads guest memory through this: the record's snapshot.
const uint8_t* snap_ptr(void* user, uint32_t location, uint32_t offset, uint32_t n)
{
    const Rec* r = (const Rec*)user;
    for (uint32_t k = 0; k < r->nvr; k++) {
        const VtxRange& v = r->vr[k];
        if (v.location == location && offset >= v.offset && (uint64_t)offset + n <= (uint64_t)v.offset + v.bytes)
            return &r->vdata[v.at + (offset - v.offset)];
    }
    return nullptr;
}

// The toolkit's vertex fetch plan, from the record's vertex inputs (what
// rsx_vertex_fetch_plan_init fills from a register file).
void fetch_plan(rsx_vertex_fetch_plan* plan, const Rec* r, const rsx_vertex_layout_plan& layout)
{
    memset(plan, 0, sizeof *plan);
    plan->layout = layout;
    plan->base_offset = r->st.vdata.base_offset;
    plan->divider_mask = r->st.vdata.divider_op;
    plan->guest_ptr = snap_ptr;
    plan->guest_user = (void*)r;
    for (uint32_t a = 0; a < RSX_DSP_NUM_VERTEX_ATTR; a++) {
        const VertexInput& in = r->st.vin[a];
        rsx_vertex_fetch_attr& f = plan->attr[a];
        f.desc.type = in.type & 7u; f.desc.size = in.size; f.desc.stride = in.stride;
        f.desc.frequency = in.frequency; f.desc.offset = in.offset & 0x7FFFFFFFu; f.desc.location = in.location;
        f.elem_size = rsx_vertex_attrib_size(f.desc.type, f.desc.size);
        f.stride = f.desc.stride ? f.desc.stride : f.elem_size;
        memcpy(f.default_value, r->st.vdata.current[a], 16);
        if (a == 3 && f.default_value[0] == 0.0f && f.default_value[1] == 0.0f && f.default_value[2] == 0.0f &&
            f.default_value[3] == 1.0f)
            f.default_value[0] = f.default_value[1] = f.default_value[2] = 1.0f;
    }
}

// A static texture from the bytes the recorder took (the engine's
// eng_texture_upload, one face), by content.
uint64_t fast_hash(const uint8_t* p, size_t n, uint64_t seed);
// R6 (R5's open item: the water's texture made a new image every frame):
// static textures the sweep drops go into a pool once every batch that may
// have used them has completed (as retired images are destroyed: in the open
// batch's completion, or at once with none in flight), and a texture of the
// same shape takes one from there instead of a new image.
std::multimap<uint64_t, Img*> s_static_pool;   // shape -> images no batch uses
std::vector<Img*> s_static_swept;              // dropped, not yet known unused by the GPU
uint64_t s_static_reused = 0, s_static_pool_destroyed = 0;
uint64_t shape_key(VkFormat f, uint32_t w, uint32_t h, uint32_t lv)
{
    return (uint64_t)f << 48 ^ (uint64_t)w << 32 ^ (uint64_t)h << 16 ^ lv;
}
void static_pool_put(Img* o)
{
    if (s_static_pool.size() >= 128 || o->layers != 1) { destroy_image(o); s_static_pool_destroyed++; return; }   // 2D only
    s_static_pool.emplace(shape_key(o->fmt, o->w, o->h, o->levels), o);
}
Img* static_pool_take(VkFormat f, uint32_t w, uint32_t h, uint32_t lv)
{
    auto it = s_static_pool.find(shape_key(f, w, h, lv));
    if (it == s_static_pool.end()) return nullptr;
    Img* o = it->second;
    s_static_pool.erase(it);
    if (o->fmt != f || o->w != w || o->h != h || o->levels != lv) { destroy_image(o); return nullptr; }
    s_static_reused++;
    return o;
}

Img* static_texture(Batch& b, const Rec* r, uint32_t unit, const Texture& t)
{
    const VtxRange* snap = nullptr;
    for (uint32_t k = 0; k < r->ntex; k++) if (r->tex[k].location == unit) snap = &r->tex[k];
    if (!snap || t.cubemap || t.dimension == 3) return nullptr;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const uint32_t nlv = rsx_texture_mip_chain(t.format, t.width, t.height, t.mipmap, t.pitch, lv);
    if (!nlv || lv[nlv - 1].offset + lv[nlv - 1].tl.face_bytes > snap->bytes) return nullptr;
    uint32_t bpp;
    const VkFormat vf = be_vkformat(texfmt_be(lv[0].tl.fmt), &bpp);
    if (vf == VK_FORMAT_UNDEFINED) return nullptr;
    // a snapshot that holds nothing (a record the flush never took, at the exit drain): no static texture
    if (!(snap->at & kTexShared) && (uint64_t)snap->at + snap->bytes > r->tdata.size()) return nullptr;
    if ((snap->at & kTexShared) && (snap->at & ~kTexShared) >= r->tshared.size()) return nullptr;
    const uint8_t* src = tex_bytes(r, *snap);
    uint64_t h = fast_hash(src, snap->bytes, 0x57A7ull);
    const uint32_t key[] = { t.format, t.width, t.height, nlv, t.pitch };
    h = fnv(key, sizeof key, h);
    auto it = s_static.find(h);
    if (it != s_static.end()) { it->second.frame = r->frame; return it->second.img; }
    Img* o = static_pool_take(vf, t.width, t.height, nlv);
    if (!o) o = make_image(vf, t.width, t.height, nlv, bpp, false);
    if (!o) return nullptr;
    if (compile_log() && (t.format & 0x20u) && nlv > 1) {   // M11.1b: as guest_texture_live's, once a kind and place
        static std::unordered_set<uint64_t> said;
        if (said.insert((uint64_t)t.offset << 32 ^ (uint64_t)t.format << 24 ^ (uint64_t)t.width << 12 ^ t.height).second)
            fprintf(stderr, "[vk-texture] t=%.3f linear-mipmapped %ux%u levels %u format %02X at %u:%08X (recorded)\n",
                    compile_clock(), t.width, t.height, nlv, t.format, t.location, t.offset);
    }
    access(b.cb, o, kCopyDst);
    std::vector<uint8_t> dec;
    for (uint32_t m = 0; m < nlv; m++) {
        const rsx_tex_layout* tl = &lv[m].tl;
        dec.assign((size_t)tl->dst_row_bytes * tl->rows, 0);
        rsx_texture_decode(dec.data(), tl->dst_row_bytes, src + lv[m].offset, lv[m].w, lv[m].h, tl,
                           rsx_texture_argb_is_rgba());
        const VkDeviceSize at = upload(b, dec.data(), dec.size(), 16);
        if (at == ~(VkDeviceSize)0) { destroy_image(o); s_bfull_tex = true; return nullptr; }   // the batch is full (B-006)
        VkBufferImageCopy c = {};
        c.bufferOffset = at; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1 };
        c.imageExtent = { lv[m].w, lv[m].h, 1 };
        F.vkCmdCopyBufferToImage(b.cb, b.up.b, o->img, layout_of(o), 1, &c);
    }
    mark(b, kSectCopy);
    o->written = 1;
    stats().n_static_textures++;
    // those not used for 8 frames go, swept once a frame (R5: a texture the
    // game rewrites each frame, the water's, adds one a frame; retiring 256
    // at once -- all of them, or the unused ones -- held the native thread
    // ~33 ms every 3.4 s: every texture uploaded again, or 200 images freed)
    static uint32_t swept = ~0u;
    if (swept != r->frame) {
        swept = r->frame;
        for (auto jt = s_static.begin(); jt != s_static.end();)
            if (r->frame - jt->second.frame > 8) { s_static_swept.push_back(jt->second.img); jt = s_static.erase(jt); }
            else ++jt;
    }
    s_static[h] = { o, r->frame };
    return o;
}

VkImageView view_of(Img* o, uint32_t crossbar, uint32_t fmt)
{
    const uint64_t k = (uint64_t)crossbar << 32 | fmt;
    auto it = o->views.find(k);
    if (it != o->views.end()) return it->second;
    return o->views[k] = make_view(o->img, o->fmt, o->levels, remap(crossbar, fmt), o->layers);
}

int asp_native();
void asp_compare(Batch& b, const Rec* r, Img* mine, Img* eng, uint32_t off);

// The handoffs of a record: the engine's copies, from their slots into the
// native images of their addresses.
#ifndef DOTHEROES_NATIVE_RELEASE
void apply_handoffs(Batch& b, const Rec* r)
{
    for (uint32_t k = 0; k < r->nneed; k++) {
        const int s = r->walk.hand[k];
        if (s < 0) continue;
        Img* src;
        { std::lock_guard<std::mutex> g(s_slot_lock); src = s_simg[s].im; }
        const Need& n = r->need[k];
        Img*& dst = s_targets[akey(n.location, n.offset)];
        if (!dst || dst->fmt != src->fmt || dst->w < src->w || dst->h < src->h) {
            if (dst) { s_retired.push_back(dst); stats().n_retired++; }
            dst = make_image(src->fmt, src->w, src->h, 1, src->bpp, true);
            if (!dst) continue;
        }
        // R5: asp drew this target natively this frame -- the engine's copy
        // of it is the reference: both read back and compared, once the batch is done
        if (asp_native() && dst->asp_frame == r->frame + 1 && dst->fmt == src->fmt && dst->w == src->w && dst->h == src->h)
            asp_compare(b, r, dst, src, n.offset);
        access(b.cb, src, kCopySrc);
        access(b.cb, dst, kCopyDst);
        VkImageCopy c = {};
        c.srcSubresource = c.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        c.extent = { src->w, src->h, 1 };
        F.vkCmdCopyImage(b.cb, src->img, layout_of(src), dst->img, layout_of(dst), 1, &c);
        mark(b, kSectCopy);
        stats().n_handoff_copies++;
        dst->written = 1;
        b.done.push_back([s] { std::lock_guard<std::mutex> g(s_slot_lock); s_simg[s].busy = false; });
    }
}
#else
void apply_handoffs(Batch&, const Rec*) {}   // the release: no engine, nothing handed over
#endif  // DOTHEROES_NATIVE_RELEASE

// ---- chain variants -----------------------------------------------------------------------
// A frame's chain structure: the sequence of its records' targets (address
// and size) and, as a second level, of their fragment programs' content. Each
// frame's comparisons are counted under its structure and program variant.

struct FrameAcc { uint64_t shape = 1469598103934665603ull, progs = 1469598103934665603ull; uint32_t draws = 0;
                  uint32_t eq = 0, diff = 0, fin = 0, fin_eq = 0; int pending = 0; std::string desc; };
struct VarAcc { std::string desc; uint64_t frames = 0, cmp_frames = 0, eq = 0, diff = 0, fin = 0, fin_eq = 0;
                std::map<uint64_t, uint64_t> progs; };
std::mutex s_var_lock;
std::map<uint32_t, FrameAcc> s_frames;   // open and recent frames
std::map<uint64_t, VarAcc> s_vars;

void frame_note(const Rec* r, uint32_t w, uint32_t h)
{
    std::lock_guard<std::mutex> g(s_var_lock);
    FrameAcc& f = s_frames[r->frame];
    // the final composite alternates between the display buffers: one place
    const uint32_t t[3] = { r->need[0].format == 0x08 ? 0xD15Bu : r->need[0].offset, w, h };
    f.shape = fnv(t, sizeof t, f.shape);
    // programs by structure: the constants PPFX patches each frame are not a variant
    const uint64_t ph = r->fp ? rsx_fp_structural_hash(r->fp->bytes.data(), (uint32_t)r->fp->bytes.size(), 0) : 0;
    f.progs = fnv(&ph, 8, f.progs);
    if (f.draws < 3 || f.desc.size() < 200) {
        char b[48];
        snprintf(b, sizeof b, "%s%ux%u", f.draws ? " " : "", w, h);
        if (f.draws < 64) f.desc += b;
    }
    f.draws++;
}

std::mutex s_inh_lock;
std::set<uint32_t> s_inherited;   // frames the cross-check flagged (bounded: the latest 4096)

bool frame_is_inherited(uint32_t frame)
{
    std::lock_guard<std::mutex> g(s_inh_lock);
    return s_inherited.count(frame) != 0;
}

void frame_result(uint32_t frame, bool equal, bool final_)
{
    std::lock_guard<std::mutex> g(s_var_lock);
    FrameAcc& f = s_frames[frame];
    (equal ? f.eq : f.diff)++;
    if (final_) { f.fin++; if (equal) f.fin_eq++; }
}

void frame_pending(uint32_t frame, int d)
{
    std::lock_guard<std::mutex> g(s_var_lock);
    s_frames[frame].pending += d;
}

// Frames well behind the renderer whose comparisons have all run are
// complete: into their variant's totals.
void frames_close(uint32_t before)
{
    std::lock_guard<std::mutex> g(s_var_lock);
    for (auto it = s_frames.begin(); it != s_frames.end() && it->first + 8 < before;) {
        FrameAcc& f = it->second;
        if (f.pending > 0) { ++it; continue; }
        char key[64];
        snprintf(key, sizeof key, "%u draws", f.draws);
        VarAcc& v = s_vars[f.shape];
        if (v.desc.empty()) v.desc = std::string(key) + ": " + f.desc;
        v.frames++;
        v.progs[f.progs]++;
        if (f.eq + f.diff > f.fin) v.cmp_frames++;
        v.eq += f.eq; v.diff += f.diff; v.fin += f.fin; v.fin_eq += f.fin_eq;
        it = s_frames.erase(it);
    }
}

// ---- comparison ----------------------------------------------------------------------------

std::atomic<int> s_dumped{0};

void dump(const char* side, uint32_t frame, uint64_t seq, uint32_t off, const uint8_t* p, size_t n, uint32_t w,
          uint32_t h, VkFormat f)
{
    char path[700];
    snprintf(path, sizeof path, "%s/f%u_r%llu_%08X_%ux%u_vk%d_%s.bin", s_dump, frame, (unsigned long long)seq, off, w,
             h, (int)f, side);
    FILE* o = fopen(path, "wb");
    if (o) { fwrite(p, 1, n, o); fclose(o); }
}

// The comparisons run on a thread of their own, so the native renderer is
// not held up by them: a job per compared record, queued at its batch's
// completion (both copies are then complete), bounded (the renderer waits
// for room: counted). Readback buffers come from a pool.
struct CmpJob { Buf mine; int ref; VkDeviceSize bytes; uint32_t w, h, bpp, ref_w, ref_h, frame, off; uint64_t seq;
                int final_; int change; VkFormat f; char desc[200]; };
std::mutex s_cmp_lock;
std::condition_variable s_cmp_cv;
std::vector<CmpJob> s_cmp_q;
std::atomic<int> s_cmp_running{0};
const size_t kCmpQ = 512;
std::multimap<VkDeviceSize, Buf> s_rb_pool;   // free readback buffers by size

Buf rb_take(VkDeviceSize bytes)
{
    {
        std::lock_guard<std::mutex> g(s_cmp_lock);
        auto it = s_rb_pool.lower_bound(bytes);
        if (it != s_rb_pool.end() && it->first < bytes * 2) { Buf b = it->second; s_rb_pool.erase(it); return b; }
    }
    Buf b;
    if (!make_buffer(b, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) return Buf();
    return b;
}

void release_ref(int ref)
{
    std::lock_guard<std::mutex> g(s_slot_lock);
    if (ref >= 0 && (size_t)ref < s_sbuf.size()) s_sbuf[ref].busy = false;
}

#ifndef DOTHEROES_NATIVE_RELEASE
void cmp_run(CmpJob& j)
{
    const uint64_t t0 = now_ns();
    Stats& st = stats();
    st.cmp_records++;
    if (j.final_) st.cmp_finals++;
    Buf eng;
    { std::lock_guard<std::mutex> g(s_slot_lock); eng = s_sbuf[j.ref].b; }
    const bool same = j.ref_w == j.w && j.ref_h == j.h && eng.n >= j.bytes;
    const bool equal = same && !memcmp(j.mine.p, eng.p, (size_t)j.bytes);
    {   // DOTHEROES_ASP_DESCRIBE_FRAME: every comparison of that frame, a line each
        static long long want = -2;
        static FILE* cf = nullptr;
        if (want == -2) { const char* e = getenv("DOTHEROES_ASP_DESCRIBE_FRAME"); want = e && *e ? atoll(e) : -1; }
        if (want >= 0 && (long long)j.frame == want && s_dump[0] && same) {
            if (!cf) { char path[600]; snprintf(path, sizeof path, "%s/compare_f%u.txt", s_dump, j.frame); cf = fopen(path, "w"); }
            if (cf) {
                uint64_t px = 0;
                if (!equal) for (VkDeviceSize i = 0; i < j.bytes; i += j.bpp) px += memcmp(j.mine.p + i, eng.p + i, j.bpp) != 0;
                fprintf(cf, "%llu %08X %llu\n", (unsigned long long)j.seq, j.off, (unsigned long long)px);
                fflush(cf);
            }
        }
    }
    if (!same) st.cmp_skip_extent++;
    else {
        if (j.change) st.cmp_change_done++;
        frame_result(j.frame, equal, j.final_);
        if (equal) { st.cmp_equal++; if (j.final_) st.cmp_finals_equal++; }
        else {
            st.cmp_differ++;
            if (frame_is_inherited(j.frame)) st.cmp_differ_inherited++;
            uint64_t differ = 0;
            for (VkDeviceSize i = 0; i < j.bytes; i += j.bpp) differ += memcmp(j.mine.p + i, eng.p + i, j.bpp) != 0;
            // the first differing record of each (frame, target): the one that names the cause
            static std::set<uint64_t> firsts;
            const bool first = firsts.size() < 4096 && firsts.insert((uint64_t)j.frame << 32 | j.off).second;
            static int said = 0;
            if (first && said++ < 64) {
                char line[480];
                snprintf(line, sizeof line, "compare: record %llu frame %u target %08X %ux%u: %llu of %u pixels differ (the first there) %s",
                         (unsigned long long)j.seq, j.frame, j.off, j.w, j.h, (unsigned long long)differ, j.w * j.h, j.desc);
                report_add(line);
            }
            if (first && s_dump[0] && s_dumped++ < 16) {
                dump("native", j.frame, j.seq, j.off, j.mine.p, (size_t)j.bytes, j.w, j.h, j.f);
                dump("engine", j.frame, j.seq, j.off, eng.p, (size_t)j.bytes, j.w, j.h, j.f);
            }
        }
    }
    frame_pending(j.frame, -1);
    release_ref(j.ref);
    {
        std::lock_guard<std::mutex> g(s_cmp_lock);
        VkDeviceSize pooled = 0;
        for (auto& kv : s_rb_pool) pooled += kv.first;
        if (pooled + j.mine.n <= kReadbackPoolBytes) s_rb_pool.emplace(j.mine.n, j.mine);
        else { F.vkDestroyBuffer(D.device, j.mine.b, nullptr); F.vkFreeMemory(D.device, j.mine.m, nullptr); }
    }
    st.compare_ns += now_ns() - t0;
}
#endif  // DOTHEROES_NATIVE_RELEASE

#ifndef DOTHEROES_NATIVE_RELEASE
void cmp_thread()
{
#ifdef _WIN32
    SetThreadDescription(GetCurrentThread(), L"ppfx compare");
#endif
    for (;;) {
        CmpJob j;
        {
            std::unique_lock<std::mutex> lk(s_cmp_lock);
            s_cmp_cv.wait(lk, [] { return !s_cmp_q.empty(); });
            j = s_cmp_q.front();
            s_cmp_q.erase(s_cmp_q.begin());
            s_cmp_running = 1;
        }
        s_cmp_cv.notify_all();
        cmp_run(j);
        s_cmp_running = 0;
        s_cmp_cv.notify_all();
    }
}
#endif  // DOTHEROES_NATIVE_RELEASE

// A record whose output the walker copied: its native output read back
// after it, compared once both copies are complete. Every record the
// comparison asked for ends counted (wanted = equal + differ + skipped +
// unfinished).
#ifndef DOTHEROES_NATIVE_RELEASE
void compare_after(Batch& b, const Rec* r, Img* t, uint32_t w, uint32_t h)
{
    const int ref = r->walk.ref;
    if (ref < 0) return;
    CmpJob j;
    j.desc[0] = 0;
    if (r->kind == kAspDraw) {   // what the draw draws with, for the first differing one's line
        const Raster& ra = r->st.raster;
        int at = snprintf(j.desc, sizeof j.desc, "| asp prim %u n %u fp %016llx blend %u %X/%X alpha %u depth %u/%u stencil %u cmask %08X tex",
                          r->prim, r->count, r->fp ? (unsigned long long)r->fp->hash : 0ull, ra.blend, ra.blend_sf_rgb, ra.blend_df_rgb,
                          ra.alpha_test, ra.depth_test, ra.depth_write, ra.stencil_test, ra.color_mask);
        for (uint32_t u = 0; u < 16 && at < (int)sizeof j.desc - 24; u++)
            if (r->st.samp[u].enable) at += snprintf(j.desc + at, sizeof j.desc - at, " %u:%02X@%08X", u, r->st.tex[u].format, r->st.tex[u].offset);
    }
    j.bytes = (VkDeviceSize)w * h * t->bpp;
    j.mine = rb_take(j.bytes);
    if (!j.mine.b) { stats().cmp_skip_no_readback++; release_ref(ref); return; }
    access(b.cb, t, kCopySrc);
    VkBufferImageCopy c = {};
    c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    c.imageExtent = { w, h, 1 };
    F.vkCmdCopyImageToBuffer(b.cb, t->img, layout_of(t), j.mine.b, 1, &c);
    mark(b, kSectReadback);
    // what the comparison needs after the record is gone
    j.ref = ref; j.w = w; j.h = h; j.bpp = t->bpp; j.ref_w = r->walk.ref_w; j.ref_h = r->walk.ref_h;
    j.frame = r->frame; j.off = r->need[0].offset; j.seq = r->seq; j.final_ = r->need[0].format == 0x08; j.f = t->fmt;
    j.change = r->walk.cmp_why == kCmpChange;
    frame_pending(j.frame, +1);
    b.done.push_back([j] {
        const uint64_t t0 = now_ns();
        std::unique_lock<std::mutex> lk(s_cmp_lock);
        if (s_cmp_q.size() >= kCmpQ) stats().cmp_queue_waits++;
        s_cmp_cv.wait(lk, [] { return s_cmp_q.size() < kCmpQ; });
        s_cmp_q.push_back(j);
        lk.unlock();
        s_cmp_cv.notify_all();
        stats().cmp_queue_wait_ns += now_ns() - t0;
    });
}
#else
void compare_after(Batch&, const Rec*, Img*, uint32_t, uint32_t) {}   // the release: no engine output to compare with
#endif  // DOTHEROES_NATIVE_RELEASE

// ---- one record ------------------------------------------------------------------------------

std::mutex s_why_lock;
std::map<std::string, uint64_t> s_why;   // records not rendered, by reason (the report)
void unsupported(const Rec* r, const char* why)
{
    stats().n_unsupported++;
    {
        std::lock_guard<std::mutex> g(s_why_lock);
        std::string k(why);
        const size_t cut = k.find(" at ");   // a texture's address: one reason per kind
        if (cut != std::string::npos && k.compare(0, 9, "asp: unit") == 0) k = k.substr(0, cut);
        s_why[k]++;
    }
    // a comparison it was copied for cannot run
    if (r->walk.ref >= 0) { stats().cmp_skip_not_drawn++; release_ref(r->walk.ref); }
    static int said = 0;
    if (said++ < 20) {
        char line[240];   // M11.1b: its time on the compile log's clock (the tools' [warp] lines use it too)
        snprintf(line, sizeof line, "render: record %llu (frame %u, t=%.3f) not rendered: %s", (unsigned long long)r->seq,
                 r->frame, compile_clock(), why);
        report_add(line);
    }
}

// The engine's eng_scissor_rect, on the record's scissor.
void scissor_rect(const Scissor& s, uint32_t w, uint32_t h, uint32_t out[4])
{
    uint32_t sx = 0, sy = 0, sw = w, sh = h;
    const uint32_t gx = s.x, gw = s.w, gy = s.y, gh = s.h;
    if (gw > 0 && gh > 0) {
        uint32_t right = sx + sw, bottom = sy + sh;
        if (gx > sx) sx = gx;
        if (gy > sy) sy = gy;
        if (gx + gw < right) right = gx + gw;
        if (gy + gh < bottom) bottom = gy + gh;
        sw = right > sx ? right - sx : 0;
        sh = bottom > sy ? bottom - sy : 0;
    }
    out[0] = sx; out[1] = sy; out[2] = sw; out[3] = sh;
}

long long s_waited = -1;   // the last engine signal a batch waits on

// The engine's signal a record's copies are ordered by: waited on once, in
// the batch of the first record that needs it.
void wait_for(Batch& b, const Rec* r)
{
    if (!s_bfull_redo)   // B-006: a draw recorded again -- its first batch releases them
        for (int16_t k : r->walk.release_sem) if (k >= 0) b.release.push_back(k);
    if (r->walk.sem < 0 || r->walk.ordinal <= s_waited) return;
    b.sems.push_back(r->walk.sem);
    b.ords.push_back(r->walk.ordinal);
    s_waited = r->walk.ordinal;
}

// A draw's descriptor set: its constants (bindings 0, 1), its textures both as the array at binding 16 and one by one
// at bindings 17-31 (unit 0 is the array's first: a per-unit translation declares it at binding 16 too), its samplers
// (48). The array never holds a cube view past its first element: a per-unit program reads only that one there, and
// an array program's units are all 2D (B-008).
void write_set(VkDescriptorSet set, const VkDescriptorBufferInfo bi[2], const VkDescriptorImageInfo ii[16],
               const VkDescriptorImageInfo si[16], Img* const srcs[16])
{
    VkDescriptorImageInfo arr[16];
    for (uint32_t u = 0; u < 16; u++) {
        arr[u] = ii[u];
        if (u && srcs[u] && srcs[u]->layers != 1) arr[u] = { VK_NULL_HANDLE, s_dummy->view, sampled_layout() };
    }
    VkWriteDescriptorSet wr[4 + 15] = {};
    for (int k = 0; k < 4 + 15; k++) { wr[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[k].dstSet = set; }
    wr[0].dstBinding = 0; wr[0].descriptorCount = 1; wr[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; wr[0].pBufferInfo = &bi[0];
    wr[1].dstBinding = 1; wr[1].descriptorCount = 1; wr[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; wr[1].pBufferInfo = &bi[1];
    wr[2].dstBinding = 16; wr[2].descriptorCount = 16; wr[2].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; wr[2].pImageInfo = arr;
    wr[3].dstBinding = 48; wr[3].descriptorCount = 16; wr[3].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; wr[3].pImageInfo = si;
    for (uint32_t u = 1; u < 16; u++) {
        VkWriteDescriptorSet& w = wr[3 + u];
        w.dstBinding = 16 + u; w.descriptorCount = 1; w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; w.pImageInfo = &ii[u];
    }
    F.vkUpdateDescriptorSets(D.device, 4 + 15, wr, 0, nullptr);
}

void asp_clears(Batch& b, const Rec* r);
void occ_begin(Batch& b, const Rec* r, float scale = 1.0f);   // R6: a counted draw's occlusion query (M11.2f: its target's scale)
void occ_end(Batch& b);
void asp_describe_line(const Rec* r);
static bool skip_fp(uint64_t hash);
// ---- beta.7 G0 (development; docs/BETA7_GRAPHICS_PLAN.md) ------------------------------------------------------
// DOTHEROES_PPFX_PASSTIME=1: while a file passtime.on is in the working directory (a drive's `touch`), every PPFX
// draw's GPU time is kept by its place in its frame (pass 0, 1, ...), and the frame's other GPU work beside it; the
// 30th measured frame is described pass by pass -- its target, and the source of every texture it samples. Written
// in the report (passtime / passmap lines). Gameplay only: frames before the trigger are never counted.
// The area-filtered copy (beta.7 #19, the rendering resolution's rule above; G0 compared it as DOTHEROES_DOF_AREA):
// halving blits (each an exact 2x2 average) while the image is at least twice the game's size, then one linear blit
// to the game's size (every pixel read). Every channel is averaged, the alpha (the depth-of-field factor) included.
int pt_on()
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("DOTHEROES_PPFX_PASSTIME"); on = e && *e == '1'; }
    return on;
}
int area_on()
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("DOTHEROES_PPFX_AREA_COPY");
        on = !(e && *e == '0');
        if (!on) fprintf(stderr, "[ppfx] DOTHEROES_PPFX_AREA_COPY=0: reduced copies read scaled targets directly\n");
    }
    return on;
}
constexpr int kPtMax = 80;
struct PtPass { uint64_t n = 0, ns = 0; std::string desc; };
std::mutex s_pt_lock;
PtPass s_pt[kPtMax];
std::set<uint32_t> s_pt_frames;          // the frames measured
uint32_t s_pt_frame = ~0u, s_pt_idx = 0, s_pt_nmeasured = 0;
bool s_pt_measuring = false;
uint64_t s_pt_ao = 0;                   // beta.7 G6b: the ambient occlusion's passes
uint64_t s_pt_hdr = 0;                  // beta.7 HDR H2: the highlights' capture and gain passes
uint64_t s_pt_other[4] = {};             // the measured frames' other sections: draws (scene, HUD), copies, readbacks, other
uint64_t s_pt_total = 0;
std::string s_pt_map;                    // the described frame
int pt_pass(const Rec* r)
{
    if (!pt_on()) return -1;
    if (r->frame != s_pt_frame) {
        s_pt_frame = r->frame; s_pt_idx = 0;
        FILE* f = fopen("passtime.on", "rb");
        s_pt_measuring = f != nullptr;
        if (f) fclose(f);
        if (s_pt_measuring) { std::lock_guard<std::mutex> g(s_pt_lock); s_pt_frames.insert(r->frame); s_pt_nmeasured++; }
    }
    const int i = (int)s_pt_idx++;
    return s_pt_measuring && i < kPtMax ? i : -1;
}
bool pt_describing() { return s_pt_measuring && s_pt_nmeasured == 30; }
void pt_account(uint32_t frame, uint8_t sect, uint64_t d)
{
    std::lock_guard<std::mutex> g(s_pt_lock);
    if (!s_pt_frames.count(frame)) return;
    s_pt_total += d;
    if (sect >= 16) { s_pt[sect - 16].n++; s_pt[sect - 16].ns += d; }
    else if (sect == kSectAo) s_pt_ao += d;
    else if (sect == kSectHdr) s_pt_hdr += d;
    else s_pt_other[sect < 4 ? sect : 3] += d;
}
std::string img_desc(const Img* o)
{
    char t[160];
    snprintf(t, sizeof t, "%ux%u (game %ux%u, scale %.2f, format %d)", o->w, o->h, o->gw, o->gh, o->sc, (int)o->fmt);
    return t;
}
struct AreaCopy { std::vector<Img*> steps; uint32_t wgen = ~0u; };
// beta.7 G5 (development): the sampler census -- DOTHEROES_PPFX_SAMPLER_CENSUS=1, frames while passtime.on is present
// (gameplay only). A class: 3D (the draw depth-tests) or 2D; a texture or a render target; the min and mag filters
// (GCM's codes: min 1 nearest, 2 linear, 3-6 with mipmaps -- 3 nearest/nearest, 4 linear/nearest, 5 nearest/linear,
// 6 linear/linear; mag 1 nearest, 2 linear); mipmapped (more than one level); the game's anisotropy code.
// DOTHEROES_PPFX_SAMPLER_CENSUS=2 counts every frame (the map sweep: no trigger file).
int census_on()
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("DOTHEROES_PPFX_SAMPLER_CENSUS"); on = e && *e == '1' ? 1 : e && *e == '2' ? 2 : 0; }
    return on;
}
struct CensusClass { uint64_t units = 0; std::set<uint64_t> tex; };
std::mutex s_cs_lock;
std::map<uint32_t, CensusClass> s_cs;
std::set<uint32_t> s_cs_frames;
uint32_t s_cs_frame = ~0u;
bool s_cs_measuring = false;
void census_count(const Rec* r, bool is3d, bool is_target, const Texture& tx, const Sampler& sm)
{
    if (r->frame != s_cs_frame) {
        s_cs_frame = r->frame;
        FILE* f = census_on() == 2 ? nullptr : fopen("passtime.on", "rb");
        s_cs_measuring = census_on() == 2 || f != nullptr;
        if (f) fclose(f);
        if (s_cs_measuring) { std::lock_guard<std::mutex> g(s_cs_lock); s_cs_frames.insert(r->frame); }
    }
    if (!s_cs_measuring) return;
    const uint32_t k = (uint32_t)is3d << 20 | (uint32_t)is_target << 19 | (sm.min_filter & 7) << 12 | (sm.mag_filter & 7) << 8 |
                       (uint32_t)(tx.mipmap > 1) << 4 | (sm.max_aniso & 7);
    std::lock_guard<std::mutex> g(s_cs_lock);
    CensusClass& c = s_cs[k];
    c.units++;
    c.tex.insert((uint64_t)tx.location << 63 | (uint64_t)tx.offset << 16 | tx.format);
}
std::unordered_map<Img*, AreaCopy> s_area;
uint64_t s_area_made = 0;
Img* area_copy(Batch& b, Img* src)
{
    AreaCopy& a = s_area[src];
    if (a.wgen == src->wgen && !a.steps.empty()) return a.steps.back();
    std::vector<std::pair<uint32_t, uint32_t>> sz;
    uint32_t w = src->w, h = src->h;
    while (w >= 2 * src->gw && h >= 2 * src->gh) { w /= 2; h /= 2; sz.push_back({ w, h }); }
    if (w != src->gw || h != src->gh) sz.push_back({ src->gw, src->gh });
    if (sz.empty()) return src;
    while (a.steps.size() > sz.size()) { s_retired.push_back(a.steps.back()); a.steps.pop_back(); }
    for (size_t i = 0; i < sz.size(); i++) {
        if (i < a.steps.size() && a.steps[i]->fmt == src->fmt && a.steps[i]->w == sz[i].first && a.steps[i]->h == sz[i].second)
            continue;
        Img* o = make_image(src->fmt, sz[i].first, sz[i].second, 1, src->bpp, false);
        if (!o) return src;
        o->gw = src->gw; o->gh = src->gh; o->sc = 1.0f; o->written = 1;
        if (i < a.steps.size()) { s_retired.push_back(a.steps[i]); a.steps[i] = o; } else a.steps.push_back(o);
    }
    Img* from = src;
    for (Img* to : a.steps) {
        access(b.cb, from, kCopySrc);
        access(b.cb, to, kCopyDst);
        VkImageBlit bl = {};
        bl.srcSubresource = bl.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        bl.srcOffsets[1] = { (int32_t)from->w, (int32_t)from->h, 1 };
        bl.dstOffsets[1] = { (int32_t)to->w, (int32_t)to->h, 1 };
        F.vkCmdBlitImage(b.cb, from->img, layout_of(from), to->img, layout_of(to), 1, &bl, VK_FILTER_LINEAR);
        from = to;
    }
    mark(b, kSectCopy);
    a.wgen = src->wgen;
    s_area_made++;
    stats().n_area_copies++;
    return a.steps.back();
}

// ---- beta.7 G2 (issue #18): the depth of field's strength ------------------------------------------------------
// DOTHEROES_DOF_STRENGTH, 0-100 (100, the game's own look, by default; the in-game menu sets it live through
// dotheroes_set_dof_strength). The depth of field's composite is the PPFX draw into the frame's own target that
// samples a snapshot of it -- the field's pass 9, the first temple's pass 4 (docs/BETA7_GRAPHICS_PLAN.md section 13):
//   100   drawn as the game draws it;
//   0     not drawn: the frame stays as the scene drew it, and the post-effects after it (bloom, glare, star, the
//         final composite) go on from that;
//   else  drawn, then mixed with the snapshot it was drawn from (the sharp frame) by a pass of our own:
//         out = sharp + s (composite - sharp) -- the same blur, less of it, never more than the game's.
std::atomic<int> s_dof{ -1 };
int dof_now()
{
    int v = s_dof.load(std::memory_order_relaxed);
    if (v < 0) {
        const char* e = getenv("DOTHEROES_DOF_STRENGTH");
        v = e && *e ? atoi(e) : 100;
        v = v < 0 ? 0 : v > 100 ? 100 : v;
        s_dof.store(v, std::memory_order_relaxed);
        if (v != 100) fprintf(stderr, "[ppfx] the depth of field's strength: %d%%\n", v);
    }
    return v;
}
// The depth of field below 100%: the mix with the sharp frame folded into the composite's own blending (the default:
// no extra full-screen pass), or (DOTHEROES_DOF_MIX=pass, development, for comparisons) the separate mix pass below,
// as beta.7's G2 first drew it
bool dof_mix_folded()
{
    static int f = -1;
    if (f < 0) {
        const char* e = getenv("DOTHEROES_DOF_MIX");
        f = !(e && !strcmp(e, "pass"));
        fprintf(stderr, "[ppfx] the depth of field's mix below full strength: %s\n", f ? "folded into the composite" : "its own pass");
    }
    return f != 0;
}
// the mix: a full-frame triangle sampling unit 0 (the composite's own snapshot, in the composite's own descriptor
// set), blended into the target by the constant alpha: dst = src (1 - s) + dst s
const char* const kDofMixVs =
    "struct VO { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "VO main(uint id : SV_VertexID) {\n"
    "    VO o; float2 p = float2((id << 1) & 2, id & 2);\n"
    "    o.uv = p; o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0); return o;\n"
    "}\n";
const char* const kDofMixPs =
    "Texture2D    rsx_tex[16] : register(t0);\n"
    "SamplerState rsx_samp[16] : register(s0);\n"
    "struct VO { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "float4 main(VO i) : SV_TARGET0 { return rsx_tex[0].Sample(rsx_samp[0], i.uv); }\n";
std::map<VkFormat, VkPipeline> s_dofmix;
bool s_dofmix_failed = false;
VkPipeline dofmix_pipeline(VkFormat rt)
{
    auto it = s_dofmix.find(rt);
    if (it != s_dofmix.end()) return it->second;
    if (s_dofmix_failed) return VK_NULL_HANDLE;
    VkShaderModule vsm = spirv_module(kDofMixVs, RSX_SHADER_STAGE_VERTEX), fsm = spirv_module(kDofMixPs, RSX_SHADER_STAGE_FRAGMENT);
    VkPipeline p = VK_NULL_HANDLE;
    PipeState ps = {};
    ps.kind = kPipeAsp; ps.rt = (uint32_t)rt; ps.df = (uint32_t)VK_FORMAT_UNDEFINED;
    ps.color_mask = 0xFFFFFFFFu; ps.blend = 1;
    ps.blend_sf_rgb = ps.blend_sf_a = 0x8004;   // ONE_MINUS_CONSTANT_ALPHA: the sharp frame's share
    ps.blend_df_rgb = ps.blend_df_a = 0x8003;   // CONSTANT_ALPHA: the composite's
    ps.blend_eq_rgb = ps.blend_eq_a = 0x8006;   // ADD
    if (!vsm || !fsm || make_pipeline(ps, vsm, fsm, &p) != VK_SUCCESS || !p) {
        s_dofmix_failed = true;
        report_add("render: the depth of field's mix pass could not be made -- its strength is all (above 0) or nothing");
        return VK_NULL_HANDLE;
    }
    return s_dofmix[rt] = p;
}

// ---- beta.7 G6b (experimental): ambient occlusion (docs/BETA7_GRAPHICS_PLAN.md section 22) -------------------------
// DOTHEROES_SHADOW_OCCLUSION=<strength %> (0: off, the default -- nothing made, tracked or drawn). Once a frame, on the scene's
// colour target (the frame-size target most of the frame's depth-tested draws went to), right before the first
// post-effects draw that samples it -- the scene complete, its depth of field and bloom still to come, the HUD after:
//   1. the occlusion, from the scene's depth: view-space positions from the depth (1/(1-z) is proportional to the
//      distance for this game's perspective depth; DOTHEROES_AO_FOV, the vertical field of view in degrees, sets the
//      lateral scale -- a wrong value keeps planes planar, so flat ground stays unoccluded), the normal from the
//      flatter neighbour on each axis (no halo at silhouettes), a spiral of DOTHEROES_AO_SAMPLES samples within
//      DOTHEROES_AO_RADIUS of the screen's height, each occluding by its angle above the surface, fading with distance;
//   2. a depth-aware blur, both directions (the samples' rotation noise removed, no bleeding across depth edges);
//   3. the scene's RGB multiplied by it (blending; the alpha -- the depth of field's factor -- untouched).
// DOTHEROES_AO_VIEW=1 (development): the occlusion alone in place of the scene, for pictures. DOTHEROES_AO_PAIRS=<n>
// (development): each `touch aopair.on` in the run directory reads back the next n frames' scene before and after
// the occlusion (ao_pre_/ao_post_<frame>.ppm).
// the defaults: the field of view measured indoors (the temple's walls stand at 90 degrees to its floor at 30), the
// radius and bias chosen from 0.04-0.12 and 0.10-0.25 on four scenes (docs/BETA7_GRAPHICS_PLAN.md section 22)
// Settings > Graphics > Ambient occlusion (DOTHEROES_SHADOW_OCCLUSION: off, the default, or on -- kAoOn's strength), live in the
// in-game menu; a percentage (development) sets the strength itself. Turned off, its images are released (retired:
// destroyed once no batch in flight uses them) at the next post-effects draw; its pipelines stay (made once).
constexpr int kAoOn = 100;
std::atomic<int> s_ao_strength{ -1 };   // percent; 0 off
std::atomic<uint64_t> s_ao_switches{ 0 };
struct AoCfg { int on = -1; float strength = 0, radius = 0.10f, fov = 30.0f, bias = 0.15f; int samples = 12, view = 0, half = 1; };
// The occlusion pass reads the depth a quarter of a full-resolution texel in: at half resolution its pixel centres, and
// its neighbour reads one full-resolution texel away, fall exactly on the boundary between two depth texels, where a
// NEAREST read takes whichever texel the GPU's rounding gives -- on NVIDIA it flipped across the image, so flat ground
// was rebuilt with steps and shaded in bands (beta.7 review). DOTHEROES_AO_NUDGE=<full-resolution texels, under 0.5>
// (development): another offset; 0 reads on the boundaries as before, for comparisons.
constexpr float kAoNudge = 0.25f;
float ao_nudge()
{
    static float n = -1.0f;
    if (n < 0.0f) {
        const char* e = getenv("DOTHEROES_AO_NUDGE");
        n = e && *e ? (float)atof(e) : kAoNudge;
        if (!(n >= 0.0f && n < 0.5f)) n = kAoNudge;
    }
    return n;
}
AoCfg& ao_cfg()
{
    static AoCfg c;
    if (c.on < 0) {
        const char* e = getenv("DOTHEROES_SHADOW_OCCLUSION");
        const int pc = !e ? 0 : !strcmp(e, "on") ? kAoOn : !strcmp(e, "off") ? 0 : atoi(e) > 0 ? atoi(e) : 0;
        c.on = pc > 0 ? 1 : 0;
        c.strength = pc / 100.0f;
        int expect = -1;
        s_ao_strength.compare_exchange_strong(expect, pc, std::memory_order_relaxed);
        if ((e = getenv("DOTHEROES_AO_RADIUS")) && atof(e) > 0) c.radius = (float)atof(e);
        if ((e = getenv("DOTHEROES_AO_FOV")) && atof(e) > 1) c.fov = (float)atof(e);
        if ((e = getenv("DOTHEROES_AO_BIAS")) && atof(e) >= 0) c.bias = (float)atof(e);
        if ((e = getenv("DOTHEROES_AO_SAMPLES")) && atoi(e) > 0) c.samples = atoi(e) < 32 ? atoi(e) : 32;
        if ((e = getenv("DOTHEROES_AO_VIEW"))) c.view = *e == '1';
        if ((e = getenv("DOTHEROES_AO_HALF"))) c.half = *e != '0';
        if (c.on)
            fprintf(stderr, "[ppfx] ambient occlusion (DOTHEROES_SHADOW_OCCLUSION): strength %d%%, radius %.3f of the "
                            "height, fov %.0f, bias %.2f, %d samples, %s resolution%s\n", pc, c.radius, c.fov, c.bias,
                    c.samples, c.half ? "half" : "full", c.view ? ", the occlusion alone (DOTHEROES_AO_VIEW)" : "");
    }
    return c;
}
int ao_strength_now()
{
    const int v = s_ao_strength.load(std::memory_order_relaxed);
    if (v >= 0) return v;
    ao_cfg();
    return s_ao_strength.load(std::memory_order_relaxed);
}
bool ao_on() { return ao_strength_now() > 0; }
struct AoCand { Img* d = nullptr; uint32_t n = 0; };
struct AoState {
    bool tried = false, ok = false;
    VkPipeline occ = VK_NULL_HANDLE, blur = VK_NULL_HANDLE;
    std::unordered_map<uint32_t, VkPipeline> comp;   // by the scene target's format
    VkSampler pt = VK_NULL_HANDLE;
    Img *a = nullptr, *b = nullptr;
    uint32_t frame = ~0u, done = ~0u;                // the frame the candidates are of; the frame done
    std::unordered_map<Img*, AoCand> cand;
    uint64_t runs = 0, no_scene = 0, frames_seen = 0, released = 0;
} s_ao;
// AO turned off: its images retired (destroyed once no batch in flight uses them), the frame's candidates forgotten
void ao_release()
{
    for (Img** o : { &s_ao.a, &s_ao.b })
        if (*o) { s_retired.push_back(*o); stats().n_retired++; *o = nullptr; s_ao.released++; }
    s_ao.cand.clear();
    s_ao.frame = ~0u;
}
const char* const kAoVs =
    "struct VO { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "VO main(uint id : SV_VertexID) {\n"
    "    VO o; float2 p = float2((id << 1) & 2, id & 2);\n"
    "    o.uv = p; o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0); return o;\n"
    "}\n";
// fp_constants[0] = (1/w, 1/h, w, h); [1] = (tan(fovY/2), tan(fovX/2), radius in pixels, strength);
// [2] = (bias, samples, blur direction, blur step); fp_alpha.x the occlusion pass's depth-read offset (full-resolution
// texels, ao_nudge)
const char* const kAoPrefix =
    "Texture2D    rsx_tex[16] : register(t0);\n"
    "SamplerState rsx_samp[16] : register(s0);\n"
    "cbuffer PSConstants : register(b1) { float4 fp_constants[3]; float4 fp_alpha; };\n"
    "struct VO { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n";
const char* const kAoOccPs =
    "float lin(float z) { return 1.0 / max(1.0 - z, 1e-7); }\n"
    "float dep(float2 uv) { return rsx_tex[0].SampleLevel(rsx_samp[0], uv + fp_alpha.x * fp_constants[0].xy, 0).r; }\n"
    "float3 pos(float2 uv, float L) { float2 n = uv * 2.0 - 1.0;\n"
    "    return float3(n.x * fp_constants[1].y * L, -n.y * fp_constants[1].x * L, L); }\n"
    "float3 posat(float2 uv) { return pos(uv, lin(dep(uv))); }\n"
    "float4 main(VO i) : SV_TARGET0 {\n"
    "    const float2 px = fp_constants[0].xy;\n"
    "    const float z = dep(i.uv);\n"
    "    if (z >= 0.99999) return float4(1.0, 65000.0, 0.0, 1.0);\n"
    "    const float L = lin(z);\n"
    "    const float3 P = pos(i.uv, L);\n"
    "    const float3 pr = posat(i.uv + float2(px.x, 0.0)), pl = posat(i.uv - float2(px.x, 0.0));\n"
    "    const float3 pd = posat(i.uv + float2(0.0, px.y)), pu = posat(i.uv - float2(0.0, px.y));\n"
    "    const float3 dx = abs(pr.z - P.z) < abs(P.z - pl.z) ? pr - P : P - pl;\n"
    "    const float3 dy = abs(pd.z - P.z) < abs(P.z - pu.z) ? pd - P : P - pu;\n"
    "    float3 n = normalize(cross(dx, dy));\n"
    "    if (dot(n, P) > 0.0) n = -n;\n"
    "    const float rpx = fp_constants[1].z;\n"
    "    const float R = rpx * px.x * 2.0 * fp_constants[1].y * L;\n"
    "    const float R2 = R * R;\n"
    "    const float2 pix = i.uv * fp_constants[0].zw;\n"
    "    const float rot = 6.2831853 * frac(52.9829189 * frac(dot(pix, float2(0.06711056, 0.00583715))));\n"
    "    const int N = (int)fp_constants[2].y;\n"
    "    float sum = 0.0;\n"
    "    for (int k = 0; k < N; k++) {\n"
    "        const float a = ((float)k + 0.5) / (float)N;\n"
    "        const float ang = a * 43.982297 + rot;\n"
    "        const float2 uq = i.uv + float2(cos(ang), sin(ang)) * (a * rpx) * px;\n"
    "        const float3 v = posat(uq) - P;\n"
    "        const float vv = dot(v, v);\n"
    "        const float w = saturate(1.0 - vv / R2) * saturate(2.0 - abs(v.z) / R * 2.0);\n"
    "        sum += w * max(dot(v, n) * rsqrt(vv + 1e-6 * R2) - fp_constants[2].x, 0.0);\n"
    "    }\n"
    "    const float A = saturate(1.0 - fp_constants[1].w * 2.0 * sum / (float)N);\n"
    "    return float4(A, L, 0.0, 1.0);\n"
    "}\n";
const char* const kAoBlurPs =
    "float4 main(VO i) : SV_TARGET0 {\n"
    "    const float2 px = fp_constants[0].xy;\n"
    "    const float2 d = (fp_constants[2].z < 0.5 ? float2(px.x, 0.0) : float2(0.0, px.y)) * fp_constants[2].w;\n"
    "    const float4 c0 = rsx_tex[0].SampleLevel(rsx_samp[0], i.uv, 0);\n"
    "    if (c0.g > 60000.0) return c0;\n"
    "    float s = c0.r * 0.2270270, ws = 0.2270270;\n"
    "    for (int k = 1; k <= 4; k++) {\n"
    "        const float g = k == 1 ? 0.1945946 : k == 2 ? 0.1216216 : k == 3 ? 0.0540541 : 0.0162162;\n"
    "        for (int sg = -1; sg <= 1; sg += 2) {\n"
    "            const float4 c = rsx_tex[0].SampleLevel(rsx_samp[0], i.uv + d * (float)(k * sg), 0);\n"
    "            const float w = g * saturate(1.0 - abs(c.g - c0.g) / c0.g * 40.0);\n"
    "            s += c.r * w; ws += w;\n"
    "        }\n"
    "    }\n"
    "    return float4(s / ws, c0.g, 0.0, 1.0);\n"
    "}\n";
const char* const kAoCompPs =
    "float4 main(VO i) : SV_TARGET0 {\n"
    "    const float2 hs = fp_constants[0].zw;\n"
    "    const float z = rsx_tex[1].SampleLevel(rsx_samp[1], i.uv, 0).r;\n"
    "    if (z >= 0.99999) return float4(1.0, 1.0, 1.0, 1.0);\n"
    "    const float L0 = 1.0 / max(1.0 - z, 1e-7);\n"
    "    const float2 t = i.uv * hs - 0.5;\n"
    "    const float2 f = frac(t);\n"
    "    const float2 base = (floor(t) + 0.5) / hs;\n"
    "    float s = 0.0, ws = 0.0;\n"
    "    for (int k = 0; k < 4; k++) {\n"
    "        const float ox = (float)(k & 1), oy = (float)(k >> 1);\n"
    "        const float4 c = rsx_tex[0].SampleLevel(rsx_samp[0], base + float2(ox, oy) / hs, 0);\n"
    "        const float bw = (ox > 0.5 ? f.x : 1.0 - f.x) * (oy > 0.5 ? f.y : 1.0 - f.y) + 1e-4;\n"
    "        const float w = bw * saturate(1.0 - abs(c.g - L0) / L0 * 20.0);\n"
    "        s += c.r * w; ws += w;\n"
    "    }\n"
    "    const float a = ws > 1e-5 ? s / ws : rsx_tex[0].SampleLevel(rsx_samp[0], i.uv, 0).r;\n"
    "    return float4(a, a, a, 1.0);\n"
    "}\n";
bool ao_ready()
{
    if (s_ao.tried) return s_ao.ok;
    s_ao.tried = true;
    VkShaderModule vsm = spirv_module(kAoVs, RSX_SHADER_STAGE_VERTEX);
    VkShaderModule fo = spirv_module(std::string(kAoPrefix) + kAoOccPs, RSX_SHADER_STAGE_FRAGMENT);
    VkShaderModule fb = spirv_module(std::string(kAoPrefix) + kAoBlurPs, RSX_SHADER_STAGE_FRAGMENT);
    PipeState st = {};
    st.kind = kPipeAsp; st.rt = (uint32_t)VK_FORMAT_R16G16B16A16_SFLOAT; st.df = (uint32_t)VK_FORMAT_UNDEFINED;
    st.color_mask = 0xFFFFFFFFu;
    VkSamplerCreateInfo ci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    ci.magFilter = ci.minFilter = VK_FILTER_NEAREST; ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = ci.addressModeV = ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    s_ao.ok = vsm && fo && fb && make_pipeline(st, vsm, fo, &s_ao.occ) == VK_SUCCESS && s_ao.occ &&
              make_pipeline(st, vsm, fb, &s_ao.blur) == VK_SUCCESS && s_ao.blur &&
              F.vkCreateSampler(D.device, &ci, nullptr, &s_ao.pt) == VK_SUCCESS;
    if (!s_ao.ok) report_add("render: ambient occlusion: its passes could not be made -- off");
    return s_ao.ok;
}
VkPipeline ao_comp_pipeline(VkFormat rt)
{
    auto it = s_ao.comp.find((uint32_t)rt);
    if (it != s_ao.comp.end()) return it->second;
    VkShaderModule vsm = spirv_module(kAoVs, RSX_SHADER_STAGE_VERTEX);
    VkShaderModule fc = spirv_module(std::string(kAoPrefix) + kAoCompPs, RSX_SHADER_STAGE_FRAGMENT);
    PipeState st = {};
    st.kind = kPipeAsp; st.rt = (uint32_t)rt; st.df = (uint32_t)VK_FORMAT_UNDEFINED;
    st.color_mask = 0x00FFFFFFu;   // RGB: the alpha (the depth of field's factor) kept
    st.blend = 1;
    st.blend_sf_rgb = st.blend_sf_a = ao_cfg().view ? 1u : 0x0306u;   // DST_COLOR: the scene times the occlusion
    st.blend_df_rgb = st.blend_df_a = 0;                              // ZERO
    st.blend_eq_rgb = st.blend_eq_a = 0x8006;                         // ADD
    VkPipeline p = VK_NULL_HANDLE;
    if (!vsm || !fc || make_pipeline(st, vsm, fc, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    if (!p) report_add("render: ambient occlusion: its composite could not be made for a target format -- off there");
    return s_ao.comp[(uint32_t)rt] = p;
}
Img* ao_image(Img*& o, uint32_t w, uint32_t h)
{
    if (o && o->w == w && o->h == h) return o;
    if (o) s_retired.push_back(o);
    o = make_image(VK_FORMAT_R16G16B16A16_SFLOAT, w, h, 1, 8, true);
    if (o) { o->gw = w; o->gh = h; }
    return o;
}
// one full-screen pass of ours into dst, sampling src (unit 0; a depth image through its depth view)
bool ao_pass(Batch& b, VkPipeline p, Img* dst, Img* src, const float (&c)[16], Img* src2 = nullptr)
{
    const VkDeviceSize o = upload(b, c, sizeof c);
    if (o == ~(VkDeviceSize)0 || b.sets >= kSets) return false;
    VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = b.dp; dai.descriptorSetCount = 1; dai.pSetLayouts = &s_dsl;
    VkDescriptorSet set;
    if (F.vkAllocateDescriptorSets(D.device, &dai, &set) != VK_SUCCESS) return false;
    b.sets++;
    VkDescriptorImageInfo ii[16], si[16];
    Img* srcs[16] = {};
    for (uint32_t u = 0; u < 16; u++) {
        ii[u] = { VK_NULL_HANDLE, s_dummy->view, sampled_layout() };
        si[u] = { s_dummy_smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    ii[0].imageView = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? depth_sample_view(src) : src->view;
    si[0].sampler = s_ao.pt; srcs[0] = src;
    if (src2) {
        ii[1].imageView = src2->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? depth_sample_view(src2) : src2->view;
        si[1].sampler = s_ao.pt; srcs[1] = src2;
    }
    VkDescriptorBufferInfo bi[2] = { { b.up.b, o, sizeof c }, { b.up.b, o, sizeof c } };
    write_set(set, bi, ii, si, srcs);
    access(b.cb, src, kSampled);
    if (src2) access(b.cb, src2, kSampled);
    access(b.cb, dst, kAttach);
    VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rbi.renderPass = render_pass(dst->fmt); rbi.framebuffer = framebuffer(dst);
    rbi.renderArea = { { 0, 0 }, { dst->w, dst->h } };
    F.vkCmdBeginRenderPass(b.cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    F.vkCmdBindPipeline(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    VkViewport v = { 0.0f, 0.0f, (float)dst->w, (float)dst->h, 0.0f, 1.0f };
    F.vkCmdSetViewport(b.cb, 0, 1, &v);
    VkRect2D sc = { { 0, 0 }, { dst->w, dst->h } };
    F.vkCmdSetScissor(b.cb, 0, 1, &sc);
    F.vkCmdSetStencilReference(b.cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    F.vkCmdSetDepthBias(b.cb, 0.0f, 0.0f, 0.0f);
    const float bc[4] = { 0, 0, 0, 0 };
    F.vkCmdSetBlendConstants(b.cb, bc);
    F.vkCmdBindDescriptorSets(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_pl, 0, 1, &set, 0, nullptr);
    F.vkCmdBindVertexBuffers(b.cb, 0, 1, &b.up.b, &o);
    F.vkCmdDraw(b.cb, 3, 1, 0, 0);
    F.vkCmdEndRenderPass(b.cb);
    dst->written = 1;
    return true;
}
int s_ao_pairs = -1, s_ao_left = 0;   // DOTHEROES_AO_PAIRS: frames a trigger arms; the frames still to read
bool ao_pair_wanted()
{
    if (s_ao_pairs < 0) { const char* e = getenv("DOTHEROES_AO_PAIRS"); s_ao_pairs = e ? atoi(e) : 0; }
    if (s_ao_pairs <= 0) return false;
    if (!s_ao_left) {   // a new `touch aopair.on` (the run directory): the next n frames, and the trigger consumed
        FILE* f = fopen("aopair.on", "rb");
        if (!f) return false;
        fclose(f);
        remove("aopair.on");
        s_ao_left = s_ao_pairs;
    }
    s_ao_left--;
    return true;
}
float ao_half(uint16_t h)
{
    const uint32_t e = h >> 10 & 31, m = h & 1023;
    const float v = e == 0 ? m / 16777216.0f : e == 31 ? 65504.0f : ldexpf(1.0f + m / 1024.0f, (int)e - 15);
    return h & 0x8000 ? -v : v;
}
void ao_readback(Batch& b, Img* t, const char* tag)
{
    const uint32_t bpp = t->fmt == VK_FORMAT_R16G16B16A16_SFLOAT ? 8u : 4u;
    const VkDeviceSize bytes = (VkDeviceSize)t->w * t->h * bpp;
    Buf a = rb_take(bytes);
    if (!a.b) return;
    VkBufferImageCopy c = {};
    c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    c.imageExtent = { t->w, t->h, 1 };
    access(b.cb, t, kCopySrc);
    F.vkCmdCopyImageToBuffer(b.cb, t->img, layout_of(t), a.b, 1, &c);
    const uint32_t w = t->w, h = t->h;
    const std::string name = std::string("ao_") + tag + "_" + std::to_string(b.frame) + ".ppm";
    b.done.push_back([a, bytes, w, h, bpp, name] {
        if (FILE* f = fopen(name.c_str(), "wb")) {
            fprintf(f, "P6\n%u %u\n255\n", w, h);
            std::vector<uint8_t> row((size_t)w * 3);
            for (uint32_t y = 0; y < h; y++) {
                const uint8_t* p = a.p + (size_t)y * w * bpp;
                for (uint32_t x = 0; x < w; x++)
                    for (int k = 0; k < 3; k++) {
                        if (bpp == 4) { row[x * 3 + k] = p[x * 4 + k]; continue; }
                        uint16_t hv;
                        memcpy(&hv, p + x * 8 + k * 2, 2);
                        const float v = ao_half(hv);
                        row[x * 3 + k] = (uint8_t)(v <= 0.0f ? 0 : v >= 1.0f ? 255 : (int)(v * 255.0f + 0.5f));
                    }
                fwrite(row.data(), 1, row.size(), f);
            }
            fclose(f);
        }
        std::lock_guard<std::mutex> g(s_cmp_lock);
        s_rb_pool.insert({ bytes, a });
    });
}
// the occlusion's own image (RGBA16F: the occlusion, the linear depth), raw, as ao_term_<frame>_<w>x<h>.bin
void ao_readback_term(Batch& b, Img* t)
{
    const VkDeviceSize bytes = (VkDeviceSize)t->w * t->h * 8;
    Buf a = rb_take(bytes);
    if (!a.b) return;
    VkBufferImageCopy c = {};
    c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    c.imageExtent = { t->w, t->h, 1 };
    access(b.cb, t, kCopySrc);
    F.vkCmdCopyImageToBuffer(b.cb, t->img, layout_of(t), a.b, 1, &c);
    const std::string name = "ao_term_" + std::to_string(b.frame) + "_" + std::to_string(t->w) + "x" + std::to_string(t->h) + ".bin";
    b.done.push_back([a, bytes, name] {
        if (FILE* f = fopen(name.c_str(), "wb")) { fwrite(a.p, 1, (size_t)bytes, f); fclose(f); }
        std::lock_guard<std::mutex> g(s_cmp_lock);
        s_rb_pool.insert({ bytes, a });
    });
}
// the frame's scene: a depth-tested draw into a frame-size colour target with its depth (asp_draw)
void ao_note(const Rec* r, Img* t, Img* d)
{
    if (r->frame != s_ao.frame) { s_ao.frame = r->frame; s_ao.cand.clear(); s_ao.frames_seen++; }
    if (t->fmt != VK_FORMAT_R8G8B8A8_UNORM && t->fmt != VK_FORMAT_R16G16B16A16_SFLOAT) return;
    if (t->gw != s_frame_gw || t->gh != s_frame_gh || d->w != t->w || d->h != t->h) return;
    AoCand& c = s_ao.cand[t];
    c.d = d; c.n++;
}
// before a post-effects draw: the first that samples the frame's scene (its most-drawn candidate) applies the
// occlusion to it
void ao_before_ppfx(Batch& b, const Rec* r)
{
    if (s_ao.done == r->frame || r->frame != s_ao.frame || s_ao.cand.empty()) return;
    Img* scene = nullptr; AoCand best;
    for (auto& kv : s_ao.cand) if (kv.second.n > best.n) { best = kv.second; scene = kv.first; }
    if (!scene || best.n < 8) return;
    const State& st = r->st;
    const uint32_t su = r->fp ? rsx_fp_texture_units(r->fp->bytes.data(), (uint32_t)r->fp->bytes.size()) : 0;
    bool reads = false;
    for (uint32_t u = 0; u < 16 && !reads; u++) {
        if (!(su >> u & 1) || !st.samp[u].enable) continue;
        auto it = s_targets.find(akey(st.tex[u].location ? 1u : 0u, st.tex[u].offset));
        reads = it != s_targets.end() && it->second == scene;
    }
    if (!reads) return;
    s_ao.done = r->frame;
    if (!ao_ready()) return;
    VkPipeline comp = ao_comp_pipeline(scene->fmt);
    Img* d = best.d;
    const uint32_t aw = ao_cfg().half ? (scene->w + 1) / 2 : scene->w, ah = ao_cfg().half ? (scene->h + 1) / 2 : scene->h;
    if (!comp || !d->written || !ao_image(s_ao.a, aw, ah) || !ao_image(s_ao.b, aw, ah)) {
        s_ao.no_scene++;
        return;
    }
    const AoCfg& cf = ao_cfg();
    const float w = (float)scene->w, h = (float)scene->h;
    const float ty = tanf(cf.fov * 0.5f * 3.14159265f / 180.0f), tx = ty * w / h;
    float c[16] = { 1.0f / w, 1.0f / h, w, h, ty, tx, cf.radius * h, ao_strength_now() / 100.0f,
                    cf.bias, (float)cf.samples, 0.0f, h > 720.0f ? h / 720.0f : 1.0f, ao_nudge(), 0, 0, 0 };
    const bool pair = ao_pair_wanted();
    if (pair) ao_readback(b, scene, "pre");
    mark(b, kSectCopy);
    bool ok = ao_pass(b, s_ao.occ, s_ao.a, d, c);   // the scene's metrics: its depth's pixels, the radius in them
    float cb[16];
    memcpy(cb, c, sizeof cb);
    cb[0] = 1.0f / aw; cb[1] = 1.0f / ah; cb[2] = (float)aw; cb[3] = (float)ah;   // the occlusion image's
    cb[11] = ah > 720 ? ah / 720.0f : 1.0f;
    cb[10] = 0.0f; ok = ok && ao_pass(b, s_ao.blur, s_ao.b, s_ao.a, cb);
    cb[10] = 1.0f; ok = ok && ao_pass(b, s_ao.blur, s_ao.a, s_ao.b, cb);
    ok = ok && ao_pass(b, comp, scene, s_ao.a, cb, d);
    mark(b, kSectAo);
    (ok ? s_ao.runs : s_ao.no_scene)++;
    if (pair) { ao_readback(b, scene, "post"); ao_readback_term(b, s_ao.a); }
}


extern const char* const kPresentVs;

// ---- beta.7 HDR H2: the highlights (docs/BETA7_HDR.md section 3) -------------------------------------------------
// With HDR output on (the runtime's window, or its offscreen test) and Settings > Display > HDR highlights above Off,
// the scene's highlights go above the paper white. The light comes from the game's own 16-bit float data: the final
// composite's tone curve -- 1 - 2^(-x) a channel, x its scene value times its exposure (and, in the dungeons'
// variant, its light falloff), whatever the variant -- is where the game compresses the scene's highlights into the
// 8-bit picture. So, after the composite:
//   1. the capture: the composite drawn once more by a variant of its own program, translated on this machine from
//      the game's and stopped at the tone curve (hl_transform: nothing of the game in our source), writing the scene's
//      luminance in the curve's own units -- x, Rec. 709's weights of its three channels' inputs: a saturated
//      mid-tone surface is no highlight -- into a 16-bit float image; and the composite's 8-bit picture copied (the
//      snapshot);
//   2. at the present, one pass of ours: below the knee (x 1.5: the castle front's brightest diffuse surfaces lie
//      under it, measured) the gain is exactly 1; above, the game's own curve given headroom P -- P(1 - e^(-x/P)),
//      blended in smoothly up to x 4 -- over the game's: the gain the picture is multiplied by. Only where the
//      finished picture is still the composite's (no HUD, menu or text drawn over it since), or that picture uniformly
//      darkened (a fade, a dark translucent panel: the highlights dimmed with it): elsewhere 1;
//   3. the runtime's encode multiplies the game's picture, decoded to linear light, by the gain (rsx_vk_bridge_present_
//      gain): the game's colours kept, one factor for the three channels; never under the host's overlays.
// Off, or HDR output off: nothing of it is made or run -- SDR and H1's output exactly as before. The variants'
// pipelines are made on a thread of their own: until one is ready its frames have no highlights (never a stall).
extern "C" int rsx_vulkan_backend_hdr_state(void);
extern "C" float rsx_vulkan_backend_hdr_headroom(void);
// the strength: 0 off (H1's output), 1 low, 2 medium, 3 high; -1: DOTHEROES_HDR_HIGHLIGHTS at first use
std::atomic<int> s_hl_level{ -1 };
int hl_level()
{
    int v = s_hl_level.load(std::memory_order_relaxed);
    if (v < 0) {
        const char* e = getenv("DOTHEROES_HDR_HIGHLIGHTS");
        const int d = !e || !*e ? 2 : !strcmp(e, "off") ? 0 : !strcmp(e, "low") ? 1 : !strcmp(e, "high") ? 3 : 2;
        int expect = -1;
        s_hl_level.compare_exchange_strong(expect, d);
        v = s_hl_level.load(std::memory_order_relaxed);
    }
    return v;
}
// each strength's headroom: the highest gain, the asymptote of the shoulder (the game's curve, its white at P)
float hl_peak(int level)
{
    static const float k[4] = { 1.0f, 1.6f, 2.2f, 3.0f };
    return k[level < 0 ? 0 : level > 3 ? 3 : level];
}
const float kHlKnee = 1.5f, kHlKneeEnd = 4.0f;
bool hl_test_output()
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_VK_HDR_TEST"); on = e && *e; }
    return on != 0;
}
bool hl_active() { return hl_level() > 0 && (rsx_vulkan_backend_hdr_state() != 0 || hl_test_output()); }
// DOTHEROES_HDR_HIGHLIGHTS_REPEAT=<n> (development, timing): the capture's and the gain's passes recorded n times a
// frame (the same result each time) -- their GPU cost the difference with n 1, over n - 1
int hl_repeat()
{
    static int n = -1;
    if (n < 0) { const char* e = getenv("DOTHEROES_HDR_HIGHLIGHTS_REPEAT"); n = e && atoi(e) > 1 ? atoi(e) : 1; }
    return n;
}

// The composite's translated program (the decompiler's text: one instruction a line, "{ float4 _v = (float4)(EXPR);
// ...; REG[N].MASK = _v.MASK; }") stopped at its tone curve: the line saturating 1 - e into the register whose x, y and
// z each last came from an exp2 -- the curve's 2^(-x) terms, red, green, blue -- with the constant read there 1.0; just
// before it, a return of the scene's luminance in the curve's units: Rec. 709's weights of -ln 2^(-x) a channel.
// Exactly one such line, or the program is left as it is (no highlights).
bool hl_transform(std::string& ps, const rsx_fp_constant_block& c, std::string* why)
{
    static const std::regex one_minus(
        R"(^\s*\{ float4 _v = \(float4\)\(\(-\(\(([hr])\[(\d+)\]\)\.xyzw\)\) \+ \(\(fp_constants\[(\d+)\]\)\.xxxx\)\); )"
        R"(_v = _rsx_pclamp\(_v, 0\.0, 1\.0\); ([hr])\[(\d+)\]\.xyz = _v\.xyz; \}\s*$)");
    static const std::regex dest(R"(([hr])\[(\d+)\]\.([xyzw]+) = _v\.[xyzw]+; \}\s*$)");
    std::vector<std::string> lines;
    for (size_t a = 0; a <= ps.size();) {
        size_t z = ps.find('\n', a);
        if (z == std::string::npos) z = ps.size();
        lines.push_back(ps.substr(a, z - a));
        a = z + 1;
    }
    int at = -1, found = 0;
    std::string reg;
    for (size_t i = 0; i < lines.size(); i++) {
        std::smatch m;
        if (!std::regex_match(lines[i], m, one_minus) || m[1] != m[4] || m[2] != m[5]) continue;
        const uint32_t n = (uint32_t)atoi(m[3].str().c_str());
        float one = 0.0f;
        if (n < c.count) memcpy(&one, c.values[n], 4);
        if (one != 1.0f) continue;
        bool ok = true;   // x, y, z each last written by an exp2
        for (char ch : std::string("xyz")) {
            bool seen = false;
            for (size_t j = i; j-- > 0 && !seen;) {
                std::smatch d;
                if (!std::regex_search(lines[j], d, dest) || d[1] != m[1] || d[2] != m[2] ||
                    d[3].str().find(ch) == std::string::npos) continue;
                seen = true;
                ok = ok && lines[j].find("exp2(") != std::string::npos;
            }
            ok = ok && seen;
        }
        if (!ok) continue;
        found++;
        at = (int)i;
        reg = m[1].str() + "[" + m[2].str() + "]";
    }
    if (found != 1) {
        if (why) *why = found ? "more than one tone curve" : "no tone curve of the composite's form";
        return false;
    }
    lines.insert(lines.begin() + at, "    return float4(-(0.2126 * log(max(" + reg + ".x, 1e-7)) + 0.7152 * log(max(" + reg +
                                     ".y, 1e-7)) + 0.0722 * log(max(" + reg + ".z, 1e-7))), 0.0, 0.0, 1.0);");
    ps.clear();
    for (size_t i = 0; i < lines.size(); i++) ps += lines[i] + (i + 1 < lines.size() ? "\n" : "");
    return true;
}

struct HlJob { uint64_t key; PipeState s; std::string vs, ps; };
std::mutex s_hlp_mu;
std::condition_variable s_hlp_cv;
std::deque<HlJob> s_hlp_jobs;
std::unordered_map<uint64_t, int> s_hlp_state;          // 1 being made, 2 made, -1 failed (s_hlp_mu)
std::unordered_map<uint64_t, VkPipeline> s_hlp_made;    // (s_hlp_mu)
std::unordered_map<uint64_t, Pipe> s_hlp;               // the render thread's: taken over once made
void hl_worker()
{
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    std::vector<uint32_t> words(262144);
    auto module = [&](const std::string& text, int stage) -> VkShaderModule {
        uint32_t nw = 0;
        char log[64];
        if (rsx_hlsl_to_spirv(text.c_str(), stage, words.data(), (uint32_t)words.size(), &nw, log, sizeof log) || !nw)
            return VK_NULL_HANDLE;
        VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        ci.codeSize = nw * 4u; ci.pCode = words.data();
        VkShaderModule m = VK_NULL_HANDLE;
        F.vkCreateShaderModule(D.device, &ci, nullptr, &m);
        return m;
    };
    for (;;) {
        HlJob j;
        {
            std::unique_lock<std::mutex> lk(s_hlp_mu);
            s_hlp_cv.wait(lk, [] { return !s_hlp_jobs.empty(); });
            j = std::move(s_hlp_jobs.front());
            s_hlp_jobs.pop_front();
        }
        VkShaderModule vsm = module(j.vs, RSX_SHADER_STAGE_VERTEX), fsm = module(j.ps, RSX_SHADER_STAGE_FRAGMENT);
        VkPipeline p = VK_NULL_HANDLE;
        if (vsm && fsm && make_pipeline(j.s, vsm, fsm, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
        if (vsm) F.vkDestroyShaderModule(D.device, vsm, nullptr);
        if (fsm) F.vkDestroyShaderModule(D.device, fsm, nullptr);
        std::lock_guard<std::mutex> lk(s_hlp_mu);
        s_hlp_state[j.key] = p ? 2 : -1;
        if (p) s_hlp_made[j.key] = p;
    }
}
const Pipe* hl_pipeline(uint64_t k, const PipeState& s0, const ProgParams& pp, const rsx_fp_constant_block& consts)
{
    auto it = s_hlp.find(k);
    if (it != s_hlp.end()) return it->second.p ? &it->second : nullptr;
    {
        std::lock_guard<std::mutex> g(s_hlp_mu);
        auto st = s_hlp_state.find(k);
        if (st != s_hlp_state.end()) {
            if (st->second == 1) return nullptr;   // still being made: this frame without highlights
            Pipe& P = s_hlp[k];
            P.p = st->second == 2 ? s_hlp_made[k] : VK_NULL_HANDLE;
            P.nconst = consts.count;
            if (!P.p) report_add("render: HDR highlights: a composite's variant could not be made -- no highlights there");
            return P.p ? &P : nullptr;
        }
    }
    std::string vs, ps, why;
    uint32_t nconst = 0;
    if (!programs_text(pp, vs, ps, &nconst) || nconst != consts.count || !hl_transform(ps, consts, &why)) {
        s_hlp[k].p = VK_NULL_HANDLE;
        char line[200];
        snprintf(line, sizeof line, "render: HDR highlights: a composite's program not used (%s) -- no highlights there",
                 why.empty() ? "not translated" : why.c_str());
        report_add(line);
        return nullptr;
    }
    static bool started = false;
    if (!started) { started = true; std::thread(hl_worker).detach(); }
    PipeState s = s0;
    s.nconst = nconst;
    std::lock_guard<std::mutex> g(s_hlp_mu);
    s_hlp_state[k] = 1;
    s_hlp_jobs.push_back({ k, s, std::move(vs), std::move(ps) });
    s_hlp_cv.notify_one();
    return nullptr;
}

// the images: the capture's 2^(-x) term and the snapshot at the display buffer's size, the gain handed to the runtime;
// those let go kept until no present can still read them
struct Hl {
    Img* e = nullptr; Img* snap = nullptr; Img* gain = nullptr;
    const Img* db = nullptr; uint32_t frame = ~0u;
    std::vector<std::pair<Img*, uint64_t>> old;
    uint64_t presents = 0, captures = 0, gained = 0;
    int said = 0;   // the strength last said in the log (0: off -- an SDR session says nothing)
    float said_peak = 0.0f;
} s_hl;
void hl_let_go(Img*& o)
{
    if (o) s_hl.old.push_back({ o, s_hl.presents });
    o = nullptr;
}
void hl_release_old(bool all)
{
    for (size_t i = 0; i < s_hl.old.size();)
        if (all || s_hl.presents >= s_hl.old[i].second + 3) {
            s_retired.push_back(s_hl.old[i].first);
            stats().n_retired++;
            s_hl.old[i] = s_hl.old.back();
            s_hl.old.pop_back();
        } else i++;
}

// 1: after the final composite (a post-effects draw into the frame's 8-bit target, sampling a 16-bit float one)
void hl_capture(Batch& b, const Rec* r, Img* t, Img* const* srcs, uint32_t sampled, const rsx_vertex_layout_plan& layout,
                VkDescriptorSet set, VkDeviceSize o_v, VkDeviceSize o_i, uint32_t n_draw, const VkViewport& v,
                const VkRect2D& sc)
{
    if (t->fmt != VK_FORMAT_R8G8B8A8_UNORM || t->gw != s_frame_gw || t->gh != s_frame_gh || !hl_active()) return;
    bool fp16 = false;
    for (uint32_t u = 0; u < 16; u++)
        fp16 = fp16 || ((sampled >> u & 1) && srcs[u] && srcs[u]->fmt == VK_FORMAT_R16G16B16A16_SFLOAT);
    if (!fp16) return;
    rsx_fp_constant_block fc;
    const Pipe* P = pipeline(r, layout, VK_FORMAT_R16_SFLOAT, &fc, false, true);
    if (!P) return;
    if (!s_hl.e || s_hl.e->w != t->w || s_hl.e->h != t->h) {
        hl_let_go(s_hl.e); hl_let_go(s_hl.snap); hl_let_go(s_hl.gain);
        s_hl.e = make_image(VK_FORMAT_R16_SFLOAT, t->w, t->h, 1, 2, true);
        s_hl.snap = make_image(VK_FORMAT_R8G8B8A8_UNORM, t->w, t->h, 1, 4, false);
        s_hl.gain = make_image(VK_FORMAT_R16_SFLOAT, t->w, t->h, 1, 2, true);
        if (!s_hl.e || !s_hl.snap || !s_hl.gain) { hl_let_go(s_hl.e); hl_let_go(s_hl.snap); hl_let_go(s_hl.gain); return; }
        for (Img* o : { s_hl.e, s_hl.snap, s_hl.gain }) { o->gw = t->gw; o->gh = t->gh; o->sc = t->sc; }
    }
    for (int rep = hl_repeat(); rep > 0; rep--) {
    access(b.cb, t, kCopySrc);
    access(b.cb, s_hl.snap, kCopyDst);
    VkImageCopy c = {};
    c.srcSubresource = c.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    c.extent = { t->w, t->h, 1 };
    F.vkCmdCopyImage(b.cb, t->img, layout_of(t), s_hl.snap->img, layout_of(s_hl.snap), 1, &c);
    s_hl.snap->written = 1;
    access(b.cb, s_hl.e, kAttach);
    VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rbi.renderPass = render_pass(VK_FORMAT_R16_SFLOAT); rbi.framebuffer = framebuffer(s_hl.e);
    rbi.renderArea = { { 0, 0 }, { s_hl.e->w, s_hl.e->h } };
    F.vkCmdBeginRenderPass(b.cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    F.vkCmdBindPipeline(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, P->p);
    F.vkCmdSetViewport(b.cb, 0, 1, &v);
    F.vkCmdSetScissor(b.cb, 0, 1, &sc);
    F.vkCmdSetStencilReference(b.cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    F.vkCmdSetDepthBias(b.cb, 0.0f, 0.0f, 0.0f);
    const float bc[4] = { 0, 0, 0, 0 };
    F.vkCmdSetBlendConstants(b.cb, bc);
    F.vkCmdBindDescriptorSets(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_pl, 0, 1, &set, 0, nullptr);
    F.vkCmdBindVertexBuffers(b.cb, 0, 1, &b.up.b, &o_v);
    F.vkCmdBindIndexBuffer(b.cb, b.up.b, o_i, VK_INDEX_TYPE_UINT32);
    F.vkCmdDrawIndexed(b.cb, n_draw, 1, 0, 0, 0);
    F.vkCmdEndRenderPass(b.cb);
    mark(b, kSectHdr);
    s_hl.e->written = 1;
    }
    s_hl.db = t;
    s_hl.frame = r->frame;
    s_hl.captures++;
}

// 2: the gain, at the present (the HUD drawn): the knee, the shoulder, the finished picture compared with the snapshot
const char* const kHlGainPs =
    "Texture2D    rsx_tex[16] : register(t0);\n"
    "SamplerState rsx_samp[16] : register(s0);\n"
    "cbuffer PSConstants : register(b1) { float4 fp_constants[1]; float4 fp_alpha; };\n"
    "struct VO { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "float4 main(VO i) : SV_TARGET0 {\n"
    "    const int3 p = int3((int2)i.pos.xy, 0);\n"
    "    const float P = fp_constants[0].x, k0 = fp_constants[0].y, k1 = fp_constants[0].z;\n"
    "    const float x = rsx_tex[0].Load(p).r;\n"   // the tone curve's input: the scene's luminance in its units
    "    if (x <= k0) return float4(1.0, 0.0, 0.0, 1.0);\n"
    "    const float t = 1.0 - exp(-x), tp = P * (1.0 - exp(-x / P));\n"
    "    const float g = k0 < 0.0 ? P : (t + (tp - t) * smoothstep(k0, k1, x)) / t;\n"
    "    const float3 s = rsx_tex[1].Load(p).rgb, d = rsx_tex[2].Load(p).rgb;\n"
    "    bool keep = all(abs(d - s) <= 0.5 / 255.0);\n"   // nothing drawn over the composite here
    "    const float sm = max(s.r, max(s.g, s.b)), dm = max(d.r, max(d.g, d.b));\n"
    "    if (!keep && sm > 16.0 / 255.0 && dm <= sm) keep = all(abs(d - s * (dm / sm)) <= 1.5 / 255.0);\n"   // a fade
    "    return float4(keep ? g : 1.0, 0.0, 0.0, 1.0);\n"
    "}\n";
VkPipeline s_hl_gain_pipe = VK_NULL_HANDLE;
bool s_hl_gain_failed = false;
VkPipeline hl_gain_pipeline()
{
    if (s_hl_gain_pipe || s_hl_gain_failed) return s_hl_gain_pipe;
    VkShaderModule vsm = spirv_module(kPresentVs, RSX_SHADER_STAGE_VERTEX);
    VkShaderModule fsm = spirv_module(kHlGainPs, RSX_SHADER_STAGE_FRAGMENT);
    PipeState ps = {};
    ps.kind = kPipeAsp; ps.rt = (uint32_t)VK_FORMAT_R16_SFLOAT; ps.df = (uint32_t)VK_FORMAT_UNDEFINED;
    ps.color_mask = 0xFFFFFFFFu;
    if (!vsm || !fsm || make_pipeline(ps, vsm, fsm, &s_hl_gain_pipe) != VK_SUCCESS || !s_hl_gain_pipe) {
        s_hl_gain_failed = true; s_hl_gain_pipe = VK_NULL_HANDLE;
        report_add("render: HDR highlights: the gain pass could not be made -- no highlights");
    }
    return s_hl_gain_pipe;
}
void hl_present(Batch& b, const Rec* r, Img* t, uint32_t fnw, uint32_t fnh)
{
    s_hl.presents++;
    const bool on = hl_active();
    const int level = on ? hl_level() : 0;
    float P = hl_peak(level);
    const float room = rsx_vulkan_backend_hdr_headroom();   // the display's peak over the paper white, 0: unknown
    if (room > 0.0f && P > room) P = room > 1.0f ? room : 1.0f;
    const int eff = on && P > 1.0f ? level : 0;   // what the setting does now (frames without a composite aside)
    if (s_hl.said != eff || (eff && P != s_hl.said_peak)) {
        char line[200];
        snprintf(line, sizeof line, "render: HDR highlights %s (strength %d, highest gain %.2f)", eff ? "on" : "off",
                 eff, eff ? P : 1.0f);
        report_add(line);
        fprintf(stderr, "[ppfx] %s\n", line);
        s_hl.said = eff;
        s_hl.said_peak = P;
    }
    const bool now = eff && s_hl.db == t && s_hl.frame == r->frame && s_hl.e && s_hl.gain && hl_gain_pipeline();
    if (!now) {
        rsx_vk_bridge_present_gain(VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, 0.0f, 0.0f, 1.0f);
        if (!on) { hl_let_go(s_hl.e); hl_let_go(s_hl.snap); hl_let_go(s_hl.gain); s_hl.db = nullptr; }
        hl_release_old(false);
        return;
    }
    hl_release_old(false);
    Img* g = s_hl.gain;
    static int flat = -1;   // DOTHEROES_HDR_HIGHLIGHTS_TEST=flat (tests): the highest gain wherever it may apply at all
    if (flat < 0) { const char* e = getenv("DOTHEROES_HDR_HIGHLIGHTS_TEST"); flat = e && !strcmp(e, "flat"); }
    const float c[8] = { P, flat ? -1.0f : kHlKnee, kHlKneeEnd, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    const VkDeviceSize o = upload(b, c, sizeof c);
    if (o == ~(VkDeviceSize)0 || b.sets >= kSets) {
        rsx_vk_bridge_present_gain(VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, 0, 0, 1);
        return;
    }
    VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = b.dp; dai.descriptorSetCount = 1; dai.pSetLayouts = &s_dsl;
    VkDescriptorSet set;
    if (F.vkAllocateDescriptorSets(D.device, &dai, &set) != VK_SUCCESS) {
        rsx_vk_bridge_present_gain(VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, 0, 0, 1);
        return;
    }
    b.sets++;
    VkDescriptorImageInfo ii[16], si[16];
    Img* srcs[16] = {};
    for (uint32_t u = 0; u < 16; u++) {
        ii[u] = { VK_NULL_HANDLE, s_dummy->view, sampled_layout() };
        si[u] = { s_dummy_smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    Img* in[3] = { s_hl.e, s_hl.snap, t };
    for (int u = 0; u < 3; u++) { ii[u].imageView = in[u]->view; srcs[u] = in[u]; access(b.cb, in[u], kSampled); }
    VkDescriptorBufferInfo bi[2] = { { b.up.b, o, sizeof c }, { b.up.b, o, sizeof c } };
    write_set(set, bi, ii, si, srcs);
    for (int rep = hl_repeat(); rep > 0; rep--) {
    for (int u = 0; u < 3; u++) access(b.cb, in[u], kSampled);
    access(b.cb, g, kAttach);
    VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rbi.renderPass = render_pass(VK_FORMAT_R16_SFLOAT); rbi.framebuffer = framebuffer(g);
    rbi.renderArea = { { 0, 0 }, { g->w, g->h } };
    F.vkCmdBeginRenderPass(b.cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    F.vkCmdBindPipeline(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_hl_gain_pipe);
    VkViewport v = { 0.0f, 0.0f, (float)g->w, (float)g->h, 0.0f, 1.0f };
    F.vkCmdSetViewport(b.cb, 0, 1, &v);
    VkRect2D sc = { { 0, 0 }, { g->w, g->h } };
    F.vkCmdSetScissor(b.cb, 0, 1, &sc);
    F.vkCmdSetStencilReference(b.cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    F.vkCmdSetDepthBias(b.cb, 0.0f, 0.0f, 0.0f);
    const float bc[4] = { 0, 0, 0, 0 };
    F.vkCmdSetBlendConstants(b.cb, bc);
    F.vkCmdBindDescriptorSets(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_pl, 0, 1, &set, 0, nullptr);
    F.vkCmdBindVertexBuffers(b.cb, 0, 1, &b.up.b, &o);
    F.vkCmdDraw(b.cb, 3, 1, 0, 0);
    F.vkCmdEndRenderPass(b.cb);
    mark(b, kSectHdr);
    g->written = 1;
    }
    access(b.cb, g, kSampled);   // the layout the runtime's encode reads it in
    rsx_vk_bridge_present_gain(g->view, layout_of(g), (float)fnw / (float)g->w, (float)fnh / (float)g->h, P);
    s_hl.gained++;
}

// beta.7 HDR H2 (development): DOTHEROES_HDR_CENSUS=<file> -- every post-effects draw into an 8-bit frame-size target
// that samples a 16-bit float target (the final composite) noted: its program (hash, structure), the units it samples
// and its constants, at first sight of each program and whenever its constants change (up to 40 sets a program). The
// game's own figures: read on this machine, never kept in git.
void hdr_census(const Rec* r, const Img* t, Img* const* srcs, uint32_t sampled, const rsx_fp_constant_block& fc)
{
    static FILE* f = nullptr;
    static int on = -1;
    if (on < 0) { const char* e = getenv("DOTHEROES_HDR_CENSUS"); on = e && *e && (f = fopen(e, "ab")) != nullptr; }
    if (!on || !r->fp || t->fmt != VK_FORMAT_R8G8B8A8_UNORM) return;
    bool fp16 = false;
    for (uint32_t u = 0; u < 16; u++) fp16 = fp16 || (srcs[u] && srcs[u]->fmt == VK_FORMAT_R16G16B16A16_SFLOAT);
    if (!fp16) return;
    static std::map<uint64_t, std::set<uint64_t>> seen;
    const uint64_t ch = fnv(fc.values, fc.count * 16u, 1469598103934665603ull);
    std::set<uint64_t>& s = seen[r->fp->hash];
    if (s.count(ch) || s.size() >= 40) return;
    s.insert(ch);
    std::string line;
    char b[200];
    snprintf(b, sizeof b, "composite frame %u t %.3f fp %016llX struct %016llX target %ux%u (guest %ux%u) set %zu units",
             r->frame, now_ns() / 1e9, (unsigned long long)r->fp->hash,
             (unsigned long long)rsx_fp_structural_hash(r->fp->bytes.data(), (uint32_t)r->fp->bytes.size(), 0),
             t->w, t->h, t->gw, t->gh, s.size());
    line = b;
    for (uint32_t u = 0; u < 16; u++)
        if ((sampled >> u & 1) && srcs[u]) {
            snprintf(b, sizeof b, " u%u:%s:%ux%u", u, srcs[u]->fmt == VK_FORMAT_R16G16B16A16_SFLOAT ? "f16" : "8",
                     srcs[u]->w, srcs[u]->h);
            line += b;
        }
    snprintf(b, sizeof b, " consts %u:", fc.count);
    line += b;
    for (uint32_t i = 0; i < fc.count; i++) {
        float v[4];
        memcpy(v, fc.values[i], 16);
        snprintf(b, sizeof b, " c%u=(%g,%g,%g,%g)", i, v[0], v[1], v[2], v[3]);
        line += b;
    }
    fprintf(f, "%s\n", line.c_str());
    fflush(f);
}

void draw(const Rec* r)
{
    Batch& b = batch(r->frame);
    const int pti = pt_pass(r);   // beta.7 G0
    wait_for(b, r);
    if (!s_bfull_redo) asp_describe_line(r);   // the post-effects path's draws, in the same description (a "ppfx" line)
    if (r->naclear && !s_bfull_redo) asp_clears(b, r);   // R6: the clears made before it (the game's, asp's)
    if (r->why) { unsupported(r, "no programs or vertex data"); return; }
    if (r->fp && skip_fp(r->fp->hash)) return;
    const State& st = r->st;
    const Surface& sf = st.surface;
    if (sf.color_target != 1 || sf.antialias) { unsupported(r, "MRT or antialiased target"); return; }
    const Raster& ra = st.raster;
    r7_unmodelled(ra, r->prim);
    if (ra.blend || ra.depth_test || ra.stencil_test || ra.alpha_test || ra.cull) {
        unsupported(r, "render state beyond PPFX's (blend, depth, stencil, alpha test, cull)");
        return;
    }
    uint32_t bpp = 0;
    const VkFormat rt = (VkFormat)surface_vkformat(sf.color_format, &bpp);
    const uint32_t W = sf.width, H = sf.height;
    if (!W || !H) { unsupported(r, "no clip"); return; }
    apply_handoffs(b, r);
    if (ao_on()) ao_before_ppfx(b, r);   // beta.7 G6b: the scene complete -- its occlusion, before the post-effects read it
    else if (s_ao.a || s_ao.b) ao_release();   // turned off: its images released
    Img* t = target_image(sf.color_location[0] ? 1u : 0u, sf.color_offset[0], rt, bpp, W, H);
    if (!t) { unsupported(r, "target image"); return; }
    // beta.7 G2: the depth of field's composite -- the draw into the frame's own target that samples it -- skipped
    // at strength 0 (only it: the game rebuilds the passes before it from the focus every few frames, so which of
    // them feed nothing else can't be known ahead; they cost about 0.1 ms on an RTX 3070 and keep running)
    bool is_dof = false;
    {
        const uint64_t tkey = akey(sf.color_location[0] ? 1u : 0u, sf.color_offset[0]);
        const uint32_t su = r->fp ? rsx_fp_texture_units(r->fp->bytes.data(), (uint32_t)r->fp->bytes.size()) : 0;
        for (uint32_t u = 0; u < 16 && !is_dof; u++)
            is_dof = (su >> u & 1) && st.samp[u].enable && akey(st.tex[u].location ? 1u : 0u, st.tex[u].offset) == tkey;
        is_dof = is_dof && t->gw == s_frame_gw && t->gh == s_frame_gh;
        if (is_dof && dof_now() == 0) { stats().n_dof_skipped++; return; }
    }
    if (sf.color_location[0]) { t->main_dirty = 1; t->guest_pitch = sf.color_pitch[0]; }   // R6: main memory: written back
    // the vertex layout and the vertices
    rsx_vertex_layout_plan layout;
    {
        uint32_t mask = 0xFFFFu;
        rsx_vp_input_analysis an = { 0xFFFFu, 0 };
        const uint32_t instrs = (uint32_t)r->vp->bytes.size() / 16;
        if (rsx_vp_analyze_inputs(r->vp->bytes.data(), instrs * 16u, &an) == (int)instrs && an.exact && an.input_mask)
            mask = an.input_mask;
        rsx_vertex_layout_plan_init(&layout, mask);
    }
    int indexed = 0;
    if (!rsx_vertex_topology_plan(r->prim, 0, &indexed)) { unsupported(r, "a primitive the engine does not rebuild"); return; }
    const uint32_t n = r->count;
    std::vector<rsx_vertex_ref> refs(n);
    for (uint32_t i = 0; i < n; i++) refs[i] = { r->first + i, 0 };
    rsx_vertex_fetch_plan plan;
    fetch_plan(&plan, r, layout);
    rsx_vertex_fetch_plan_prepare(&plan, refs.data(), n);
    std::vector<uint8_t> verts((size_t)n * layout.stride);
    if (!rsx_vertex_fetch_many(&plan, refs.data(), n, verts.data())) { unsupported(r, "vertex fetch"); return; }
    const uint32_t n_draw = indexed ? rsx_draw_engine_topology_index_count(r->prim, n, nullptr, 0) : n - n % 3;
    std::vector<uint32_t> idx(n_draw ? n_draw : 1);
    if (indexed) rsx_draw_engine_write_topology_indices(r->prim, n, nullptr, 0, nullptr, idx.data());
    else for (uint32_t i = 0; i < n_draw; i++) idx[i] = i;
    // the pipeline
    rsx_fp_constant_block fc;
    // the depth of field below full strength: the composite itself blends over the sharp frame it samples (the target
    // holds it as the draw begins), by its strength -- no pass after it (DOTHEROES_DOF_MIX=pass: the separate mix
    // pass, development)
    const int dof_sp = is_dof ? dof_now() : 100;
    const bool dof_fold = is_dof && dof_sp > 0 && dof_sp < 100 && dof_mix_folded();
    const Pipe* P = pipeline(r, layout, rt, &fc, dof_fold);
    if (!P) { unsupported(r, "pipeline"); return; }
    // constants: the vertex program's and the viewport epilogue; the fragment
    // program's buffered constants and the alpha/window slot
    const Viewport& vp = st.viewport;
    const float Wf = (float)W, Hf = (float)H;
    float xf[8] = { 1, 1, 1, 0, 0, 0, 0, 0 };
    if (vp.scale[0] != 0.0f || vp.offset[0] != 0.0f) {
        xf[0] = vp.scale[0] / (Wf * 0.5f);
        xf[1] = -(vp.scale[1] / (Hf * 0.5f));
        xf[2] = vp.scale[2];
        xf[4] = (vp.offset[0] - Wf * 0.5f) / (Wf * 0.5f);
        xf[5] = -((vp.offset[1] - Hf * 0.5f) / (Hf * 0.5f));
        xf[6] = vp.offset[2];
    }
    uint8_t vcb[512 * 16 + 32];
    memcpy(vcb, s_vc, 512 * 16);
    memcpy(vcb + 512 * 16, xf, sizeof xf);
    const uint32_t nslots = fc.count ? fc.count : 1u;
    std::vector<uint8_t> pcb((nslots + 1) * 16, 0);
    if (fc.count) memcpy(pcb.data(), fc.values, fc.count * 16u);
    {
        // alpha test off (checked above): no reference; the window: its
        // height and origin as cellGcmSetSurface sets them (bottom left,
        // pixel centres at half)
        float* alpha = (float*)(pcb.data() + nslots * 16);
        alpha[0] = 0.0f;
        alpha[1] = (float)(sf.height & 0xFFFu);
        alpha[2] = 0.0f;
        alpha[3] = t->sc;   // M11.2f: WPOS's scale (the host position / sc = the guest's)
    }
    // textures
    VkDescriptorImageInfo ii[16], si[16];
    const uint32_t sampled = rsx_fp_texture_units(r->fp->bytes.data(), (uint32_t)r->fp->bytes.size());
    Img* srcs[16] = {};
    std::string pdesc;   // beta.7 G0
    uint32_t disabled_read = 0;   // units the program reads that the game has disabled: the placeholder
    for (uint32_t u = 0; u < 16; u++) if ((sampled >> u & 1) && !st.samp[u].enable) disabled_read |= 1u << u;
    if (disabled_read) { stats().n_disabled_unit_draws++; stats().disabled_units.fetch_or(disabled_read); }
    for (uint32_t u = 0; u < 16; u++) {
        if (!(sampled >> u & 1) || !st.samp[u].enable) continue;
        const Texture& tx = st.tex[u];
        Img* src = nullptr;
        bool own = false;   // beta.7 G0: described
        auto it = s_targets.find(akey(tx.location ? 1u : 0u, tx.offset));
        if (it != s_targets.end() && it->second->written) src = it->second;
        if (src && src == t) {
            own = true;
            // its own target: a copy taken just before the draw
            Img*& snap = s_snap[std::make_tuple(t->fmt, t->w, t->h)];
            if (!snap) snap = make_image(t->fmt, t->w, t->h, 1, t->bpp, false);
            if (!snap) { unsupported(r, "snapshot image"); return; }
            access(b.cb, t, kCopySrc);
            access(b.cb, snap, kCopyDst);
            VkImageCopy c = {};
            c.srcSubresource = c.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            c.extent = { t->w, t->h, 1 };
            F.vkCmdCopyImage(b.cb, t->img, layout_of(t), snap->img, layout_of(snap), 1, &c);
            mark(b, kSectCopy);
            stats().n_snapshot_copies++;
            src = snap;
            stats().n_feedback++;
        }
        // beta.7 (#19): a reduced copy reads a scaled target through its area-filtered copy (the rule above)
        bool area = false;
        if (src && !own && src->sc > 1.0f && t->sc == 1.0f && area_on()) { src = area_copy(b, src); area = true; }
        s_bfull_tex = false;
        if (!src) src = static_texture(b, r, u, tx);
        if (!src && s_bfull_tex && s_bfull_retry) { s_bfull = true; return; }   // B-006: again in the next batch
        if (!src) {
            char why[200];
            snprintf(why, sizeof why, "unit %u at %u:%08X (format %02X %ux%u pitch %u) has no native source%s", u,
                     tx.location, tx.offset, tx.format, tx.width, tx.height, tx.pitch,
                     it != s_targets.end() ? " (a native image not yet written)" : "");
            unsupported(r, why);
            return;
        }
        srcs[u] = src;
        if (pti >= 0 && pt_describing()) {   // beta.7 G0
            char d[300];
            snprintf(d, sizeof d, " | u%u %s %u:%08X %s%s", u,
                     own ? "own (snapshot)" : it != s_targets.end() && it->second->written ? "target" : "static",
                     tx.location, tx.offset, img_desc(src).c_str(), area ? " (area copy)" : "");
            pdesc += d;
        }
    }
    if (pti >= 0) {   // beta.7 G0
        char d[300];
        snprintf(d, sizeof d, "target %u:%08X %s", sf.color_location[0], sf.color_offset[0], img_desc(t).c_str());
        std::lock_guard<std::mutex> g(s_pt_lock);
        if (s_pt[pti].desc.empty()) s_pt[pti].desc = d;
        if (pt_describing()) {
            char h[80];
            snprintf(h, sizeof h, "passmap frame %u pass %d fp %016llX ", r->frame, pti,
                     (unsigned long long)(r->fp ? r->fp->hash : 0));
            s_pt_map += std::string(h) + d + pdesc + "\n";
        }
    }
    // every sampled image in the layout it is read in, after its writes
    for (uint32_t u = 0; u < 16; u++) if (srcs[u]) access(b.cb, srcs[u], kSampled);
    for (uint32_t u = 0; u < 16; u++) {
        ii[u] = { VK_NULL_HANDLE, s_dummy->view, sampled_layout() };
        si[u] = { s_dummy_smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
        if (!srcs[u]) continue;
        ii[u].imageView = view_of(srcs[u], st.tex[u].remap & 0xFFFFu, st.tex[u].format);
        si[u].sampler = sampler(st.samp[u]);
    }
    // uploads
    const VkDeviceSize o_vc = upload(b, vcb, sizeof vcb), o_pc = upload(b, pcb.data(), pcb.size());
    const VkDeviceSize o_v = upload(b, verts.data(), verts.size(), 16), o_i = upload(b, idx.data(), idx.size() * 4, 16);
    if (o_vc == ~(VkDeviceSize)0 || o_pc == ~(VkDeviceSize)0 || o_v == ~(VkDeviceSize)0 || o_i == ~(VkDeviceSize)0 ||
        b.sets >= kSets) {
        if (s_bfull_retry) { s_bfull = true; return; }   // B-006: again in the next batch
        unsupported(r, "the batch is full");
        return;
    }
    VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = b.dp; dai.descriptorSetCount = 1; dai.pSetLayouts = &s_dsl;
    VkDescriptorSet set;
    if (F.vkAllocateDescriptorSets(D.device, &dai, &set) != VK_SUCCESS) { unsupported(r, "descriptor set"); return; }
    b.sets++;
    VkDescriptorBufferInfo bi[2] = { { b.up.b, o_vc, sizeof vcb }, { b.up.b, o_pc, pcb.size() } };
    write_set(set, bi, ii, si, srcs);   // B-008: the array and the units one by one
    // the draw. DOTHEROES_PPFX_HAZARD_TEST=1 (the synchronisation check's
    // negative control): before one draw in 5000, the target is copied twice
    // into a scratch image with no barrier between the copies -- a write
    // after write the validation layer must report
    static int hazard = -1;
    if (hazard < 0) { const char* e = getenv("DOTHEROES_PPFX_HAZARD_TEST"); hazard = e && *e == '1'; }
    if (hazard && stats().n_draws % 5000 == 4999) {
        static Img* scratch = nullptr;
        if (!scratch || scratch->fmt != t->fmt || scratch->w < t->w || scratch->h < t->h)
            scratch = make_image(t->fmt, t->w, t->h, 1, t->bpp, false);
        if (scratch) {
            access(b.cb, t, kCopySrc);
            access(b.cb, scratch, kCopyDst);
            VkImageCopy c = {};
            c.srcSubresource = c.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            c.extent = { t->w, t->h, 1 };
            F.vkCmdCopyImage(b.cb, t->img, layout_of(t), scratch->img, layout_of(scratch), 1, &c);
            F.vkCmdCopyImage(b.cb, t->img, layout_of(t), scratch->img, layout_of(scratch), 1, &c);
            report_add("render: hazard test: two copies into one image without a barrier");
        }
    }
    access(b.cb, t, kAttach);
    VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rbi.renderPass = render_pass(rt); rbi.framebuffer = framebuffer(t);
    rbi.renderArea = { { 0, 0 }, { t->w, t->h } };
    F.vkCmdBeginRenderPass(b.cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    F.vkCmdBindPipeline(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, P->p);
    if (P->dyn) gpl_dyn(b.cb, *P->ds);   // M9.2g: a linked pipeline's depth, stencil, cull and winding
    VkViewport v = { 0.0f, 0.0f, Wf * t->sc, Hf * t->sc, 0.0f, 1.0f };   // M11.2f: the guest's viewport at the target's scale
    F.vkCmdSetViewport(b.cb, 0, 1, &v);
    uint32_t sc[4];
    {
        uint32_t g[4];
        scissor_rect(st.scissor, t->gw, t->gh, g);
        scale_rect(t->sc, g, t->w, t->h, sc);
    }
    VkRect2D s = { { (int32_t)sc[0], (int32_t)sc[1] }, { sc[2], sc[3] } };
    F.vkCmdSetScissor(b.cb, 0, 1, &s);
    F.vkCmdSetStencilReference(b.cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);   // stencil off (checked above)
    F.vkCmdSetDepthBias(b.cb, 0.0f, 0.0f, 0.0f);
    // blend is off (checked above): the constant is not read -- the record's, as at every draw (issue #20); but the
    // depth of field's folded composite blends by it: its alpha is the composite's share, the strength
    float bc[4];
    blend_constants(st, bc);
    if (dof_fold) { bc[0] = bc[1] = bc[2] = 0.0f; bc[3] = dof_sp / 100.0f; }
    F.vkCmdSetBlendConstants(b.cb, bc);
    F.vkCmdBindDescriptorSets(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_pl, 0, 1, &set, 0, nullptr);
    F.vkCmdBindVertexBuffers(b.cb, 0, 1, &b.up.b, &o_v);
    F.vkCmdBindIndexBuffer(b.cb, b.up.b, o_i, VK_INDEX_TYPE_UINT32);
    occ_begin(b, r, t->sc);
    F.vkCmdDrawIndexed(b.cb, n_draw, 1, 0, 0, 0);
    occ_end(b);
    F.vkCmdEndRenderPass(b.cb);
    mark(b, pti >= 0 ? (Sect)(16 + pti) : kSectDraw);   // beta.7 G0
    if (dof_fold) stats().n_dof_mixed++;   // mixed by the composite's own blending
    if (is_dof && !dof_fold) {   // beta.7 G2: below full strength, mixed with the sharp frame it was drawn from
        const int sp = dof_sp;
        VkPipeline mp = sp > 0 && sp < 100 ? dofmix_pipeline(rt) : VK_NULL_HANDLE;
        if (mp) {
            access(b.cb, t, kAttach);
            F.vkCmdBeginRenderPass(b.cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            F.vkCmdBindPipeline(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, mp);
            const float k[4] = { 0.0f, 0.0f, 0.0f, sp / 100.0f };
            F.vkCmdSetBlendConstants(b.cb, k);
            F.vkCmdBindDescriptorSets(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_pl, 0, 1, &set, 0, nullptr);
            F.vkCmdDraw(b.cb, 3, 1, 0, 0);
            F.vkCmdEndRenderPass(b.cb);
            mark(b, kSectDraw);
            stats().n_dof_mixed++;
        }
    }
    t->written = 1;
    hdr_census(r, t, srcs, sampled, fc);   // beta.7 HDR H2 (development)
    if (!is_dof) hl_capture(b, r, t, srcs, sampled, layout, set, o_v, o_i, n_draw, v, s);   // beta.7 HDR H2
    b.records++;
    stats().n_draws++;
    frame_note(r, W, H);
    compare_after(b, r, t, W, H);
}

// R5's check of asp's native output: the native image asp's records drew
// and the engine's copy of the same surface at the same place in the stream
// (the handoff that brings it to PPFX), read back in the batch and compared
// when it is done -- the pixels that differ and the largest difference of a
// channel (in units of the format: 8-bit steps, or half-float bit patterns).
std::atomic<uint64_t> s_aspc_n{0}, s_aspc_equal{0}, s_aspc_px{0}, s_aspc_px_total{0}, s_aspc_maxd{0};
#ifndef DOTHEROES_NATIVE_RELEASE
void asp_compare(Batch& b, const Rec* r, Img* mine, Img* eng, uint32_t off)
{
    static int every = -1;
    if (every < 0) { const char* e = getenv("DOTHEROES_ASP_COMPARE"); every = e && *e ? atoi(e) : 1; }
    if (every <= 0 || r->frame % (uint32_t)every) return;
    const VkDeviceSize bytes = (VkDeviceSize)mine->w * mine->h * mine->bpp;
    if (!bytes || !mine->bpp) return;
    Buf a = rb_take(bytes), e = rb_take(bytes);
    if (!a.b || !e.b) return;
    VkBufferImageCopy c = {};
    c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    c.imageExtent = { mine->w, mine->h, 1 };
    access(b.cb, mine, kCopySrc);
    F.vkCmdCopyImageToBuffer(b.cb, mine->img, layout_of(mine), a.b, 1, &c);
    access(b.cb, eng, kCopySrc);
    F.vkCmdCopyImageToBuffer(b.cb, eng->img, layout_of(eng), e.b, 1, &c);
    mark(b, kSectReadback);
    const uint32_t w = mine->w, h = mine->h, bpp = mine->bpp, frame = r->frame;
    const VkFormat f = mine->fmt;
    const uint64_t seq = r->seq;
    b.done.push_back([a, e, bytes, w, h, bpp, frame, f, seq, off] {
        const bool half = f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_R16G16_SFLOAT;
        uint64_t px = 0, maxd = 0;
        for (VkDeviceSize i = 0; i < bytes; i += bpp) {
            if (!memcmp(a.p + i, e.p + i, bpp)) continue;
            px++;
            if (half) for (uint32_t k = 0; k + 2 <= bpp; k += 2) {
                const int x = *(const uint16_t*)(a.p + i + k), y = *(const uint16_t*)(e.p + i + k);
                const uint64_t d = (uint64_t)(x > y ? x - y : y - x);
                if (d > maxd) maxd = d;
            } else for (uint32_t k = 0; k < bpp; k++) {
                const int x = a.p[i + k], y = e.p[i + k];
                const uint64_t d = (uint64_t)(x > y ? x - y : y - x);
                if (d > maxd) maxd = d;
            }
        }
        s_aspc_n++;
        if (!px) s_aspc_equal++;
        s_aspc_px += px; s_aspc_px_total += (uint64_t)w * h;
        uint64_t m = s_aspc_maxd.load();
        while (maxd > m && !s_aspc_maxd.compare_exchange_weak(m, maxd)) {}
        static int said = 0;
        if (px && (said < 16 || (px > 1000 && said < 80))) {
            said++;
            char line[200];
            snprintf(line, sizeof line, "asp compare: frame %u target %08X %ux%u: %llu of %u pixels differ, largest %llu",
                     frame, off, w, h, (unsigned long long)px, w * h, (unsigned long long)maxd);
            report_add(line);
        }
        static long long from = -2;
        if (from == -2) { const char* e = getenv("DOTHEROES_ASP_DUMP_FROM"); from = e && *e ? atoll(e) : 0; }
        if (px > 1000 && (long long)frame >= from && s_dump[0] && s_dumped++ < 6) {
            dump("asp-native", frame, seq, off, a.p, (size_t)bytes, w, h, f);
            dump("asp-engine", frame, seq, off, e.p, (size_t)bytes, w, h, f);
        }
        std::lock_guard<std::mutex> g(s_cmp_lock);
        s_rb_pool.emplace(a.n, a); s_rb_pool.emplace(e.n, e);
    });
}
#endif  // DOTHEROES_NATIVE_RELEASE

// ---- R5: asp's draws (DOTHEROES_ASP_NATIVE=1, development) -----------------------------------
// asp's records drawn natively: its colour and depth targets in the native
// registries, its vertices, indices and textures read from guest memory on
// this thread (docs/NATIVE_R5.md section 4). The engine draws them too until
// asp's writers are bypassed.

int asp_native()
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("DOTHEROES_ASP_NATIVE"); on = e && *e == '1'; }
    return on;
}

// A fast 64-bit hash of guest bytes (the shape of xxHash64's lanes)
uint64_t fast_hash(const uint8_t* p, size_t n, uint64_t seed)
{
    const uint64_t P1 = 11400714785074694791ull, P2 = 14029467366897019727ull;
    auto rotl = [](uint64_t x, int r) { return (x << r) | (x >> (64 - r)); };
    uint64_t a = seed + P1 + P2, b = seed + P2, c = seed, d = seed - P1;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w[4]; memcpy(w, p + i, 32);
        a = rotl(a + w[0] * P2, 31) * P1; b = rotl(b + w[1] * P2, 31) * P1;
        c = rotl(c + w[2] * P2, 31) * P1; d = rotl(d + w[3] * P2, 31) * P1;
    }
    uint64_t h = rotl(a, 1) + rotl(b, 7) + rotl(c, 12) + rotl(d, 18) + n;
    for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, p + i, 8); h ^= rotl(w * P2, 31) * P1; h = rotl(h, 27) * P1 + P2; }
    for (; i < n; i++) { h ^= p[i] * P1; h = rotl(h, 11) * P2; }
    return h;
}

// Guest memory as the vertex fetch reads it: local (location 0) or main
const uint8_t* guest_ptr_live(void*, uint32_t location, uint32_t offset, uint32_t n)
{
    const uint32_t ea = cellGcmResolveLocated(location == 0, offset);
    if (!ea || (uint64_t)ea + n > 0xE0000000ull) return nullptr;
    return vm_base + ea;
}

std::unordered_map<uint64_t, Img*> s_depths;   // asp's depth surfaces by address
VkFormat s_d24s8 = VK_FORMAT_UNDEFINED;

// One host depth format for every guest depth surface: D24_UNORM_S8_UINT,
// the guest's own Z24S8 (a Z16 surface's polygon offset scaled to its 2^-16
// steps where the bias is set), D32_SFLOAT_S8_UINT where the device has no
// D24. The old engine's choice (rsx_vulkan_backend.c) was D32_SFLOAT first,
// so that asp's depth tests resolved exactly as the engine's: kept as
// DOTHEROES_PPFX_DEPTH_D32=1. A float surface's constant depth bias grows
// with the largest depth in the primitive (Vulkan's r = 2^(e - 23)), the
// RSX's and a D24 surface's is one 2^-24 step: once the depth clamp the game
// enables (z min/max control 0x11) stops clipping at the near plane, the
// castle's shadow-map floor triangles reach depths far past 1, and their
// polygon offset pushed them behind the walls -- the hall's pillars lost
// their shadow (2026-11-09; RPCS3's map, D24, matched the clipped one).
VkFormat depth_vkformat(uint32_t depth_format)
{
    (void)depth_format;
    if (s_d24s8 == VK_FORMAT_UNDEFINED) {
        const char* e = getenv("DOTHEROES_PPFX_DEPTH_D32");
        const bool d32 = e && *e == '1';
        const VkFormat cand[] = { d32 ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_D24_UNORM_S8_UINT,
                                  d32 ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT };
        for (VkFormat c : cand) {
            VkFormatProperties fp;
            F.GetPhysicalDeviceFormatProperties(D.phys, c, &fp);
            if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
                (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) &&
                (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) { s_d24s8 = c; break; }
        }
        if (s_d24s8 == VK_FORMAT_UNDEFINED) s_d24s8 = VK_FORMAT_D24_UNORM_S8_UINT;
        char line[160];
        snprintf(line, sizeof line, "render: depth surfaces as %s%s", s_d24s8 == VK_FORMAT_D24_UNORM_S8_UINT ? "D24_UNORM_S8"
                 : "D32_SFLOAT_S8", s_d24s8 == VK_FORMAT_D32_SFLOAT_S8_UINT && !d32 ? " (the device has no D24: float bias)" : "");
        report_add(line);
    }
    return s_d24s8;
}

// The constant depth bias's unit on a D24 surface: the RSX's 2^-24 everywhere
// but NVIDIA, whose unit is twice it (RPCS3, VKDraw.cpp); asked once.
bool nvidia_d24_bias_half()
{
    static int half = -1;
    if (half < 0) {
        const char* e = getenv("DOTHEROES_PPFX_BIAS_NV");
        VkPhysicalDeviceProperties p = {};
        F.GetPhysicalDeviceProperties(D.phys, &p);
        half = p.vendorID == 0x10DEu && !(e && *e == '0');
    }
    return half == 1;
}

// sc < 0: the policy's scale (target_scale); else the colour target's, which the depth must match
Img* depth_image(uint32_t loc, uint32_t off, VkFormat fmt, uint32_t w, uint32_t h, float sc = -1.0f)
{
    Img*& o = s_depths[akey(loc, off)];
    if (sc < 0.0f) sc = o && o->depth_only ? shadow_scale(loc, w, h) : target_scale(loc, w, h);
    if (o && (o->fmt != fmt || o->gw < w || o->gh < h || o->sc != sc)) { s_retired.push_back(o); stats().n_retired++; o = nullptr; }
    if (!o) {
        o = make_depth_image(fmt, sdim(w, sc), sdim(h, sc));
        if (o) { o->gw = w; o->gh = h; o->sc = sc; }
    }
    return o;
}

// A texture asp samples from guest memory (static, mostly: DXT and
// swizzled ones), cached by its description and checked against the guest
// bytes by a hash once a frame
struct GuestTex { Img* img; uint64_t hash; uint32_t frame; uint64_t prompt = 0, psig = 0; };   // M11.2g: prompt, its style
uint64_t range_hash(const uint8_t* p, uint32_t len, const Rec* r);
std::unordered_map<uint64_t, GuestTex> s_gtex;

Img* guest_texture_live(Batch& b, const Rec* r, const Texture& t)
{
    // M11.1: a cube map too -- six faces, each its own whole mip chain, 128-byte aligned (rsx_texture_layout.h);
    // before, every draw sampling one was not rendered (docs/M11_PLAN.md section 15)
    const bool cube = t.cubemap && t.width && t.width == t.height;
    if ((t.cubemap && !cube) || t.dimension == 3) return nullptr;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const uint32_t nlv = rsx_texture_mip_chain(t.format, t.width, t.height, t.mipmap, t.pitch, lv);
    if (!nlv) return nullptr;
    const uint32_t face = cube ? rsx_texture_cube_face_stride(t.format, t.width, t.height, t.mipmap, t.pitch) : 0;
    const uint32_t layers = cube ? 6u : 1u;
    const uint32_t bytes = cube ? face * 6u : lv[nlv - 1].offset + lv[nlv - 1].tl.face_bytes;
    const uint32_t ea = cellGcmResolveLocated(t.location == 0, t.offset);
    if (!ea || (uint64_t)ea + bytes > 0xE0000000ull || bytes > (64u << 20)) return nullptr;
    const uint32_t key[] = { t.location, t.offset, t.format, t.width, t.height, nlv, t.pitch, layers };
    const uint64_t k = fnv(key, sizeof key);
    GuestTex& g = s_gtex[k];
    if (g.img && g.frame == r->frame && !r7_on()) return g.img;   // R7: every use asks the range's hash (below)
    const uint64_t h = range_hash(vm_base + ea, bytes, r) ^ k;
    // M11.2g: one of the game's prompt textures is also made again when the prompts' style or bindings change
    if (g.img && g.hash == h && (!g.prompt || g.psig == prompt_sig())) { g.frame = r->frame; return g.img; }
    uint32_t bpp;
    VkFormat vf = be_vkformat(texfmt_be(lv[0].tl.fmt), &bpp);
    if (vf == VK_FORMAT_UNDEFINED) return nullptr;
    std::vector<std::vector<uint8_t>> plv;   // M11.2g: the prompt texture's levels as the player sees them (RGBA)
    {
        const uint32_t bc = vf == VK_FORMAT_BC1_RGBA_UNORM_BLOCK ? 1 : vf == VK_FORMAT_BC2_UNORM_BLOCK ? 2
                          : vf == VK_FORMAT_BC3_UNORM_BLOCK ? 3 : 0;
        if (g.hash != h) g.prompt = bc && !cube ? prompt_texture_id(bc, t.width, t.height, vm_base + ea + lv[0].offset,
                                                                    lv[0].tl.face_bytes) : 0;
        if (g.prompt) {
            g.psig = prompt_sig();
            if (prompt_texture_patch(g.prompt, bc, t.width, t.height, nlv, vm_base + ea + lv[0].offset, plv)) {
                vf = VK_FORMAT_R8G8B8A8_UNORM;
                bpp = 4;
            }
        }
    }
    if (g.img && (g.img->fmt != vf || g.img->w != t.width || g.img->h != t.height || g.img->levels != nlv ||
                  g.img->layers != layers)) {
        s_retired.push_back(g.img); g.img = nullptr;
    }
    if (!g.img) {
        if (!(g.img = make_image(vf, t.width, t.height, nlv, bpp, false, layers))) return nullptr;
        // M11.1b: the texture kinds B-002 and B-004 changed, each new one logged for the map sweep's regression check
        // (tests/map_sweep.py: which maps draw them) -- the tests' compile log only
        if (compile_log() && (cube || ((t.format & 0x20u) && nlv > 1)))
            fprintf(stderr, "[vk-texture] t=%.3f %s %ux%u levels %u format %02X at %u:%08X\n", compile_clock(),
                    cube ? "cube" : "linear-mipmapped", t.width, t.height, nlv, t.format, t.location, t.offset);
    }
    access(b.cb, g.img, kCopyDst);
    std::vector<uint8_t> dec;
    for (uint32_t f = 0; f < layers; f++)
    for (uint32_t m = 0; m < nlv; m++) {
        const rsx_tex_layout* tl = &lv[m].tl;
        if (!plv.empty()) dec.swap(plv[m]);   // M11.2g: the prompts drawn in (RGBA, the level's own size)
        else {
        dec.assign((size_t)tl->dst_row_bytes * tl->rows, 0);
        rsx_texture_decode(dec.data(), tl->dst_row_bytes, vm_base + ea + f * face + lv[m].offset, lv[m].w, lv[m].h, tl,
                           rsx_texture_argb_is_rgba());
        }
        // DOTHEROES_CUBE_DUMP=<dir> (a diagnostic, M11.1b B-008): each cube face's levels as decoded, before upload --
        // cube_<location>_<offset>_f<face>_l<level>_<w>x<h>.rgba (the upload's own bytes) -- once a cube and place
        if (cube && bpp == 4) {
            static const char* cd = getenv("DOTHEROES_CUBE_DUMP");
            static std::unordered_set<uint64_t> said;
            if (cd && *cd && said.insert(k ^ ((uint64_t)f << 56) ^ ((uint64_t)m << 48)).second) {
                char path[600];
                snprintf(path, sizeof path, "%s/cube_%u_%08X_f%u_l%u_%ux%u.rgba", cd, t.location, t.offset, f, m, lv[m].w,
                         lv[m].h);
                if (FILE* df = fopen(path, "wb")) { fwrite(dec.data(), 1, dec.size(), df); fclose(df); }
                if (f == 0 && m == 0)
                    fprintf(stderr, "[cube-dump] %u:%08X ea %08X face stride %u, %u levels, format %02X pitch %u, "
                            "row bytes %u (vk format %d)\n", t.location, t.offset, ea, face, nlv, t.format, t.pitch,
                            tl->dst_row_bytes, (int)vf);
            }
        }
        const VkDeviceSize at = upload(b, dec.data(), dec.size(), 16);
        if (at == ~(VkDeviceSize)0) { g.frame = ~0u; s_bfull_tex = true; return nullptr; }   // the batch is full (B-006)
        VkBufferImageCopy c = {};
        c.bufferOffset = at; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m, f, 1 };
        c.imageExtent = { lv[m].w, lv[m].h, 1 };
        F.vkCmdCopyBufferToImage(b.cb, b.up.b, g.img->img, layout_of(g.img), 1, &c);
    }
    mark(b, kSectCopy);
    g.img->written = 1;
    g.hash = h; g.frame = r->frame;
    stats().n_static_textures++;
    return g.img;
}

// asp's clears before a draw, each on the surface it was made with
void asp_clears(Batch& b, const Rec* r)
{
    for (uint32_t i = 0; i < r->naclear; i++) {
        const Rec::AspClear& k = r->aclear[i];
        const Surface& sf = k.surface;
        if (!sf.width || !sf.height) continue;
        if ((k.mask & 0xF0u) && sf.color_target) {
            uint32_t bpp = 0;
            const VkFormat rt = (VkFormat)surface_vkformat(sf.color_format, &bpp);
            Img* t = target_image(sf.color_location[0] ? 1u : 0u, sf.color_offset[0], rt, bpp, sf.width, sf.height);
            if (t) {
                VkClearColorValue cv;
                const bool flt = rt == VK_FORMAT_R16G16B16A16_SFLOAT || rt == VK_FORMAT_R32G32B32A32_SFLOAT;
                if (flt) for (int j = 0; j < 4; j++) cv.float32[j] = k.rgba[j];
                else { cv.float32[0] = (k.argb >> 16 & 0xFF) / 255.0f; cv.float32[1] = (k.argb >> 8 & 0xFF) / 255.0f;
                       cv.float32[2] = (k.argb & 0xFF) / 255.0f; cv.float32[3] = (k.argb >> 24) / 255.0f; }
                access(b.cb, t, kCopyDst);
                VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                F.vkCmdClearColorImage(b.cb, t->img, layout_of(t), &cv, 1, &rg);
                t->written = 1; t->asp_frame = r->frame + 1;
            }
        }
        if ((k.mask & 0x03u) && sf.depth_format) {
            const VkFormat df = depth_vkformat(sf.depth_format);
            const uint32_t dloc = sf.depth_location ? 1u : 0u;   // beta.7 G6: a depth-only surface's, the shadow rule
            Img* d = depth_image(dloc, sf.depth_offset, df, sf.width, sf.height,
                                 sf.color_target ? -1.0f : shadow_scale(dloc, sf.width, sf.height));
            if (d) {
                VkClearDepthStencilValue dv = { k.depth / 16777215.0f, k.stencil };
                access(b.cb, d, kCopyDst);
                VkImageSubresourceRange rg = { (VkImageAspectFlags)((k.mask & 1u ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                                               (k.mask & 2u && has_stencil(df) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)), 0, 1, 0, 1 };
                if (rg.aspectMask) F.vkCmdClearDepthStencilImage(b.cb, d->img, layout_of(d), &dv, 1, &rg);
                d->written = 1;
            }
        }
        mark(b, kSectOther);
        stats().n_asp_clears++;
    }
}

// The describe's end of frame (a diagnostic): every colour target this
// renderer holds, copied out as the next frame's first draw arrives -- the
// targets' contents at the end of the described frame, as RPCS3 writes them
// back to guest memory with its "Write Color Buffers" -- into the dump
// directory: tgt_<location>_<offset>_<w>x<h>_<vk format>_<bytes a texel>_f<frame>.bin, rows tight.
void dump_targets(uint32_t frame)
{
    Batch& b = batch(frame + 1);
    struct One { Buf buf; uint64_t key; uint32_t w, h, bpp, fmt; };
    std::vector<One> all;
    for (auto& kv : s_targets) {
        Img* t = kv.second;
        if (!t || !t->written || !t->w || !t->h || !t->bpp) continue;
        One o; o.key = kv.first; o.w = t->w; o.h = t->h; o.bpp = t->bpp; o.fmt = (uint32_t)t->fmt;
        if (!make_buffer(o.buf, (VkDeviceSize)t->w * t->h * t->bpp, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) continue;
        access(b.cb, t, kCopySrc);
        VkBufferImageCopy c = {};
        c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        c.imageExtent = { t->w, t->h, 1 };
        F.vkCmdCopyImageToBuffer(b.cb, t->img, layout_of(t), o.buf.b, 1, &c);
        all.push_back(o);
    }
    // and every depth surface: its depth aspect, 4 bytes a texel (D32_SFLOAT:
    // a float; D24: the 24 bits in a word), as dep_..., the format number its own
    for (auto& kv : s_depths) {
        Img* t = kv.second;
        if (!t || !t->written || !t->w || !t->h) continue;
        One o; o.key = kv.first | 1ull << 63; o.w = t->w; o.h = t->h; o.bpp = 4; o.fmt = (uint32_t)t->fmt;
        if (!make_buffer(o.buf, (VkDeviceSize)t->w * t->h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) continue;
        access(b.cb, t, kCopySrc);
        VkBufferImageCopy c = {};
        c.imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
        c.imageExtent = { t->w, t->h, 1 };
        F.vkCmdCopyImageToBuffer(b.cb, t->img, layout_of(t), o.buf.b, 1, &c);
        all.push_back(o);
    }
    mark(b, kSectReadback);
    const std::string dir = s_dump;
    b.done.push_back([all, dir, frame] {
        for (const One& o : all) {
            char path[700];
            snprintf(path, sizeof path, "%s/%s_%u_%08X_%ux%u_%u_%u_f%u.bin", dir.c_str(), o.key >> 63 ? "dep" : "tgt",
                     (uint32_t)(o.key >> 32) & 0x7FFFFFFFu, (uint32_t)o.key, o.w, o.h, o.fmt, o.bpp, frame);
            if (FILE* f = fopen(path, "wb")) { fwrite(o.buf.p, 1, (size_t)o.w * o.h * o.bpp, f); fclose(f); }
            F.vkDestroyBuffer(D.device, o.buf.b, nullptr);
            F.vkFreeMemory(D.device, o.buf.m, nullptr);
        }
    });
}

// DOTHEROES_ASP_DESCRIBE_FRAME=<frame> (a diagnostic): a line per asp draw
// of that frame -- what it draws with -- into the dump directory, and each
// program it draws with, once (fp_<hash>.bin, vp_<hash>.bin: the bytes as
// recorded). =trigger: the frame after the one in which a drive script's
// `touch describe.trigger` (the run directory) is seen, and again for each
// later touch -- a frame number differs from run to run.
void asp_describe_line(const Rec* r)
{
    static long long want = -2;
    static int trigger = 0;
    static uint32_t polled = ~0u;
    static FILE* f = nullptr;
    if (want == -2) {
        const char* e = getenv("DOTHEROES_ASP_DESCRIBE_FRAME");
        trigger = e && !strcmp(e, "trigger");
        want = e && *e && !trigger ? atoll(e) : -1;
    }
    if (trigger && r->frame != polled) {   // once a frame: is there a new trigger?
        polled = r->frame;
        if (FILE* t = fopen("describe.trigger", "rb")) {
            fclose(t);
            remove("describe.trigger");
            if (want < (long long)r->frame) want = (long long)r->frame + 1;
        }
    }
    if (want < 0 || (long long)r->frame != want || !s_dump[0]) {
        if (f && (long long)r->frame > want) {
            fclose(f); f = nullptr;
            dump_targets((uint32_t)want);   // the described frame's targets, as it left them
            if (!trigger) want = -1;
        }
        return;
    }
    if (!f) {
        char path[600];
        snprintf(path, sizeof path, "%s/describe_f%u.txt", s_dump, r->frame);
        if (!(f = fopen(path, "w"))) { want = -1; return; }
    }
    {   // the programs, once each
        static std::unordered_set<uint64_t> dumped;
        const Blob* progs[2] = { r->fp.get(), r->vp.get() };
        for (int k = 0; k < 2; k++) {
            const Blob* bl = progs[k];
            if (!bl || !dumped.insert(bl->hash ^ (uint64_t)k).second) continue;
            char path[600];
            snprintf(path, sizeof path, "%s/%s_%016llx.bin", s_dump, k ? "vp" : "fp", (unsigned long long)bl->hash);
            if (FILE* pf = fopen(path, "wb")) { fwrite(bl->bytes.data(), 1, bl->bytes.size(), pf); fclose(pf); }
        }
    }
    const State& st = r->st;
    const Raster& ra = st.raster;
    fprintf(f, "%llu%s prim %u n %u v %u | tgt %08X fmt %u dz %08X | vp %016llx | fp %016llx ctl %08X | blend %u %X/%X %X/%X eq %X/%X | alpha %u %X %u | "
               "depth %u/%u %X | stencil %u %X ref %u mask %X/%X ops %X/%X/%X | cull %u %X | cmask %08X | bc %08X/%08X | zmm %X vz %g..%g x%g+%g | clears %u | tex",
            (unsigned long long)r->seq, r->kind == kAspDraw ? "" : " ppfx", r->prim, r->count, r->vcount,
            st.surface.color_offset[0], st.surface.color_format,
            st.surface.depth_offset, r->vp ? (unsigned long long)r->vp->hash : 0ull,
            r->fp ? (unsigned long long)r->fp->hash : 0ull, fp_control(st.fp), ra.blend, ra.blend_sf_rgb, ra.blend_df_rgb,
            ra.blend_sf_a, ra.blend_df_a, ra.blend_eq_rgb, ra.blend_eq_a, ra.alpha_test, ra.alpha_func, ra.alpha_ref,
            ra.depth_test, ra.depth_write, ra.depth_func, ra.stencil_test, ra.stencil_func, ra.stencil_ref, ra.stencil_func_mask,
            ra.stencil_write_mask, ra.stencil_fail, ra.stencil_zfail, ra.stencil_zpass, ra.cull, ra.cull_face, ra.color_mask,
            ra.blend_color, ra.blend_color2, ra.zminmax, st.viewport.zmin, st.viewport.zmax, st.viewport.scale[2], st.viewport.offset[2], r->naclear);
    for (uint32_t u = 0; u < 16; u++)
        if (st.samp[u].enable) fprintf(f, " %u:%02X@%08X", u, st.tex[u].format, st.tex[u].offset);
    fprintf(f, "\n");
    {   // the vertex constants this draw uses, as this thread holds them
        char path[600];
        snprintf(path, sizeof path, "%s/vc_%llu.bin", s_dump, (unsigned long long)r->seq);
        if (FILE* vf = fopen(path, "wb")) { fwrite(s_vc, 1, sizeof s_vc, vf); fclose(vf); }
    }
    {   // the vertex bytes: from the lowest enabled input's offset, stride x the vertex count (vtx_<seq>.bin)
        uint32_t lo = ~0u, loc = 0, stride = 0;
        for (uint32_t i = 0; i < 16; i++) {
            const VertexInput& v = st.vin[i];
            if (v.size && (v.offset & 0x7FFFFFFFu) < lo) { lo = v.offset & 0x7FFFFFFFu; loc = v.location; stride = v.stride; }
        }
        const uint64_t bytes = (uint64_t)stride * r->vcount;
        const uint32_t ea = lo != ~0u ? cellGcmResolveLocated(loc == 0, lo) : 0;
        if (ea && bytes && bytes <= (8u << 20) && (uint64_t)ea + bytes <= 0xE0000000ull) {
            char path[600];
            snprintf(path, sizeof path, "%s/vtx_%llu.bin", s_dump, (unsigned long long)r->seq);
            if (FILE* vf = fopen(path, "wb")) { fwrite(vm_base + ea, 1, (size_t)bytes, vf); fclose(vf); }
        }
    }
    // the details: vertex inputs (size, type, stride, location, offset) and textures
    fprintf(f, "  vin");
    for (uint32_t i = 0; i < 16; i++) {
        const VertexInput& v = st.vin[i];
        if (v.size) fprintf(f, " %u:%ux%u/%u@%u:%08X", i, v.size, v.type, v.stride, v.location, v.offset);
    }
    fprintf(f, "\n");
    for (uint32_t u = 0; u < 16; u++) {
        if (!st.samp[u].enable) continue;
        const Texture& x = st.tex[u];
        const Sampler& s = st.samp[u];
        {   // the texture's guest bytes, once: tex_<offset>_<format>_<w>x<h>_<levels>.bin
            static std::unordered_set<uint64_t> seen;
            const uint64_t k = (uint64_t)x.offset << 24 ^ (uint64_t)x.format << 16 ^ (uint64_t)x.width << 32 ^ x.height ^
                               (uint64_t)x.location << 63;
            rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
            const uint32_t nlv = !x.cubemap && x.dimension != 3 ?
                rsx_texture_mip_chain(x.format, x.width, x.height, x.mipmap, x.pitch, lv) : 0;
            const uint32_t bytes = nlv ? lv[nlv - 1].offset + lv[nlv - 1].tl.face_bytes : 0;
            const uint32_t ea = cellGcmResolveLocated(x.location == 0, x.offset);
            if (nlv && ea && bytes <= (16u << 20) && (uint64_t)ea + bytes <= 0xE0000000ull && seen.insert(k).second) {
                char path[600];
                snprintf(path, sizeof path, "%s/tex_%08X_%02X_%ux%u_%u.bin", s_dump, x.offset, x.format, x.width, x.height, nlv);
                if (FILE* tf = fopen(path, "wb")) { fwrite(vm_base + ea, 1, bytes, tf); fclose(tf); }
            }
        }
        fprintf(f, "  tex%u fmt %02X %ux%u mips %u remap %08X loc %u pitch %u | min %u mag %u signed %X urm %u gamma %X wrap %u/%u"
                   " | lod %u-%u bias %X aniso %u\n",
                u, x.format, x.width, x.height, x.mipmap, x.remap, x.location, x.pitch, s.min_filter, s.mag_filter,
                s.filter_signed, s.unsigned_remap, s.gamma, s.wrap_s, s.wrap_t, s.min_lod, s.max_lod, s.bias, s.max_aniso);
    }
    for (uint32_t i = 0; i < r->naclear; i++)
        fprintf(f, "  clear %u: mask %X depth %06X stencil %X argb %08X on %08X/%08X\n", i, r->aclear[i].mask, r->aclear[i].depth,
                r->aclear[i].stencil, r->aclear[i].argb, r->aclear[i].surface.color_offset[0], r->aclear[i].surface.depth_offset);
}

// R5: asp's converted vertices and rebuilt index lists, kept on the GPU
// across draws and frames (DOTHEROES_ASP_VCACHE=0 turns it off). An entry is
// found by what it is made from -- the streams' descriptions, the vertex
// count, the primitive -- and a hash of the guest bytes it is made from,
// computed at every use: a rewrite of the game's data is a different entry.
// Entries live in arenas of video memory the CPU writes; past the budget the
// oldest arena goes whole (its entries are gone with it), destroyed when the
// batch then being recorded has completed.
struct Arena { Buf b; VkDeviceSize used = 0; uint32_t gen = 0; };
std::deque<Arena> s_arenas;
uint32_t s_arena_gen = 0;
// R7: DOTHEROES_R7_ARENA_MB=<n> (a lifetime test): smaller arenas, so the
// oldest is retired -- destroyed once the batch then recorded completes --
// within seconds instead of never (R6's two 64 MB arenas never filled)
VkDeviceSize arena_bytes()
{
    static VkDeviceSize b = 0;
    if (!b) { const char* e = getenv("DOTHEROES_R7_ARENA_MB"); b = (VkDeviceSize)(e && atoi(e) > 0 ? atoi(e) : 64) << 20; }
    return b;
}
#define kArena arena_bytes()
const size_t kArenas = 8;   // 512 MB
struct CacheEnt { uint32_t gen; VkDeviceSize off; VkDeviceSize bytes; uint32_t count; };
std::unordered_map<uint64_t, CacheEnt> s_vcache;
// admission: by where the data comes from (without its content), the hash
// it had the last time -- an entry is made only when the same place holds
// the same bytes a second time, so data the game rewrites every frame
// (debris, effects) goes through the batch's upload instead of filling the
// arenas and pushing the static meshes out
std::unordered_map<uint64_t, uint64_t> s_vseen;
std::atomic<uint64_t> s_vc_uncached{0}, s_vc_direct{0}, s_vc_direct_bytes{0}, s_vc_direct_max{0};
std::atomic<uint64_t> s_vc_hits{0}, s_vc_misses{0}, s_ic_hits{0}, s_ic_misses{0}, s_vc_hashed{0}, s_arenas_retired{0};

int asp_vcache()
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("DOTHEROES_ASP_VCACHE"); on = !(e && *e == '0'); }
    return on;
}

// a cached entry's buffer, or null when its arena is gone
const Arena* arena_of(const CacheEnt& e)
{
    for (const Arena& a : s_arenas) if (a.gen == e.gen) return &a;
    return nullptr;
}

// An arena: video memory only (the CPU's window into video memory is small
// without resizable BAR, and shared with the batches' uploads)
bool make_device_buffer(Buf& o, VkDeviceSize n, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo ci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    ci.size = n; ci.usage = usage; ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (F.vkCreateBuffer(D.device, &ci, nullptr, &o.b) != VK_SUCCESS) return false;
    VkMemoryRequirements rq;
    F.vkGetBufferMemoryRequirements(D.device, o.b, &rq);
    const uint32_t t = mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = rq.size; ai.memoryTypeIndex = t;
    if (t == ~0u || F.vkAllocateMemory(D.device, &ai, nullptr, &o.m) != VK_SUCCESS) {
        F.vkDestroyBuffer(D.device, o.b, nullptr); o.b = VK_NULL_HANDLE; return false;
    }
    F.vkBindBufferMemory(D.device, o.b, o.m, 0);
    o.p = nullptr; o.n = n;
    return true;
}

// room for n bytes; the arena and its offset
Arena* arena_alloc(Batch& b, VkDeviceSize n, VkDeviceSize* off)
{
    if (n > kArena) return nullptr;
    if (s_arenas.empty() || ((s_arenas.back().used + 255) & ~(VkDeviceSize)255) + n > kArena) {
        Arena a;
        if (!make_device_buffer(a.b, kArena, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                             VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            static int said = 0;
            if (!said++) report_add("render: asp's vertex cache: an arena could not be made");
            return nullptr;
        }
        a.gen = ++s_arena_gen;
        s_arenas.push_back(a);
        static size_t keep = 0;
        if (!keep) { const char* e = getenv("DOTHEROES_R6_ARENAS"); keep = e && atoi(e) > 0 ? (size_t)atoi(e) : kArenas; }
        if (s_arenas.size() > keep) {   // R6: DOTHEROES_R6_ARENAS=<n> (a lifetime test) keeps fewer
            Buf old = s_arenas.front().b;
            s_arenas.pop_front();
            s_arenas_retired++;
            b.done.push_back([old] { F.vkDestroyBuffer(D.device, old.b, nullptr); F.vkFreeMemory(D.device, old.m, nullptr); });
        }
    }
    Arena& a = s_arenas.back();
    *off = (a.used + 255) & ~(VkDeviceSize)255;
    a.used = *off + n;
    return &a;
}

// The arena's bytes at off come from the batch's upload buffer at src: a
// copy, and a barrier before any later vertex or index read of them
void arena_fill(Batch& b, const Arena& a, VkDeviceSize off, VkDeviceSize src, VkDeviceSize n)
{
    VkBufferCopy c = { src, off, n };
    F.vkCmdCopyBuffer(b.cb, b.up.b, a.b.b, 1, &c);
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
    F.vkCmdPipelineBarrier(b.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    mark(b, kSectCopy);
}

// DOTHEROES_ASP_PROFILE=1: asp_draw's time by part, on the native thread
int asp_profile()
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("DOTHEROES_ASP_PROFILE"); on = e && *e == '1'; }
    return on;
}
enum { kApClears, kApLayout, kApIndices, kApPlan, kApVcache, kApPipeline, kApTextures, kApDescriptors, kApCommands,
       kApHash, kApN };
const char* const kApName[kApN] = { "clears", "layout", "indices", "fetch plan", "vertex cache", "pipeline", "textures",
                                    "uploads and descriptors", "commands", "(of the cache: hashing)" };
uint64_t s_ap_ns[kApN], s_ap_draws;
struct AspProf {
    uint64_t t = 0;
    bool on;
    AspProf() : on(asp_profile() != 0) { if (on) { t = now_ns(); s_ap_draws++; } }
    void mark(int i) { if (on) { const uint64_t n = now_ns(); s_ap_ns[i] += n - t; t = n; } }
};

// Guest writes, from the OS's write watch on the guest space (port/main.cpp
// reserves it with MEM_WRITE_WATCH when asp is drawn natively): a poll
// collects the 4 KB pages written since the previous one and stamps each
// with the poll's number. A range hashed after poll E is unchanged while
// none of its pages carries a later stamp. A poll sees every write made
// before it, so it covers the records published before it began (their
// vertices were written before the game drew); a record published later
// waits for the next poll -- at most one a millisecond -- or is hashed.
extern "C" int vm_write_watch;
std::vector<uint32_t> s_pg_epoch;   // per 4 KB guest page: the poll that last found it written
std::vector<void*> s_ww_buf;
uint32_t s_ww_epoch = 0;            // the polls so far
uint64_t s_ww_cover = 0;            // records below this seq were published before the last poll
uint64_t s_ww_last_ns = 0, s_ww_polls = 0, s_ww_ns = 0, s_ww_pages = 0, s_ww_failed = 0, s_ww_scanned = 0;
// the guest pages relied on, as runs [first, end) -- runs closer than
// kWwGap pages merged (a poll's cost is per page scanned and per call)
std::map<uint32_t, uint32_t> s_ww_runs;
const uint32_t kWwGap = 32;

int ww_poll_us()
{
    static int us = -1;
    if (us < 0) { const char* e = getenv("DOTHEROES_ASP_WWATCH_US"); us = e && *e ? atoi(e) : 1000; }
    return us;
}

void ww_note(uint32_t ea, uint32_t len)
{
    uint32_t a = ea >> 12, b = (uint32_t)(((uint64_t)ea + len + 0xFFFu) >> 12);
    // merge every run within kWwGap of [a, b)
    auto it = s_ww_runs.upper_bound(a);
    if (it != s_ww_runs.begin()) {
        auto pv = std::prev(it);
        if (pv->second + kWwGap >= a) it = pv;
    }
    while (it != s_ww_runs.end() && it->first <= b + kWwGap) {
        if (it->second + kWwGap < a) { ++it; continue; }
        if (it->first < a) a = it->first;
        if (it->second > b) b = it->second;
        it = s_ww_runs.erase(it);
    }
    s_ww_runs[a] = b;
}

#ifdef __linux__
// Linux (M11.4): the scan through userfaultfd and PAGEMAP_SCAN, port/main.cpp
extern "C" long dotheroes_ww_scan(uint32_t first, uint32_t end, void (*on_written)(uint32_t, uint32_t, void*), void* u);
static void ww_stamp(uint32_t p0, uint32_t p1, void*)
{
    for (uint32_t pg = p0; pg < p1 && pg < s_pg_epoch.size(); pg++) s_pg_epoch[pg] = s_ww_epoch;
}
#endif

bool ww_poll()
{
    if (!vm_write_watch) return false;
#if defined(__linux__)
    if (s_pg_epoch.empty()) s_pg_epoch.assign(1u << 20, 0);
    const uint64_t t0 = now_ns();
    const uint64_t cover = (r7_on() ? queue().flushed : queue().put).load(std::memory_order_acquire);
    s_ww_epoch++;
    for (const auto& run : s_ww_runs) {
        s_ww_scanned += run.second - run.first;
        const long n = dotheroes_ww_scan(run.first, run.second, ww_stamp, nullptr);
        if (n < 0) {
            vm_write_watch = 0;   // the write watch failed: everything hashed from now on
            s_ww_failed++;
            return false;
        }
        s_ww_pages += (uint64_t)n;
    }
    s_ww_cover = cover;
    s_ww_polls++;
    s_ww_last_ns = now_ns();
    s_ww_ns += s_ww_last_ns - t0;
    return true;
#elif !defined(_WIN32)
    return false;   // the write watch is Windows' and Linux's; elsewhere vm_write_watch stays 0 and pages are hashed
#else
    if (s_pg_epoch.empty()) { s_pg_epoch.assign(1u << 20, 0); s_ww_buf.resize(1u << 20); }
    const uint64_t t0 = now_ns();
    // before the poll: the records whose bytes the game had finished before it
    // (R7: flushed ones -- a record's bytes are the game's until its flush)
    const uint64_t cover = (r7_on() ? queue().flushed : queue().put).load(std::memory_order_acquire);
    s_ww_epoch++;
    for (const auto& run : s_ww_runs) {
        // the output array sized to the run: the call's cost follows the
        // array's size, not the span's (0.7 ms for a million entries)
        ULONG_PTR n = run.second - run.first;
        DWORD gran = 0;
        s_ww_scanned += run.second - run.first;
        if (n > s_ww_buf.size() ||
            GetWriteWatch(WRITE_WATCH_FLAG_RESET, vm_base + ((uint64_t)run.first << 12), (SIZE_T)(run.second - run.first) << 12,
                          s_ww_buf.data(), &n, &gran) != 0) {
            vm_write_watch = 0;   // the write watch failed: everything hashed from now on
            s_ww_failed++;
            return false;
        }
        for (ULONG_PTR i = 0; i < n; i++) {
            const uint64_t pg = (uint64_t)((uint8_t*)s_ww_buf[i] - vm_base) >> 12;
            if (pg < s_pg_epoch.size()) s_pg_epoch[pg] = s_ww_epoch;
        }
        s_ww_pages += n;
    }
    s_ww_cover = cover;
    s_ww_polls++;
    s_ww_last_ns = now_ns();
    s_ww_ns += s_ww_last_ns - t0;
    return true;
#endif
}

// the record's writes seen by a poll: it is covered, or a poll is due
bool ww_covers(uint64_t seq)
{
    if (!vm_write_watch) return false;
    if (seq < s_ww_cover) return true;
    if (now_ns() - s_ww_last_ns < (uint64_t)ww_poll_us() * 1000u) return false;
    return ww_poll() && seq < s_ww_cover;
}

bool ww_clean(uint32_t ea, uint32_t len, uint32_t epoch)
{
    for (uint32_t pg = ea >> 12, e = (uint32_t)(((uint64_t)ea + len - 1) >> 12); pg <= e; pg++)
        if (s_pg_epoch[pg] > epoch) return false;
    return true;
}

// The hash of a guest range's bytes. Unchanged since it was last hashed
// (the write watch above): the same hash, nothing read. Otherwise once a
// frame: asp draws a mesh in several passes a frame (the shadow, the
// reflection, the scene), and a later use in the same frame is checked by
// a sample of the bytes (eight words across the range); a range the game
// rewrote between two draws of a frame -- its sample changed -- is hashed
// again.
struct RangeHash { uint64_t h, sample; uint32_t frame, epoch; bool ww; };
std::unordered_map<uint64_t, RangeHash> s_rhash;
uint64_t s_rh_memo_bytes = 0, s_rh_ww_bytes = 0, s_rh_rehashed = 0;

uint64_t sample_hash(const uint8_t* p, uint32_t len)
{
    if (len < 64) return fast_hash(p, len, 0x5A3Dull);
    uint64_t h = len;
    for (uint32_t i = 0; i < 8; i++) {
        uint64_t w;
        memcpy(&w, p + (uint64_t)(len - 8) * i / 7, 8);
        h = (h ^ w) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    return h;
}


// R7's target watch (development): which native images' guest memory the CPU
// rewrote after the native renderer last drew them, found when a draw then
// samples the image (the image would be older than its memory). Counted and
// named; the image is still used (the measurement says whether that ever
// happens before anything changes).
int target_watch()
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("DOTHEROES_R7_TARGET_WATCH"); on = e && *e == '1'; }
    return on;
}
void ww_note(uint32_t ea, uint32_t len);
bool ww_covers(uint64_t seq);
bool ww_clean(uint32_t ea, uint32_t len, uint32_t epoch);
extern "C" int vm_write_watch;
uint64_t s_tw_checked = 0, s_tw_newer = 0;
void target_watch_note(Img* t, uint32_t loc, uint32_t off, uint32_t pitch)
{
    if (!target_watch() || !vm_write_watch || loc != 0) return;   // local memory only (main-memory targets are written back)
    const uint32_t ea = cellGcmResolveLocated(1, off);
    const uint32_t len = (pitch ? pitch : t->gw * t->bpp) * t->gh;   // the guest's rows (M11.2f: not the scaled image's)
    if (ea < 0x10000u || (uint64_t)ea + len > 0xE0000000ull) return;
    t->guest_ea = ea; t->guest_len = len;
    t->ww_epoch = s_ww_epoch + 1;   // a write stamped by the next poll may precede the draw: not counted
    ww_note(ea, len);
}
void target_watch_check(Img* src, const Rec* r, uint32_t off)
{
    if (!target_watch() || !src->guest_len || !vm_write_watch) return;
    s_tw_checked++;
    if (!ww_covers(r->seq) || ww_clean(src->guest_ea, src->guest_len, src->ww_epoch)) return;
    s_tw_newer++;
    static int said = 0;
    if (said++ < 12) {
        char line[200];
        snprintf(line, sizeof line, "r7 target watch: record %llu (frame %u) samples the native image of 0:%08X, whose guest "
                 "memory the CPU wrote after it was drawn", (unsigned long long)r->seq, r->frame, off);
        report_add(line);
    }
}

uint64_t range_hash(const uint8_t* p, uint32_t len, const Rec* r)
{
    const uint32_t ea = (uint32_t)(p - vm_base);
    const uint32_t kk[2] = { ea, len };
    const uint64_t key = fnv(kk, sizeof kk);
    if (s_rhash.size() > 300000) { s_rhash.clear(); s_ww_runs.clear(); }
    RangeHash& e = s_rhash[key];
    if (e.ww && ww_covers(r->seq) && ww_clean(ea, len, e.epoch)) { s_rh_ww_bytes += len; e.frame = r->frame + 1; return e.h; }
    const uint64_t sm = sample_hash(p, len);
    // R7: no reuse from a sample of eight words -- a range rewritten within a
    // frame that kept those words would keep its old content
    if (e.frame == r->frame + 1 && e.sample == sm && !r7_on()) { s_rh_memo_bytes += len; return e.h; }
    if (e.frame == r->frame + 1) s_rh_rehashed++;
    e.h = fast_hash(p, len, key);
    e.sample = sm;
    e.frame = r->frame + 1;
    e.ww = vm_write_watch != 0;
    e.epoch = s_ww_epoch;
    if (e.ww) ww_note(ea, len);
    s_vc_hashed += len;
    return e.h;
}

// An index list's referenced vertices [vmin, vmax], by its bytes' hash: an
// unchanged list is not decoded again
struct IdxSum { uint32_t vmin, vmax; };
std::unordered_map<uint64_t, IdxSum> s_isum;

// DOTHEROES_PPFX_SKIP_FP=<hex>[,<hex>...] (a diagnostic): asp draws whose
// fragment program has one of these hashes (DOTHEROES_ASP_DESCRIBE_FRAME's
// "fp" column) are not drawn -- to find which draw a difference from RPCS3
// comes from (the first dungeon's sparkling hero, 2026-11-07)
static bool skip_fp(uint64_t hash)
{
    static std::vector<uint64_t> list;
    static int init = 0;
    if (!init) {
        init = 1;
        const char* e = getenv("DOTHEROES_PPFX_SKIP_FP");
        for (const char* s = e; s && *s;) {
            char* end = nullptr;
            const unsigned long long v = strtoull(s, &end, 16);
            if (end == s) break;
            list.push_back(v);
            s = *end == ',' ? end + 1 : end;
        }
        if (!list.empty()) fprintf(stderr, "[ppfx] DOTHEROES_PPFX_SKIP_FP: %zu fragment programs not drawn\n", list.size());
    }
    for (uint64_t v : list) if (v == hash) return true;
    return false;
}

// beta.7 (issue #20): the tests' census (the compile log only) of the two kinds of draw issue #20 found drawn wrongly
// -- a blend with the constant colour, and a sampled compressed image with the linear-layout flag and mip levels (its
// lower levels at the pitch register's row pitch) -- each logged when first met and again when met after a second
// unseen, so a map change (its load is longer) logs every map that draws one: tests/map_sweep.py check, per map
void census(const Rec* r)
{
    if (!compile_log() || !r->fp) return;
    static std::unordered_map<uint64_t, double> last;
    const double now = compile_clock();
    auto due = [&](uint64_t k) { auto it = last.find(k); const bool d = it == last.end() || now - it->second > 1.0; last[k] = now; return d; };
    const State& st = r->st;
    const Raster& ra = st.raster;
    auto cc = [](uint32_t f) { return f >= 0x8001u && f <= 0x8004u; };
    if (ra.blend && (cc(ra.blend_sf_rgb) || cc(ra.blend_df_rgb) || cc(ra.blend_sf_a) || cc(ra.blend_df_a))) {
        const uint64_t k = r->fp->hash ^ (uint64_t)ra.blend_sf_rgb << 48 ^ (uint64_t)ra.blend_df_rgb << 32 ^
                           (uint64_t)(st.surface.color_format & 0x1Fu) << 24 ^ 0xC0105EB1E4Dull ^
                           ((uint64_t)ra.blend_color << 32 | ra.blend_color2) * 0x9E3779B97F4A7C15ull;   // each colour
        if (due(k))
            fprintf(stderr, "[vk-census] t=%.3f constant-colour-blend factors %04X/%04X %04X/%04X target format %02X colour "
                            "%08X/%08X fp %016llx\n", now, ra.blend_sf_rgb, ra.blend_df_rgb, ra.blend_sf_a, ra.blend_df_a,
                    st.surface.color_format & 0x1Fu, ra.blend_color, ra.blend_color2, (unsigned long long)r->fp->hash);
    }
    const uint32_t sampled = rsx_fp_texture_units(r->fp->bytes.data(), (uint32_t)r->fp->bytes.size());
    for (uint32_t u = 0; u < 16; u++) {
        const Texture& tx = st.tex[u];
        const uint32_t base = tx.format & 0x9Fu;
        if (!(sampled >> u & 1) || !st.samp[u].enable || !(tx.format & 0x20u) || base < 0x86u || base > 0x88u ||
            tx.mipmap < 2 || tx.cubemap || tx.dimension == 3)
            continue;
        const uint64_t k = (uint64_t)tx.location << 63 ^ (uint64_t)tx.offset << 16 ^ tx.format ^ 0x7E1D0C0Dull << 32;
        if (due(k))
            fprintf(stderr, "[vk-census] t=%.3f pitched-compressed-mipmapped %ux%u levels %u format %02X pitch %u at %u:%08X\n",
                    now, tx.width, tx.height, tx.mipmap, tx.format, tx.pitch, tx.location, tx.offset);
    }
}

void asp_draw(const Rec* r)
{
    AspProf prof;
    census(r);
    Batch& b = batch(r->frame);
    wait_for(b, r);
    if (!s_bfull_redo) {   // B-006: a draw recorded again -- its clears were in its first batch
        asp_describe_line(r);
        asp_clears(b, r);
    }
    prof.mark(kApClears);
    if (r->fp && skip_fp(r->fp->hash)) return;
    if (r->why || !r->vp || !r->fp) { unsupported(r, "asp: no programs, or no draw object"); return; }
    const State& st = r->st;
    const Surface& sf = st.surface;
    if (sf.color_target > 1 || sf.antialias) { unsupported(r, "asp: MRT or antialiased target"); return; }
    const uint32_t W = sf.width, H = sf.height;
    if (!W || !H) { unsupported(r, "asp: no clip"); return; }
    // its targets
    Img* t = nullptr; VkFormat rt = VK_FORMAT_UNDEFINED; uint32_t bpp = 0;
    if (sf.color_target) {
        rt = (VkFormat)surface_vkformat(sf.color_format, &bpp);
        t = target_image(sf.color_location[0] ? 1u : 0u, sf.color_offset[0], rt, bpp, W, H);
        if (!t) { unsupported(r, "asp: target image"); return; }
        if (sf.color_location[0]) { t->main_dirty = 1; t->guest_pitch = sf.color_pitch[0]; }   // R6: written back
    }
    const Raster& ra = st.raster;
    r7_unmodelled(ra, r->prim);
    Img* d = nullptr; VkFormat df = VK_FORMAT_UNDEFINED;
    if (sf.depth_format && (ra.depth_test || ra.stencil_test)) {
        df = depth_vkformat(sf.depth_format);
        const uint32_t dloc = sf.depth_location ? 1u : 0u;
        d = depth_image(dloc, sf.depth_offset, df, W, H, t ? t->sc : shadow_scale(dloc, W, H));
        if (!d) { unsupported(r, "asp: depth image"); return; }
        if (!t && !d->depth_only) {   // beta.7 G6: a shadow map (the rule above for it from now on)
            d->depth_only = true;
            char z[96];
            snprintf(z, sizeof z, "%ux%u (game %ux%u)", d->w, d->h, d->gw, d->gh);
            std::lock_guard<std::mutex> g(s_shadow_lock);
            s_shadow_sizes.insert(z);
        }
    }
    if (!t && !d) { unsupported(r, "asp: neither a colour nor a depth target"); return; }
    if (t && d && ra.depth_test && ao_on()) ao_note(r, t, d);   // beta.7 G6b: the frame's scene
    // the vertex layout, the vertices [0, vcount), the indices
    rsx_vertex_layout_plan layout;
    {
        const uint64_t vkey = r->vp->hash ^ ((uint64_t)r->vp->bytes.size() << 40);
        auto mt = s_vpmask.find(vkey);
        uint32_t mask = 0xFFFFu;
        if (mt != s_vpmask.end()) mask = mt->second;
        else {
            rsx_vp_input_analysis an = { 0xFFFFu, 0 };
            const uint32_t instrs = (uint32_t)r->vp->bytes.size() / 16;
            if (rsx_vp_analyze_inputs(r->vp->bytes.data(), instrs * 16u, &an) == (int)instrs && an.exact && an.input_mask)
                mask = an.input_mask;
            if (s_vpmask.size() > 8192) s_vpmask.clear();
            s_vpmask[vkey] = mask;
        }
        rsx_vertex_layout_plan_init(&layout, mask);
    }
    prof.mark(kApLayout);
    int indexed = 0;
    const bool lines = prim_lines(r->prim);
    if (!lines && !rsx_vertex_topology_plan(r->prim, 1, &indexed)) {
        unsupported(r, r->prim == 1u ? "asp: points" : "asp: a primitive the engine does not rebuild");
        return;
    }
    if (lines) stats().n_asp_lines++;
    const uint32_t nv = r->vcount, n = r->count;
    if (!nv || !n || nv > (1u << 20) || n > (1u << 22)) { unsupported(r, "asp: counts"); return; }
    const bool u16 = r->idx_type == 2;
    const uint32_t ibytes_guest = n * (u16 ? 2u : 4u);
    if (r->idx_ea) {
        const uint64_t ib = (uint64_t)r->idx_ea + ibytes_guest;
        if (r->idx_ea < 0x10000u || ib > 0xE0000000ull) { unsupported(r, "asp: index buffer"); return; }
    } else if (n > nv) { unsupported(r, "asp: more vertices drawn than the object has"); return; }
    // the vertices the draw references, [vmin, vmax]; the indices, rebased to
    // vmin, decoded only when they are needed (not when the list is cached)
    static std::vector<uint32_t> occ;   // the native thread's own
    uint32_t vmin = 0, vmax = n - 1;
    bool decoded = false, have_sum = false;
    auto decode = [&]() -> bool {
        occ.resize(n);
        if (r->idx_ea) {
            const uint8_t* ip = vm_base + r->idx_ea;
            uint32_t lo = ~0u, hi = 0;
            for (uint32_t i = 0; i < n; i++) {
                const uint32_t v = u16 ? (uint32_t)(ip[2 * i] << 8 | ip[2 * i + 1])
                                       : (uint32_t)ip[4 * i] << 24 | (uint32_t)ip[4 * i + 1] << 16 | (uint32_t)ip[4 * i + 2] << 8 | ip[4 * i + 3];
                if (v >= nv) return false;
                occ[i] = v;
                lo = v < lo ? v : lo; hi = v > hi ? v : hi;
            }
            if (have_sum && (lo != vmin || hi != vmax)) return false;   // rewritten since it was hashed
            vmin = lo; vmax = hi;
            if (vmin) for (uint32_t i = 0; i < n; i++) occ[i] -= vmin;
        } else {
            for (uint32_t i = 0; i < n; i++) occ[i] = i;
        }
        decoded = true;
        return true;
    };
    uint64_t ih = 0;   // the index bytes' hash (with the vertex cache)
    if (!asp_vcache() || !r->idx_ea) {
        if (!decode()) { unsupported(r, "asp: an index past the vertex count"); return; }
    } else {
        ih = range_hash(vm_base + r->idx_ea, ibytes_guest, r);
        const uint32_t sv[3] = { n, nv, (uint32_t)u16 };
        const uint64_t sk = fnv(sv, sizeof sv, ih);
        auto it = s_isum.find(sk);
        if (it != s_isum.end()) { vmin = it->second.vmin; vmax = it->second.vmax; have_sum = true; }
        else {
            if (!decode()) { unsupported(r, "asp: an index past the vertex count"); return; }
            if (s_isum.size() > 200000) s_isum.clear();
            s_isum[sk] = { vmin, vmax };
        }
    }
    const uint32_t nref = vmax - vmin + 1;
    prof.mark(kApIndices);
    if (r->src_hash) {   // DOTHEROES_ASP_RACE_CHECK: the same bytes as when the game drew it?
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0; i < r->nvr; i++) {
            const uint8_t* p = guest_ptr_live(nullptr, r->vr[i].location, r->vr[i].offset, r->vr[i].bytes);
            if (p) h = fnv(p, r->vr[i].bytes, h);
        }
        if (r->idx_ea) h = fnv(vm_base + r->idx_ea, (size_t)n * (r->idx_type == 2 ? 2 : 4), h);
        stats().asp_race_checked++;
        if ((h | 1) != r->src_hash) {
            stats().asp_race_changed++;
            static int said = 0;
            if (said++ < 12) {
                char line[200];
                snprintf(line, sizeof line, "asp race: record %llu frame %u: its bytes changed before the native draw (%u streams, %u vertices)",
                         (unsigned long long)r->seq, r->frame, r->nvr, nv);
                report_add(line);
            }
        }
    }
    const uint32_t n_draw = lines ? line_index_count(r->prim, n) : rsx_draw_engine_topology_index_count(r->prim, n, nullptr, 0);
    rsx_vertex_fetch_plan plan;
    fetch_plan(&plan, r, layout);
    plan.guest_ptr = guest_ptr_live; plan.guest_user = nullptr;
    prof.mark(kApPlan);
    // the vertices: from the cache when the same streams hold the same bytes
    VkBuffer vbuf = VK_NULL_HANDLE, ibuf = VK_NULL_HANDLE;
    VkDeviceSize vofs = 0, iofs = 0;
    std::vector<uint8_t> verts;
    std::vector<uint32_t> idx;
    const VkDeviceSize vbytes = (VkDeviceSize)nref * layout.stride;
    if (asp_vcache()) {
        uint64_t k = fnv(&layout, sizeof layout, 0x5EEDull);
        k = fnv(&nv, 4, k);
        for (uint32_t a = 0; a < 16; a++) {
            if (!(layout.mask >> a & 1)) continue;
            const rsx_vertex_fetch_attr& f = plan.attr[a];
            k = fnv(&f.desc, sizeof f.desc, k);
            k = fnv(f.default_value, sizeof f.default_value, k);
        }
        k = fnv(&plan.base_offset, 4, k);
        k = fnv(&vmin, 4, fnv(&nref, 4, k));
        uint64_t place = k;   // the place: k before the bytes are hashed in
        // the guest bytes: each stream's referenced range, hashed (ranges of one interleaved buffer once)
        uint32_t lo[16], hi[16], loc[16], nr = 0;
        for (uint32_t a = 0; a < 16; a++) {
            const VertexInput& in = r->st.vin[a];
            if (!in.size) continue;
            const uint32_t base = (r->st.vdata.base_offset + (in.offset & 0x7FFFFFFFu)) & 0x0FFFFFFFu;
            const uint32_t es = rsx_vertex_attrib_size(in.type & 7u, in.size), stride = in.stride ? in.stride : es;
            const uint32_t vlo = base + vmin * stride, vhi = base + vmax * stride + es;
            bool merged = false;
            for (uint32_t j = 0; j < nr && !merged; j++)
                if (loc[j] == in.location && vlo <= hi[j] && vhi >= lo[j]) {
                    lo[j] = lo[j] < vlo ? lo[j] : vlo; hi[j] = hi[j] > vhi ? hi[j] : vhi;
                    merged = true;
                }
            if (!merged && nr < 16) { lo[nr] = vlo; hi[nr] = vhi; loc[nr] = in.location; nr++; }
        }
        const uint64_t th0 = prof.on ? now_ns() : 0;
        for (uint32_t j = 0; j < nr; j++) {
            const uint8_t* p = guest_ptr_live(nullptr, loc[j], lo[j], hi[j] - lo[j]);
            if (!p) { unsupported(r, "asp: vertex range"); return; }
            const uint64_t rh = range_hash(p, hi[j] - lo[j], r);
            k = fnv(&rh, 8, k);
            place = fnv(&lo[j], 4, fnv(&hi[j], 4, fnv(&loc[j], 4, place)));
        }
        if (prof.on) s_ap_ns[kApHash] += now_ns() - th0;
        auto it = s_vcache.find(k);
        const Arena* ar = it != s_vcache.end() ? arena_of(it->second) : nullptr;
        uint64_t& seen = s_vseen[place];
        const bool admit = seen == k;
        seen = k;
        if (ar) { vbuf = ar->b.b; vofs = it->second.off; s_vc_hits++; }
        else if (!admit) s_vc_uncached++;
        else {
            VkDeviceSize off = 0, src = ~(VkDeviceSize)0;
            if (b.used + vbytes + 512 < kUpload / 2) src = (b.used + 15) & ~(VkDeviceSize)15;   // the staging place, aligned
            Arena* na = src != ~(VkDeviceSize)0 ? arena_alloc(b, vbytes, &off) : nullptr;
            if (na) {
                std::vector<rsx_vertex_ref> refs(nref);
                for (uint32_t i = 0; i < nref; i++) refs[i] = { vmin + i, 0 };
                rsx_vertex_fetch_plan_prepare(&plan, refs.data(), nref);
                if (!rsx_vertex_fetch_many(&plan, refs.data(), nref, b.up.p + src)) { unsupported(r, "asp: vertex fetch"); return; }
                b.used = src + vbytes;
                arena_fill(b, *na, off, src, vbytes);
                s_vcache[k] = { na->gen, off, vbytes, nref };
                vbuf = na->b.b; vofs = off;
                s_vc_misses++;
                stats().n_asp_vertex_bytes += vbytes;
            }
        }
        // the index list, rebuilt as triangles: by the index bytes, the primitive and counts
        uint64_t ik = fnv(&r->prim, 4, 0x1D7ull);
        ik = fnv(&n, 4, ik); ik = fnv(&vmin, 4, fnv(&nref, 4, ik));
        ik = r->idx_ea ? fnv(&ih, 8, ik ^ r->idx_ea ^ ((uint64_t)r->idx_type << 40)) : fnv("arrays", 6, ik);
        auto jt = s_vcache.find(ik);
        const Arena* ia = jt != s_vcache.end() ? arena_of(jt->second) : nullptr;
        uint64_t iplace = fnv(&r->idx_ea, 4, fnv(&n, 4, fnv(&r->prim, 4, 0x1D8ull)));
        uint64_t& iseen = s_vseen[iplace];
        const bool iadmit = iseen == ik;
        iseen = ik;
        if (ia) { ibuf = ia->b.b; iofs = jt->second.off; s_ic_hits++; }
        else if (!iadmit) s_vc_uncached++;
        else {
            const VkDeviceSize ibytes = (VkDeviceSize)(n_draw ? n_draw : 1) * 4;
            VkDeviceSize off = 0, src = ~(VkDeviceSize)0;
            if (b.used + ibytes + 512 < kUpload / 2) src = (b.used + 15) & ~(VkDeviceSize)15;
            Arena* na = src != ~(VkDeviceSize)0 ? arena_alloc(b, ibytes, &off) : nullptr;
            if (na && !decoded && !decode()) { unsupported(r, "asp: an index past the vertex count"); return; }
            if (na) {
                if (lines) line_indices(r->prim, n, occ.data(), (uint32_t*)(b.up.p + src));
                else rsx_draw_engine_write_topology_indices(r->prim, n, nullptr, 0, occ.data(), (uint32_t*)(b.up.p + src));
                b.used = src + ibytes;
                arena_fill(b, *na, off, src, ibytes);
                s_vcache[ik] = { na->gen, off, ibytes, n_draw };
                ibuf = na->b.b; iofs = off;
                s_ic_misses++;
            }
        }
        if (s_vcache.size() > 400000) s_vcache.clear();   // bounded: everything again from the guest
        if (s_vseen.size() > 400000) s_vseen.clear();
    }
    if (!vbuf) {
        s_vc_direct++; s_vc_direct_bytes += vbytes;
        if (vbytes > s_vc_direct_max) s_vc_direct_max = vbytes;
        std::vector<rsx_vertex_ref> refs(nref);
        for (uint32_t i = 0; i < nref; i++) refs[i] = { vmin + i, 0 };
        rsx_vertex_fetch_plan_prepare(&plan, refs.data(), nref);
        verts.resize((size_t)vbytes);
        if (!rsx_vertex_fetch_many(&plan, refs.data(), nref, verts.data())) { unsupported(r, "asp: vertex fetch"); return; }
        stats().n_asp_vertex_bytes += vbytes;
    }
    if (!ibuf) {
        if (!decoded && !decode()) { unsupported(r, "asp: an index past the vertex count"); return; }
        idx.resize(n_draw ? n_draw : 1);
        if (lines) line_indices(r->prim, n, occ.data(), idx.data());
        else rsx_draw_engine_write_topology_indices(r->prim, n, nullptr, 0, occ.data(), idx.data());
    }
    prof.mark(kApVcache);
    // the pipeline
    rsx_fp_constant_block fc;
    const Pipe* P = pipeline_asp(r, layout, rt, df, &fc);
    if (!P) { unsupported(r, "asp: pipeline"); return; }
    prof.mark(kApPipeline);
    // constants: the vertex program's and the viewport epilogue; the fragment
    // program's buffered constants and the alpha reference and window slot
    const Viewport& vp = st.viewport;
    const float Wf = (float)W, Hf = (float)H;
    float xf[8] = { 1, 1, 1, 0, 0, 0, 0, 0 };
    if (vp.scale[0] != 0.0f || vp.offset[0] != 0.0f) {
        xf[0] = vp.scale[0] / (Wf * 0.5f);
        xf[1] = -(vp.scale[1] / (Hf * 0.5f));
        xf[2] = vp.scale[2];
        xf[4] = (vp.offset[0] - Wf * 0.5f) / (Wf * 0.5f);
        xf[5] = -((vp.offset[1] - Hf * 0.5f) / (Hf * 0.5f));
        xf[6] = vp.offset[2];
    }
    uint8_t vcb[512 * 16 + 32];
    memcpy(vcb, s_vc, 512 * 16);
    memcpy(vcb + 512 * 16, xf, sizeof xf);
    const uint32_t nslots = fc.count ? fc.count : 1u;
    std::vector<uint8_t> pcb((nslots + 1) * 16, 0);
    if (fc.count) memcpy(pcb.data(), fc.values, fc.count * 16u);
    {
        float* alpha = (float*)(pcb.data() + nslots * 16);
        alpha[0] = ra.alpha_test ? ra.alpha_ref / 255.0f : 0.0f;
        alpha[1] = (float)(sf.height & 0xFFFu);
        alpha[2] = 0.0f; alpha[3] = t ? t->sc : d->sc;   // M11.2f: WPOS's scale
    }
    // textures: a native image of the address (a target asp or PPFX drew, a
    // depth surface), else guest memory
    VkDescriptorImageInfo ii[16], si[16];
    const uint32_t sampled = fp_info(r->fp.get()).sampled;
    Img* srcs[16] = {};
    VkImageView views[16] = {};
    uint32_t disabled_read = 0;   // units the program reads that the game has disabled: the placeholder
    uint32_t texunits = 0;        // beta.7 G5: the units bound to textures (not render targets)
    for (uint32_t u = 0; u < 16; u++) if ((sampled >> u & 1) && !st.samp[u].enable) disabled_read |= 1u << u;
    if (disabled_read) { stats().n_disabled_unit_draws++; stats().disabled_units.fetch_or(disabled_read); }
    for (uint32_t u = 0; u < 16; u++) {
        if (!(sampled >> u & 1) || !st.samp[u].enable) continue;
        const Texture& tx = st.tex[u];
        const uint64_t key = akey(tx.location ? 1u : 0u, tx.offset);
        Img* src = nullptr;
        s_bfull_tex = false;
        auto dt = s_depths.find(key);
        auto ct = s_targets.find(key);
        if (dt != s_depths.end() && dt->second && dt->second->written) { src = dt->second; views[u] = depth_sample_view(src); }
        else if (ct != s_targets.end() && ct->second->written) {
            src = ct->second;
            target_watch_check(src, r, tx.offset);
            if (src == t) { unsupported(r, "asp: a draw sampling its own target"); return; }
            views[u] = view_of(src, tx.remap & 0xFFFFu, tx.format);
        } else if ((src = static_texture(b, r, u, tx)) || (src = guest_texture_live(b, r, tx))) {
            views[u] = view_of(src, tx.remap & 0xFFFFu, tx.format);
            texunits |= 1u << u;   // beta.7 G5: a texture, not a render target
        }
        if (!src && s_bfull_tex && s_bfull_retry) { s_bfull = true; return; }   // B-006: again in the next batch
        if (src && census_on())   // beta.7 G5 (development): the sampler census
            census_count(r, d != nullptr, (dt != s_depths.end() && src == dt->second) || (ct != s_targets.end() && src == ct->second),
                         tx, st.samp[u]);
        if (!src) {
            char why[200];
            snprintf(why, sizeof why, "asp: unit %u (format %02X %ux%u mips %u dim %u cube %u) has no source at %u:%08X", u,
                     tx.format, tx.width, tx.height, tx.mipmap, tx.dimension, tx.cubemap, tx.location, tx.offset);
            unsupported(r, why);
            return;
        }
        srcs[u] = src;
    }
    prof.mark(kApTextures);
    for (uint32_t u = 0; u < 16; u++) if (srcs[u]) access(b.cb, srcs[u], kSampled);
    for (uint32_t u = 0; u < 16; u++) {
        ii[u] = { VK_NULL_HANDLE, s_dummy->view, sampled_layout() };
        si[u] = { s_dummy_smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
        if (!srcs[u]) continue;
        ii[u].imageView = views[u];
        // beta.7 G5: the player's texture filtering -- a 3D draw (depth-tested), a texture, linear both ways, mipmapped
        const Sampler& sm = st.samp[u];
        const uint32_t tf = d && (texunits >> u & 1) && (sm.min_filter == 4 || sm.min_filter == 6) && sm.mag_filter == 2 &&
                            st.tex[u].mipmap > 1 ? (uint32_t)texfilt_now() : 1u;
        if (tf > 1) stats().n_aniso_units++;
        si[u].sampler = sampler(sm, tf);
    }
    const VkDeviceSize o_vc = upload(b, vcb, sizeof vcb), o_pc = upload(b, pcb.data(), pcb.size());
    const VkDeviceSize o_v = vbuf ? vofs : upload(b, verts.data(), verts.size(), 16);
    const VkDeviceSize o_i = ibuf ? iofs : upload(b, idx.data(), idx.size() * 4, 16);
    if (o_vc == ~(VkDeviceSize)0 || o_pc == ~(VkDeviceSize)0 || o_v == ~(VkDeviceSize)0 || o_i == ~(VkDeviceSize)0 ||
        b.sets >= kSets) {
        if (s_bfull_retry) { s_bfull = true; return; }   // B-006: again in the next batch
        unsupported(r, "asp: the batch is full");
        return;
    }
    if (!vbuf) vbuf = b.up.b;
    if (!ibuf) ibuf = b.up.b;
    VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = b.dp; dai.descriptorSetCount = 1; dai.pSetLayouts = &s_dsl;
    VkDescriptorSet set;
    if (F.vkAllocateDescriptorSets(D.device, &dai, &set) != VK_SUCCESS) { unsupported(r, "asp: descriptor set"); return; }
    b.sets++;
    VkDescriptorBufferInfo bi[2] = { { b.up.b, o_vc, sizeof vcb }, { b.up.b, o_pc, pcb.size() } };
    write_set(set, bi, ii, si, srcs);   // B-008: the array and the units one by one
    prof.mark(kApDescriptors);
    VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rbi.renderPass = render_pass2(rt, df); rbi.framebuffer = framebuffer2(t, d);
    const uint32_t fw = t && d ? (t->w < d->w ? t->w : d->w) : t ? t->w : d->w;
    const uint32_t fh = t && d ? (t->h < d->h ? t->h : d->h) : t ? t->h : d->h;
    rbi.renderArea = { { 0, 0 }, { fw, fh } };
    // the previous draw's pass, still open on the same targets (nothing
    // recorded since that had to end it): this draw joins it -- draws into
    // the same attachments within one pass are ordered without barriers
    if (pass_merge() && s_open.cb == b.cb && s_open.rp == rbi.renderPass && s_open.fb == rbi.framebuffer && s_open.w == fw &&
        s_open.h == fh)
        s_pass_merged++;
    else {
        if (t) access(b.cb, t, kAttach);
        if (d) access(b.cb, d, kDepthAttach);
        F.vkCmdBeginRenderPass(b.cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);   // ends an open one first
        if (pass_merge()) s_open = { b.cb, rbi.renderPass, rbi.framebuffer, fw, fh };
    }
    F.vkCmdBindPipeline(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, P->p);
    if (P->dyn) gpl_dyn(b.cb, *P->ds);   // M9.2g: a linked pipeline's depth, stencil, cull and winding
    const float tsc = t ? t->sc : d->sc;   // M11.2f: the targets' scale (a depth made to match its colour's)
    VkViewport v = { 0.0f, 0.0f, Wf * tsc, Hf * tsc, 0.0f, 1.0f };
    F.vkCmdSetViewport(b.cb, 0, 1, &v);
    uint32_t sc[4];
    {
        const uint32_t gfw = t && d ? (t->gw < d->gw ? t->gw : d->gw) : t ? t->gw : d->gw;
        const uint32_t gfh = t && d ? (t->gh < d->gh ? t->gh : d->gh) : t ? t->gh : d->gh;
        uint32_t g[4];
        scissor_rect(st.scissor, gfw, gfh, g);
        scale_rect(tsc, g, fw, fh, sc);
    }
    VkRect2D s2 = { { (int32_t)sc[0], (int32_t)sc[1] }, { sc[2], sc[3] } };
    F.vkCmdSetScissor(b.cb, 0, 1, &s2);
    F.vkCmdSetStencilReference(b.cb, VK_STENCIL_FACE_FRONT_AND_BACK, ra.stencil_ref);
    // polygon offset: the guest's units are the depth format's resolution steps, as Vulkan's
    // the engine's scaling (vk_eng_set_depth_bias): units in 2^-24 steps, a Z16 surface's in 2^-16.
    // NVIDIA's unit on a D24 surface is two of the RSX's (RPCS3 VKDraw.cpp, derived on hardware:
    // the bias halved there); the castle's shadow map sat 10 steps of 2^-24 deeper than RPCS3's
    // until it was (2026-11-09). DOTHEROES_PPFX_BIAS_NV=0: not halved.
    float units = ra.poly_offset_units * (sf.depth_format == 1 ? 256.0f : 1.0f);
    if (df == VK_FORMAT_D24_UNORM_S8_UINT && nvidia_d24_bias_half()) units *= 0.5f;
    // M11.2f: the slope factor times the scale -- the depth's slope per pixel is 1/sc of the guest's
    if (ra.poly_offset_fill) F.vkCmdSetDepthBias(b.cb, units, 0.0f, ra.poly_offset_factor * tsc);
    else F.vkCmdSetDepthBias(b.cb, 0.0f, 0.0f, 0.0f);
    float bc[4];   // beta.7 (issue #20): the blend colour the game set (before: always 0 -- the temples' water and lava)
    blend_constants(st, bc);
    F.vkCmdSetBlendConstants(b.cb, bc);
    F.vkCmdBindDescriptorSets(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_pl, 0, 1, &set, 0, nullptr);
    F.vkCmdBindVertexBuffers(b.cb, 0, 1, &vbuf, &o_v);
    F.vkCmdBindIndexBuffer(b.cb, ibuf, o_i, VK_INDEX_TYPE_UINT32);
    occ_begin(b, r, tsc);
    F.vkCmdDrawIndexed(b.cb, n_draw, 1, 0, 0, 0);
    occ_end(b);
    if (!pass_merge()) F.vkCmdEndRenderPass(b.cb);   // else left open for the next draw
    mark(b, kSectDraw);
    prof.mark(kApCommands);
    if (t) { t->written = 1; t->asp_frame = r->frame + 1; target_watch_note(t, sf.color_location[0] ? 1u : 0u, sf.color_offset[0], sf.color_pitch[0]); }
    if (d) d->written = 1;
    b.records++;
    stats().n_asp_draws++;
    if (t) compare_after(b, r, t, W, H);   // DOTHEROES_ASP_COMPARE_DRAWS
}

void clear(const Rec* r)
{
    Batch& b = batch(r->frame);
    wait_for(b, r);
    if (r->naclear) asp_clears(b, r);   // R6: the clears made before it (the game's, asp's)
    const Surface& sf = r->st.surface;
    uint32_t bpp = 0;
    const VkFormat rt = (VkFormat)surface_vkformat(sf.color_format, &bpp);
    if (!sf.width || !sf.height || sf.color_target != 1) { unsupported(r, "clear target"); return; }
    apply_handoffs(b, r);
    Img* t = target_image(sf.color_location[0] ? 1u : 0u, sf.color_offset[0], rt, bpp, sf.width, sf.height);
    if (!t) { unsupported(r, "clear target image"); return; }
    const uint32_t c = r->st.clear_color;   // cellGcmSetClearColor's ARGB
    VkClearColorValue cv;
    cv.float32[0] = (float)(c >> 16 & 0xFF) / 255.0f; cv.float32[1] = (float)(c >> 8 & 0xFF) / 255.0f;
    cv.float32[2] = (float)(c & 0xFF) / 255.0f; cv.float32[3] = (float)(c >> 24 & 0xFF) / 255.0f;
    // the engine's eng_clear_rect, in the guest's pixels (M11.2f: then the target's)
    const uint32_t cw = sf.width < t->gw ? sf.width : t->gw, ch = sf.height < t->gh ? sf.height : t->gh;
    uint32_t gr[4], rc[4];
    scissor_rect(r->st.scissor, cw, ch, gr);
    if (!gr[2] || !gr[3]) return;
    scale_rect(t->sc, gr, t->w, t->h, rc);
    if (gr[0] == 0 && gr[1] == 0 && gr[2] >= cw && gr[3] >= ch) {
        access(b.cb, t, kCopyDst);
        VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        F.vkCmdClearColorImage(b.cb, t->img, layout_of(t), &cv, 1, &rg);
    } else {
        access(b.cb, t, kAttach);
        VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rbi.renderPass = render_pass(rt); rbi.framebuffer = framebuffer(t);
        rbi.renderArea = { { 0, 0 }, { t->w, t->h } };
        F.vkCmdBeginRenderPass(b.cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        VkClearAttachment ca = { VK_IMAGE_ASPECT_COLOR_BIT, 0, {} };
        ca.clearValue.color = cv;
        VkClearRect cr = { { { (int32_t)rc[0], (int32_t)rc[1] }, { rc[2], rc[3] } }, 0, 1 };
        F.vkCmdClearAttachments(b.cb, 1, &ca, 1, &cr);
        F.vkCmdEndRenderPass(b.cb);
    }
    mark(b, kSectDraw);
    t->written = 1;
    stats().n_clears++;
}

// M11.2f: a rectangle of an image in the guest's pixels, where a copy into a buffer can take it at the guest's size:
// the image itself (not scaled), or a scratch image of that size the rectangle is blitted into (linear). x, y set to
// the rectangle's place in what is returned. Recorded in b.
std::map<std::tuple<VkFormat, uint32_t, uint32_t>, Img*> s_down;
Img* guest_sized(Batch& b, Img* o, uint32_t& x, uint32_t& y, uint32_t w, uint32_t h)
{
    if (o->sc == 1.0f) return o;
    Img*& tmp = s_down[std::make_tuple(o->fmt, w, h)];
    if (!tmp) tmp = make_image(o->fmt, w, h, 1, o->bpp, false);
    if (!tmp) return nullptr;
    access(b.cb, o, kCopySrc);
    access(b.cb, tmp, kCopyDst);
    const uint32_t in[4] = { x, y, w, h };
    uint32_t n[4];
    scale_rect(o->sc, in, o->w, o->h, n);
    VkImageBlit bl = {};
    bl.srcSubresource = bl.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    bl.srcOffsets[0] = { (int32_t)n[0], (int32_t)n[1], 0 };
    bl.srcOffsets[1] = { (int32_t)(n[0] + n[2]), (int32_t)(n[1] + n[3]), 1 };
    bl.dstOffsets[1] = { (int32_t)w, (int32_t)h, 1 };
    F.vkCmdBlitImage(b.cb, o->img, layout_of(o), tmp->img, layout_of(tmp), 1, &bl, VK_FILTER_LINEAR);
    mark(b, kSectCopy);
    x = y = 0;
    return tmp;
}

// ---- the thread ------------------------------------------------------------------------------

bool init()
{
    while (rsx_vk_bridge_device(&D)) std::this_thread::sleep_for(std::chrono::milliseconds(50));
#define X(f) F.f = (PFN_##f)D.get_device_proc(D.device, #f); if (!F.f) { fail(#f, VK_ERROR_INITIALIZATION_FAILED); return false; }
    PPFX_VK_DEVICE(X)
#undef X
    pass_wrap_install();
    F.GetPhysicalDeviceMemoryProperties =
        (PFN_vkGetPhysicalDeviceMemoryProperties)D.get_instance_proc(D.instance, "vkGetPhysicalDeviceMemoryProperties");
    F.GetPhysicalDeviceProperties =
        (PFN_vkGetPhysicalDeviceProperties)D.get_instance_proc(D.instance, "vkGetPhysicalDeviceProperties");
    F.GetPhysicalDeviceFormatProperties =
        (PFN_vkGetPhysicalDeviceFormatProperties)D.get_instance_proc(D.instance, "vkGetPhysicalDeviceFormatProperties");
    F.GetPhysicalDeviceMemoryProperties(D.phys, &s_mem);
    VkPhysicalDeviceProperties props;
    F.GetPhysicalDeviceProperties(D.phys, &props);
    s_ts_period = props.limits.timestampPeriod;
    {
        const char* e = getenv("DOTHEROES_PPFX_BARRIERS");
        s_full = e && !strcmp(e, "full");
        char line[240];
        snprintf(line, sizeof line, "render: on %s queue of family %u (%s); barriers %s", D.shared_queue ? "the backend's" : "a second",
                 D.queue_family, props.deviceName, s_full ? "full (every image in GENERAL)" : "per image (tracked hazards)");
        report_add(line);
    }
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pci.queueFamilyIndex = D.queue_family;
    if (F.vkCreateCommandPool(D.device, &pci, nullptr, &s_pool) != VK_SUCCESS) return false;
    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    // The textures: a program's translation declares them either as one array of sixteen 2D images at binding 16
    // (rsx_tex[16]), or -- when a unit it samples is a cube map (or a volume) -- each unit on its own, unit u at
    // binding 16 + u, so a cube unit can be a TextureCube (the runtime's rsx_fp_decompiler.c, its texture bank).
    // The layout holds both: binding 16 an array of sixteen, bindings 17-31 one image each (M11.1b, B-008: with only
    // the array, a per-unit program's units 1-15 -- the metal slime's cube map, its normal and shadow maps -- read
    // nothing at all).
    VkDescriptorSetLayoutBinding lb[4 + 15] = {
        { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, nullptr },
        { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, nullptr },
        { 16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr },
        { 48, VK_DESCRIPTOR_TYPE_SAMPLER, 16, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr } };
    for (uint32_t u = 1; u < 16; u++)
        lb[3 + u] = { 16 + u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
    VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    lci.bindingCount = 4 + 15; lci.pBindings = lb;
    F.vkCreateDescriptorSetLayout(D.device, &lci, nullptr, &s_dsl);
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    plci.setLayoutCount = 1; plci.pSetLayouts = &s_dsl;
    F.vkCreatePipelineLayout(D.device, &plci, nullptr, &s_pl);
    pcache_open();     // M9.2: the pipelines kept on disk, and the recipes they are made from
    recipes_open();
    for (Batch& b : s_b) {
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ai.commandPool = s_pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
        F.vkAllocateCommandBuffers(D.device, &ai, &b.cb);
        VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        F.vkCreateFence(D.device, &fi, nullptr, &b.fence);
        VkDescriptorPoolSize ps[3] = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * kSets },
                                       { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, (16 + 15) * kSets },
                                       { VK_DESCRIPTOR_TYPE_SAMPLER, 16 * kSets } };
        VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        dpi.maxSets = kSets; dpi.poolSizeCount = 3; dpi.pPoolSizes = ps;
        F.vkCreateDescriptorPool(D.device, &dpi, nullptr, &b.dp);
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = kQueries;
        F.vkCreateQueryPool(D.device, &qi, nullptr, &b.qp);
        {   // R6: occlusion
            VkQueryPoolCreateInfo oi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
            oi.queryType = VK_QUERY_TYPE_OCCLUSION; oi.queryCount = kOcc;
            F.vkCreateQueryPool(D.device, &oi, nullptr, &b.occ);
        }
        static int dev_up = -1;
        if (dev_up < 0) { const char* e = getenv("DOTHEROES_PPFX_UPLOAD"); dev_up = !(e && !strcmp(e, "host")); }
        if (!make_buffer(b.up, kUpload, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                            VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         false, dev_up != 0))
            return false;
    }
    // The placeholder every unit without a texture samples: one the program
    // does not read, and one it reads while the game has it disabled (the
    // report's disabled_unit_draws counts those draws: none in the first
    // dungeon, the castle or the field, 2026-11-07). The engine's 1x1
    // magenta by default; DOTHEROES_PPFX_DUMMY=zero (0,0,0,0) or black
    // (0,0,0,1) for a comparison where such draws occur.
    {
        Batch& b = batch(0);
        s_dummy = make_image(VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 4, false);
        access(b.cb, s_dummy, kCopyDst);
        const char* dv = getenv("DOTHEROES_PPFX_DUMMY");
        const bool zero = dv && !strcmp(dv, "zero"), black = dv && !strcmp(dv, "black"), magenta = !zero && !black;
        const uint8_t texel[4] = { (uint8_t)(magenta ? 0xFF : 0), 0, (uint8_t)(magenta ? 0xFF : 0),
                                   (uint8_t)(zero ? 0 : 0xFF) };
        if (!magenta)
            fprintf(stderr, "[ppfx] the placeholder texture: %s (DOTHEROES_PPFX_DUMMY)\n", zero ? "zero" : "opaque black");
        const VkDeviceSize at = upload(b, texel, 4, 16);
        VkBufferImageCopy c = {};
        c.bufferOffset = at; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.imageExtent = { 1, 1, 1 };
        F.vkCmdCopyBufferToImage(b.cb, b.up.b, s_dummy->img, layout_of(s_dummy), 1, &c);
        access(b.cb, s_dummy, kSampled);
        submit();
        Sampler ds = {};
        ds.min_filter = 2; ds.mag_filter = 2; ds.wrap_s = ds.wrap_t = ds.wrap_r = 3;
        s_dummy_smp = sampler(ds);
    }
    for (VkSemaphore& sem : s_present_sem) {   // R6's native present
        VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        F.vkCreateSemaphore(D.device, &sci, nullptr, &sem);
    }
    const char* d = getenv("DOTHEROES_PPFX_DUMP");
    snprintf(s_dump, sizeof s_dump, "%s", d && *d ? d : "");
#ifdef _WIN32
    if (s_dump[0]) CreateDirectoryA(s_dump, NULL);
#endif
    s_ready = 1;
    return true;
}

std::atomic<int> s_idle{0};   // the thread has submitted everything walked and waits

// ---- R6: occlusion reports (docs/NATIVE_R6.md section 5) -------------------------------------
// The RSX's zpass counter, as the records drive it: cellGcmSetClearReport
// starts a new count, every draw made with zpass counting on adds the samples
// that pass its depth and stencil tests (one precise occlusion query each),
// cellGcmSetReport writes the count so far into the report and
// cellGcmSetTransferReportData copies reports to the game's buffer. Written
// into guest memory when the batch with them completes (the GPU has the
// counts), in record order: a transfer after the reports before it, the pad
// word last; main-memory colour targets the records drew into written back
// first (PPFX's probe reads its 1x1 target when its query is done).

}  // namespace
}  // namespace ppfx
extern "C" void cellGcm_report_write_pub(uint32_t index, uint32_t location, uint32_t value);
extern "C" int cellGcm_report_copy_pub(uint32_t index, uint32_t location, uint32_t io_out, uint32_t count);
extern "C" uint32_t cellGcm_io2ea_pub(uint32_t io);
extern "C" int rsx_texture_argb_is_rgba(void);
namespace ppfx {
namespace {

std::vector<uint64_t> s_occ_set;   // the queries counted since the last clear
uint64_t s_occ_gid = 0;
int occ_legacy();
int occ_on()
{
    if (s_occ_on < 0) { const char* e = getenv("DOTHEROES_R6_OCCLUSION"); s_occ_on = e && *e == '1' && !occ_legacy(); }
    return s_occ_on;
}
void occ_begin(Batch& b, const Rec* r, float scale)
{
    if (!r->st.raster.zpass_count || !occ_on() || !b.occ || b.nocc >= kOcc) { b.occ_gid.reserve(0); return; }
    F.vkCmdBeginQuery(b.cb, b.occ, b.nocc, VK_QUERY_CONTROL_PRECISE_BIT);
    const uint64_t gid = s_occ_gid++;
    b.occ_gid.push_back(gid);
    b.occ_area.push_back(scale * scale);
    s_occ_set.push_back(gid);
    b.nocc++;
    s_occ_open = true;
    stats().occ_draws++;
}
void occ_end(Batch& b)
{
    if (!s_occ_open) return;
    F.vkCmdEndQuery(b.cb, b.occ, b.nocc - 1);
    s_occ_open = false;
}

// main-memory colour targets the records drew into since their last write-back
struct WriteBack { uint32_t ea, pitch, w, h, bpp; VkFormat fmt; Buf buf; };
void report_op(const Rec* r)
{
    if (occ_legacy()) {   // R7, DOTHEROES_R7_OCCLUSION=legacy: as the previous port's walker wrote them
        if (r->rep_op == kRepReport) { cellGcm_report_write_pub(r->rep_index, r->rep_loc, r->rep_type == 1 ? 0xFFFFu : 0u); stats().r7_legacy_reports++; }
        else if (r->rep_op == kRepTransfer) stats().r7_legacy_transfers_dropped++;
        return;
    }
    Batch& b = batch(r->frame);
    wait_for(b, r);
    if (r->rep_op == kRepClear) { s_occ_set.clear(); return; }
    if (r->rep_op == kRepReport) {
        if (r->rep_type != 1) stats().occ_other_types++;   // ZCULL statistics: never seen; written as 0
        std::vector<uint64_t> gids = r->rep_type == 1 ? s_occ_set : std::vector<uint64_t>();
        const uint32_t index = r->rep_index, loc = r->rep_loc;
        b.done.push_back([gids, index, loc] {
            uint64_t sum = 0;
            for (uint64_t g : gids) sum += s_occ_val[g & 0xFFFFu];
            const uint32_t v = sum > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)sum;
            cellGcm_report_write_pub(index, loc, v);
            stats().occ_reports++;
            stats().occ_sum_last = v;
        });
        return;
    }
    // a transfer: the main-memory targets first
    std::vector<WriteBack> wb;
    for (auto& kv : s_targets) {
        Img* t = kv.second;
        if ((kv.first >> 32) != 1 || !t || !t->main_dirty) continue;
        t->main_dirty = 0;
        WriteBack w;
        w.ea = cellGcm_io2ea_pub((uint32_t)kv.first); w.pitch = t->guest_pitch ? t->guest_pitch : t->w * t->bpp;
        w.w = t->w; w.h = t->h; w.bpp = t->bpp; w.fmt = t->fmt;
        if (!w.ea || !make_buffer(w.buf, (VkDeviceSize)t->w * t->h * t->bpp, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) continue;
        access(b.cb, t, kCopySrc);
        VkBufferImageCopy c = {};
        c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        c.imageExtent = { t->w, t->h, 1 };
        F.vkCmdCopyImageToBuffer(b.cb, t->img, layout_of(t), w.buf.b, 1, &c);
        mark(b, kSectReadback);
        wb.push_back(w);
    }
    const uint32_t index = r->rep_index, io = r->rep_io, count = r->rep_count ? r->rep_count : 1;
    b.done.push_back([wb, index, io, count] {
        const bool as_is = rsx_texture_argb_is_rgba() != 0;
        for (const WriteBack& w : wb) {
            if (w.bpp == 4 && (w.fmt == VK_FORMAT_R8G8B8A8_UNORM || w.fmt == VK_FORMAT_B8G8R8A8_UNORM)) {
                const bool bgra = w.fmt == VK_FORMAT_B8G8R8A8_UNORM;
                for (uint32_t y = 0; y < w.h; y++) {
                    if ((uint64_t)w.ea + (uint64_t)y * w.pitch + w.w * 4 > 0xE0000000ull) break;
                    uint8_t* d = vm_base + w.ea + y * w.pitch;
                    const uint8_t* sp = w.buf.p + (size_t)y * w.w * 4;
                    for (uint32_t x = 0; x < w.w; x++, d += 4, sp += 4) {
                        if (as_is) { memcpy(d, sp, 4); continue; }
                        d[0] = sp[3]; d[1] = bgra ? sp[2] : sp[0]; d[2] = sp[1]; d[3] = bgra ? sp[0] : sp[2];
                    }
                }
                stats().occ_writebacks++;
            } else if (w.bpp == 2 && w.fmt == VK_FORMAT_R5G6B5_UNORM_PACK16) {   // the guest's words are big-endian
                for (uint32_t y = 0; y < w.h; y++) {
                    if ((uint64_t)w.ea + (uint64_t)y * w.pitch + w.w * 2 > 0xE0000000ull) break;
                    uint8_t* d = vm_base + w.ea + y * w.pitch;
                    const uint8_t* sp = w.buf.p + (size_t)y * w.w * 2;
                    for (uint32_t x = 0; x < w.w; x++, d += 2, sp += 2) { d[0] = sp[1]; d[1] = sp[0]; }
                }
                stats().occ_writebacks++;
            }
            F.vkDestroyBuffer(D.device, w.buf.b, nullptr);
            F.vkFreeMemory(D.device, w.buf.m, nullptr);
        }
        std::atomic_thread_fence(std::memory_order_release);
        if (cellGcm_report_copy_pub(index, 0 /* LOCAL */, io, count)) stats().occ_transfers++;
    });
}


// ---- R7: the walker's synchronisation, done by the consumer (docs/NATIVE_R7.md) -------------
// The records arrive once the game's flush would have submitted them
// (queue().flushed), and this thread is the title's whole GPU: what the RSX
// would write back for the title is written here, at the stage the RSX
// would have written it --
//   consumed (the front end has passed the command): a command label, the
//     wait for a label;
//   completed (the work before it has finished): a back-end or texture-read
//     label, the reference cellGcmFinish waits on, reports;
//   presented: a flip (cellGcm_native_flip_executed, once its present is
//     submitted after the frame's work).
// Every guest input of a record is read while this thread consumes it --
// after the flush, before any of those writes that follow it -- so the
// title's own synchronisation keeps the bytes as they were until they are
// taken (the rule; section 2 of the R7 document has the evidence).

}  // namespace
}  // namespace ppfx
extern "C" void cellGcm_label_write_pub(uint32_t index, uint32_t value);
extern "C" uint32_t cellGcm_label_read_pub(uint32_t index);
extern "C" void cellGcm_native_ref(uint32_t value);
extern "C" void cellGcm_native_flip_executed(uint32_t buffer_id);
namespace ppfx {
namespace {

int r7_on()
{
#ifdef DOTHEROES_NATIVE_RELEASE
    return 1;
#else
    static int on = -1;
    if (on < 0) { const char* e = getenv("DOTHEROES_R7"); on = e && *e == '1'; }
    return on;
#endif
}
// DOTHEROES_R7_OCCLUSION=legacy: reports as the previous port wrote them (a
// fixed count of 0xFFFF, no zpass counting, the report copies never made) --
// kept apart from the real counts until they are compared with RPCS3
int occ_legacy()
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("DOTHEROES_R7_OCCLUSION"); on = e && !strcmp(e, "legacy"); }
    return on;
}

// Work done when everything recorded so far has completed on the GPU: in the
// open batch (submitted now, so the write is not held for a frame), or with
// the last batch submitted, or at once when none is in flight
void when_complete(std::function<void()> f)
{
    Batch& cur = s_b[s_cur];
    if (cur.open) { cur.done.push_back(std::move(f)); submit(); return; }
    Batch* last = nullptr;
    for (Batch& b : s_b) if (b.pending && (!last || b.seq > last->seq)) last = &b;
    if (last) last->done.push_back(std::move(f));
    else f();
}

void label_op(const Rec* r)
{
    const uint32_t i = r->lab_index, v = r->lab_value;
    if (r->lab_stage == 0) { cellGcm_label_write_pub(i, v); stats().r7_labels_done++; return; }
    when_complete([i, v] { cellGcm_label_write_pub(i, v); stats().r7_labels_done++; });
}

void ref_op(const Rec* r)
{
    const uint32_t v = r->lab_value;
    when_complete([v] { cellGcm_native_ref(v); stats().r7_refs_done++; });
}

// The front end waits until the label holds the value: the PPU writes it,
// or one of this thread's own completions does -- so the open batch goes and
// completed batches retire while waiting (1 s at most: counted)
void wait_op(const Rec* r)
{
    if (cellGcm_label_read_pub(r->lab_index) == r->lab_value) return;
    const uint64_t t0 = now_ns();
    stats().r7_wait_spins++;
    if (s_b[s_cur].open) submit();
    while (cellGcm_label_read_pub(r->lab_index) != r->lab_value) {
        for (Batch& b : s_b) if (retire_ready(b)) retire(b);
        if (s_stop.load() || now_ns() - t0 > 1000000000ull) { stats().r7_wait_timeouts++; break; }
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    stats().r7_wait_us += (now_ns() - t0) / 1000;
}

// A PPFX draw's vertex bytes and small textures, taken now (R7: at
// consumption, after the flush), into the record -- the ranges the recorder
// named at the call
void capture(Rec* r)
{
    uint64_t bytes = 0;
    r->vdata.clear();
    for (uint32_t k = 0; k < r->nvr; k++) {
        VtxRange& v = r->vr[k];
        const uint32_t ea = cellGcmResolveLocated(v.location == 0, v.offset);
        v.at = (uint32_t)r->vdata.size();
        if (ea >= 0x10000u && (uint64_t)ea + v.bytes <= 0xE0000000ull) r->vdata.insert(r->vdata.end(), vm_base + ea, vm_base + ea + v.bytes);
        else r->vdata.resize(r->vdata.size() + v.bytes);
        bytes += v.bytes;
    }
    const bool at_flush = tex_taken_at_flush(r, queue());
    if (!at_flush) r->tdata.clear();
    for (uint32_t k = 0; k < r->ntex && !at_flush; k++) {
        VtxRange& t = r->tex[k];
        const Texture& tx = r->st.tex[t.location & 15u];
        const uint32_t ea = cellGcmResolveLocated(tx.location == 0, t.offset);
        t.at = (uint32_t)r->tdata.size();
        if (ea >= 0x10000u && (uint64_t)ea + t.bytes <= 0xE0000000ull) r->tdata.insert(r->tdata.end(), vm_base + ea, vm_base + ea + t.bytes);
        else r->tdata.resize(r->tdata.size() + t.bytes);
        bytes += t.bytes;
    }
    r->deferred = 0;
    stats().r7_deferred++;
    stats().r7_deferred_bytes += bytes;
}


// ---- R7: the capture check (DOTHEROES_R7_CAPTURE_CHECK=1, development) --------------------
// The rule R7 relies on: a record's guest bytes are the game's until its
// flush, and from the flush until the native renderer's write that follows
// the record (a label, a report, the flip's completion) the game does not
// write them -- so taking them anywhere in that window gives the bytes the
// RSX would have read. Checked, not assumed: each input range hashed at the
// flush (the game's thread, ppfx_recorder.cpp r7_publish) and again as this
// thread takes it; a difference is a write inside the window, counted and
// named (which record, which range).
}  // namespace

int r7_capture_check()
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("DOTHEROES_R7_CAPTURE_CHECK"); on = e && *e == '1'; }
    return on;
}

void r7_input_hashes(const Rec* r, std::vector<uint64_t>& out, std::vector<std::string>* what,
                     std::vector<uint8_t>* taken_at_flush)
{
    out.clear();
    if (what) what->clear();
    if (taken_at_flush) taken_at_flush->clear();
    char w[160];
    auto add = [&](uint32_t ea, uint64_t bytes, const char* name) {
        if (!bytes || bytes > (64u << 20) || ea < 0x10000u || (uint64_t)ea + bytes > 0xE0000000ull) { out.push_back(0); }
        else { out.push_back(fast_hash(vm_base + ea, (size_t)bytes, 0xC0FFEEull)); stats().cc_bytes += bytes; }
        if (what) what->push_back(name);
    };
    if (r->kind != kAspDraw && r->kind != kDraw) return;
    for (uint32_t i = 0; i < r->nvr; i++) {
        const VtxRange& v = r->vr[i];
        snprintf(w, sizeof w, "vertex range %u (%u:%08X, %u bytes)", i, v.location, v.offset, v.bytes);
        add(cellGcmResolveLocated(v.location == 0, v.offset), v.bytes, w);
    }
    if (r->kind == kAspDraw && r->idx_ea) {
        snprintf(w, sizeof w, "index buffer %08X (%u indices)", r->idx_ea, r->count);
        add(r->idx_ea, (uint64_t)r->count * (r->idx_type == 2 ? 2u : 4u), w);
    }
    for (uint32_t k = 0; k < r->nneed; k++) {
        const Need& n = r->need[k];
        if (n.unit >= 16 || n.drawn) continue;   // a native image: no guest bytes to take (DXT ones are guest bytes)
        const Texture& t = r->st.tex[n.unit];
        if (t.cubemap) continue;
        rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
        const uint32_t nlv = rsx_texture_mip_chain(t.format, t.width, t.height, t.mipmap, t.pitch, lv);
        const uint32_t bytes = nlv ? lv[nlv - 1].offset + lv[nlv - 1].tl.face_bytes : 0;
        snprintf(w, sizeof w, "texture unit %u (format %02X %ux%u mips %u at %u:%08X, %u bytes)", n.unit, t.format, t.width,
                 t.height, t.mipmap, t.location, t.offset, bytes);
        add(cellGcmResolveLocated(t.location == 0, t.offset), bytes, w);
        if (taken_at_flush) {
            bool snap = false;
            for (uint32_t j = 0; j < r->ntex && tex_taken_at_flush(r, queue()); j++) snap |= r->tex[j].location == n.unit;
            taken_at_flush->resize(out.size(), 0);
            taken_at_flush->back() = snap ? 1 : 0;
        }
    }
}

namespace {
std::mutex s_cc_lock;
std::map<std::string, uint64_t> s_cc_changed;   // which input, of what kind of record -> times written inside the window
void capture_compare(const Rec* r)
{
    std::vector<uint64_t> now;
    std::vector<std::string> what;
    std::vector<uint8_t> snap;
    r7_input_hashes(r, now, &what, &snap);
    Stats& st = stats();
    st.cc_records++;
    st.cc_ranges += now.size();
    bool changed = false;
    for (size_t i = 0; i < now.size() && i < r->fhash.size(); i++) {
        if (now[i] == r->fhash[i]) continue;
        // a texture taken at the flush: the renderer draws with those bytes,
        // the rewrite came after them (counted apart)
        if (i < snap.size() && snap[i]) { st.cc_flush_taken_changed++; continue; }
        changed = true;
        st.cc_changed_ranges++;
        std::lock_guard<std::mutex> g(s_cc_lock);
        std::string key = std::string(r->kind == kAspDraw ? (r->game_arrays ? "game draw-arrays" : "asp draw") : "PPFX draw") + ": " + what[i];
        if (s_cc_changed[key]++ == 0 && s_cc_changed.size() <= 40) {
            char line[300];
            snprintf(line, sizeof line, "r7 capture check: record %llu (frame %u) %s written between the flush and its capture",
                     (unsigned long long)r->seq, r->frame, key.c_str());
            report_add(line);
        }
    }
    if (changed) st.cc_changed_records++;
}


// R7: a 2D transfer (cellGcmSetTransferImage) -- the post-boss warp's
// capture of the frame shown is one (docs/NATIVE_R4.md section 11). A
// source the native renderer drew is copied on the GPU into a native image
// at the destination (what later draws sample there), and that image is
// written back into the destination's guest memory once the copy has
// completed (the bytes the RSX would have left there). A source in guest
// memory is copied as bytes, now; a native image at the destination is then
// older than its memory and goes.
// DOTHEROES_R7_XFER_DUMP=<dir> (the warp session): each transfer's result as
// the copy left it in guest memory, a PPM per copy (xfer_<seq>.ppm)
void xfer_dump(uint64_t seq, const uint8_t* px, uint32_t w, uint32_t h, uint32_t stride, bool guest_argb, bool bgra)
{
    static const char* dir = getenv("DOTHEROES_R7_XFER_DUMP");
    if (!dir || !*dir) return;
#ifdef _WIN32
    CreateDirectoryA(dir, NULL);
#endif
    char path[600];
    snprintf(path, sizeof path, "%s/xfer_%llu.ppm", dir, (unsigned long long)seq);
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t* p = px + (size_t)y * stride + x * 4u;
            uint8_t rgb[3];
            if (guest_argb) { rgb[0] = p[1]; rgb[1] = p[2]; rgb[2] = p[3]; }       // A R G B in guest memory
            else if (bgra) { rgb[0] = p[2]; rgb[1] = p[1]; rgb[2] = p[0]; }
            else { rgb[0] = p[0]; rgb[1] = p[1]; rgb[2] = p[2]; }
            fwrite(rgb, 1, 3, f);
        }
    fclose(f);
}

void transfer_op(const Rec* r)
{
    Stats& st = stats();
    st.r7_xfers++;
    const uint32_t w = r->x_w, h = r->x_h, bpp = r->x_bpp;
    if (!w || !h || (bpp != 2 && bpp != 4) || w > 8192 || h > 8192) { st.r7_xfer_unsupported++; return; }
    auto it = s_targets.find(akey(r->xs_loc, r->xs_off));
    Img* s = it != s_targets.end() && it->second && it->second->written ? it->second : nullptr;
    if (s) {
        if (s->bpp != bpp || r->xs_x + w > s->gw || r->xs_y + h > s->gh) {
            st.r7_xfer_unsupported++;
            char line[200];
            snprintf(line, sizeof line, "render: transfer from %u:%08X (a native %ux%u image, %u bytes a pixel) not done: %ux%u at %u,%u, "
                     "%u bytes a pixel", r->xs_loc, r->xs_off, s->w, s->h, s->bpp, w, h, r->xs_x, r->xs_y, bpp);
            report_add(line);
            return;
        }
        Batch& b = batch(r->frame);
        wait_for(b, r);
        Img* d = target_image(r->xd_loc, r->xd_off, s->fmt, s->bpp, r->xd_x + w, r->xd_y + h);
        if (!d || d == s) { st.r7_xfer_unsupported++; return; }
        access(b.cb, s, kCopySrc);
        access(b.cb, d, kCopyDst);
        {   // M11.2f: each rectangle at its image's scale -- the same size copied, another blitted
            const uint32_t si[4] = { r->xs_x, r->xs_y, w, h }, di[4] = { r->xd_x, r->xd_y, w, h };
            uint32_t sn[4], dn[4];
            scale_rect(s->sc, si, s->w, s->h, sn);
            scale_rect(d->sc, di, d->w, d->h, dn);
            if (sn[2] == dn[2] && sn[3] == dn[3]) {
                VkImageCopy c = {};
                c.srcSubresource = c.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                c.srcOffset = { (int32_t)sn[0], (int32_t)sn[1], 0 };
                c.dstOffset = { (int32_t)dn[0], (int32_t)dn[1], 0 };
                c.extent = { sn[2], sn[3], 1 };
                F.vkCmdCopyImage(b.cb, s->img, layout_of(s), d->img, layout_of(d), 1, &c);
            } else {
                VkImageBlit bl = {};
                bl.srcSubresource = bl.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                bl.srcOffsets[0] = { (int32_t)sn[0], (int32_t)sn[1], 0 };
                bl.srcOffsets[1] = { (int32_t)(sn[0] + sn[2]), (int32_t)(sn[1] + sn[3]), 1 };
                bl.dstOffsets[0] = { (int32_t)dn[0], (int32_t)dn[1], 0 };
                bl.dstOffsets[1] = { (int32_t)(dn[0] + dn[2]), (int32_t)(dn[1] + dn[3]), 1 };
                F.vkCmdBlitImage(b.cb, s->img, layout_of(s), d->img, layout_of(d), 1, &bl, VK_FILTER_LINEAR);
            }
        }
        mark(b, kSectCopy);
        d->written = 1;
        d->guest_pitch = r->xd_pitch;
        // the destination's guest memory, once the copy has completed
        const uint32_t dea = cellGcmResolveLocated(r->xd_loc == 0, r->xd_off);
        Buf wb;
        if (bpp == 4 && dea >= 0x10000u && (uint64_t)dea + (uint64_t)r->xd_pitch * (r->xd_y + h) <= 0xE0000000ull &&
            (d->fmt == VK_FORMAT_R8G8B8A8_UNORM || d->fmt == VK_FORMAT_B8G8R8A8_UNORM) &&
            make_buffer(wb, (VkDeviceSize)w * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) {
            uint32_t gx = r->xd_x, gy = r->xd_y;
            Img* g = guest_sized(b, d, gx, gy, w, h);   // M11.2f: the guest's memory at the guest's size
            if (!g) g = d;
            access(b.cb, g, kCopySrc);
            VkBufferImageCopy bc = {};
            bc.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            bc.imageOffset = { (int32_t)gx, (int32_t)gy, 0 };
            bc.imageExtent = { w, h, 1 };
            F.vkCmdCopyImageToBuffer(b.cb, g->img, layout_of(g), wb.b, 1, &bc);
            mark(b, kSectReadback);
            const bool bgra = d->fmt == VK_FORMAT_B8G8R8A8_UNORM;
            const uint32_t pitch = r->xd_pitch, x0 = r->xd_x, y0 = r->xd_y;
            const uint64_t seq = r->seq;
            b.done.push_back([wb, dea, pitch, x0, y0, w, h, bgra, seq] {
                const bool as_is = rsx_texture_argb_is_rgba() != 0;
                xfer_dump(seq, wb.p, w, h, w * 4u, false, bgra);
                for (uint32_t y = 0; y < h; y++) {
                    uint8_t* dp = vm_base + dea + (uint64_t)(y0 + y) * pitch + x0 * 4u;
                    const uint8_t* sp = wb.p + (size_t)y * w * 4;
                    for (uint32_t x = 0; x < w; x++, dp += 4, sp += 4) {
                        if (as_is) { memcpy(dp, sp, 4); continue; }
                        dp[0] = sp[3]; dp[1] = bgra ? sp[2] : sp[0]; dp[2] = sp[1]; dp[3] = bgra ? sp[0] : sp[2];
                    }
                }
                F.vkDestroyBuffer(D.device, wb.b, nullptr);
                F.vkFreeMemory(D.device, wb.m, nullptr);
            });
        } else if (bpp == 2 && d->fmt == VK_FORMAT_R5G6B5_UNORM_PACK16 && dea >= 0x10000u &&
                   (uint64_t)dea + (uint64_t)r->xd_pitch * (r->xd_y + h) <= 0xE0000000ull &&
                   make_buffer(wb, (VkDeviceSize)w * h * 2, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) {
            // a 565 surface's words, big-endian in the guest's memory
            uint32_t gx = r->xd_x, gy = r->xd_y;
            Img* g = guest_sized(b, d, gx, gy, w, h);   // M11.2f
            if (!g) g = d;
            access(b.cb, g, kCopySrc);
            VkBufferImageCopy bc = {};
            bc.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            bc.imageOffset = { (int32_t)gx, (int32_t)gy, 0 };
            bc.imageExtent = { w, h, 1 };
            F.vkCmdCopyImageToBuffer(b.cb, g->img, layout_of(g), wb.b, 1, &bc);
            mark(b, kSectReadback);
            const uint32_t pitch = r->xd_pitch, x0 = r->xd_x, y0 = r->xd_y;
            b.done.push_back([wb, dea, pitch, x0, y0, w, h] {
                for (uint32_t y = 0; y < h; y++) {
                    uint8_t* dp = vm_base + dea + (uint64_t)(y0 + y) * pitch + x0 * 2u;
                    const uint8_t* sp = wb.p + (size_t)y * w * 2;
                    for (uint32_t x = 0; x < w; x++, dp += 2, sp += 2) { dp[0] = sp[1]; dp[1] = sp[0]; }
                }
                F.vkDestroyBuffer(D.device, wb.b, nullptr);
                F.vkFreeMemory(D.device, wb.m, nullptr);
            });
        }
        return;
    }
    // guest memory to guest memory, as the bytes are now
    const uint32_t sea = cellGcmResolveLocated(r->xs_loc == 0, r->xs_off), dea = cellGcmResolveLocated(r->xd_loc == 0, r->xd_off);
    if (sea < 0x10000u || dea < 0x10000u ||
        (uint64_t)sea + (uint64_t)r->xs_pitch * (r->xs_y + h) > 0xE0000000ull ||
        (uint64_t)dea + (uint64_t)r->xd_pitch * (r->xd_y + h) > 0xE0000000ull) { st.r7_xfer_unsupported++; return; }
    for (uint32_t y = 0; y < h; y++)
        memmove(vm_base + dea + (uint64_t)(r->xd_y + y) * r->xd_pitch + r->xd_x * bpp,
                vm_base + sea + (uint64_t)(r->xs_y + y) * r->xs_pitch + r->xs_x * bpp, (size_t)w * bpp);
    if (bpp == 4) xfer_dump(r->seq, vm_base + dea + (uint64_t)r->xd_y * r->xd_pitch + r->xd_x * 4u, w, h, r->xd_pitch, true, false);
    auto dt = s_targets.find(akey(r->xd_loc, r->xd_off));
    if (dt != s_targets.end() && dt->second) {
        // M11.1b (B-007): a native image dropped for the guest's bytes -- said (the first 40), with its time
        static int said = 0;
        if (said++ < 40)
            fprintf(stderr, "[xfer] t=%.3f record %llu (frame %u): %ux%u from %u:%08X over the native image at %u:%08X "
                    "(%ux%u): the image dropped, the guest's bytes kept\n", compile_clock(), (unsigned long long)r->seq,
                    r->frame, w, h, r->xs_loc, r->xs_off, r->xd_loc, r->xd_off, dt->second->w, dt->second->h);
        s_retired.push_back(dt->second); stats().n_retired++; s_targets.erase(dt);
    }
}

// R6: the game's reads of a display buffer's memory (the snapshot's JPEG and
// PNG encoders, cellGcm_guest_read_surface on the game's thread) served from
// the native image once the native renderer presents the frames: everything
// published so far drawn, the image read back and written into guest memory
// as the engine's guest read writes it (rsx_draw_engine_guest_read: A, R, G,
// B bytes; TEX_RGBA=1 the image's own order). Other surfaces: the engine's.
}  // namespace
std::atomic<uint64_t> s_guest_reads{0}, s_guest_read_fail{0};
int guest_read_native(uint32_t loc, uint32_t off, uint32_t pitch, uint32_t w, uint32_t h)
{
    if (!g_dotheroes_native_present) return 0;
    // R7: what the game has flushed (the RSX executes nothing else); R6: everything published
    const uint64_t upto = (r7_on() ? queue().flushed : queue().put).load(std::memory_order_acquire);
    std::vector<uint8_t> rows;
    uint32_t nw = 0, nh = 0, nf = 0, nb = 0;
    if (readback_take(loc, off, upto, 10000, rows, &nw, &nh, &nf, &nb) || nb != 4) {
        s_guest_read_fail++;
        return 0;
    }
    const bool bgra = nf == (uint32_t)VK_FORMAT_B8G8R8A8_UNORM, as_is = rsx_texture_argb_is_rgba() != 0;
    const uint32_t ww = w < nw ? w : nw, hh = h < nh ? h : nh;
    for (uint32_t y = 0; y < hh; y++) {
        const uint32_t ea = cellGcmResolveLocated(loc == 0, off + y * pitch);
        if (!ea || ea + ww * 4 > 0xE0000000u) break;
        uint8_t* d = vm_base + ea;
        const uint8_t* sp = rows.data() + (size_t)y * nw * 4;
        for (uint32_t x = 0; x < ww; x++, d += 4, sp += 4) {
            if (as_is) { memcpy(d, sp, 4); continue; }
            d[0] = sp[3];                                         // A
            d[1] = bgra ? sp[2] : sp[0];                          // R
            d[2] = sp[1];                                         // G
            d[3] = bgra ? sp[0] : sp[2];                          // B
        }
    }
    s_guest_reads++;
    char line[160];
    snprintf(line, sizeof line, "r6: guest read of %u:%08X (%ux%u, pitch %u) from the native image", loc, off, w, h, pitch);
    report_add(line);
    return 1;
}
namespace {


// render state a draw uses that the native renderer does not carry out
void r7_unmodelled(const Raster& ra, uint32_t prim)
{
    if (ra.depth_bounds || ra.two_sided_stencil || ra.point_sprite) stats().r7_unmodelled_draws++;
    if (prim >= 2 && prim <= 4 && ra.line_width > 8) stats().r7_wide_line_draws++;
}

// ---- R6: the native present (docs/NATIVE_R6.md section 2) -----------------------------------

}  // namespace
}  // namespace ppfx
extern "C" void dotheroes_present_finish_async(void);   // main.cpp: the window present on the present thread
extern "C" int cellGcm_flip_immediate(void);
extern "C" void cellGcmTickFlip(void);
namespace ppfx {
namespace {


// A kFlip: the display buffer the flip names, as the native renderer drew
// it, blitted into the backend's present target on this queue, and the
// present's own submission (on the backend's queue) made to wait for that.
// The previous present is complete first (rsx_vk_bridge_present_prepare: the
// backend's queue is done reading the target). Then the flip counts as
// presented: the game's flip status follows (the flip gate).
// ---- M11.2f: the rendering resolution's changes ----------------------------------------------------------
// The scale for a resolution: the game's frame (16:9) at the largest size inside it -- the output's own size for 0x0
// (the window's client area, the display's in fullscreen; the game's size with no window). Within the device's image
// and framebuffer limits and half its device-local memory for the scaled targets; why it was lowered kept (s_res_why).
float scale_for(uint64_t req)
{
    uint32_t w = (uint32_t)(req >> 32), h = (uint32_t)req;
    if (!w || !h) {
        uint32_t ow = 0, oh = 0;
        rsx_vk_bridge_output_size(&ow, &oh);
        if (!ow || !oh) return 1.0f;
        w = ow; h = oh;
    }
    float s = std::min((float)w / (float)s_frame_gw, (float)h / (float)s_frame_gh);
    s = std::max(0.25f, std::min(s, 8.0f));
    s = roundf(s * 1000.0f) / 1000.0f;
    if (fabsf(s - 1.0f) < 0.002f) s = 1.0f;
    uint32_t why = 0;
    VkPhysicalDeviceProperties p;
    F.GetPhysicalDeviceProperties(D.phys, &p);
    uint32_t big = std::max(s_frame_gw, s_frame_gh);   // the largest scaled target (the frame, a shadow map)
    VkDeviceSize at1 = 0, fixed = 0;                   // the scaled targets' memory at a scale of 1, the others'
    auto count = [&](const std::unordered_map<uint64_t, Img*>& m) {
        for (const auto& kv : m) {
            const Img* o = kv.second;
            if (!o) continue;
            if (scalable((uint32_t)(kv.first >> 32), o->gw, o->gh)) {
                big = std::max(big, std::max(o->gw, o->gh));
                at1 += (VkDeviceSize)((double)o->bytes / ((double)o->sc * o->sc));
            } else fixed += o->bytes;
        }
    };
    count(s_targets);
    count(s_depths);
    if (!at1) at1 = (VkDeviceSize)s_frame_gw * s_frame_gh * 40;   // before the first frame: an estimate
    const uint32_t lim = std::min({ p.limits.maxImageDimension2D, p.limits.maxFramebufferWidth, p.limits.maxFramebufferHeight,
                                    p.limits.maxViewportDimensions[0], p.limits.maxViewportDimensions[1] });
    if ((float)big * s > (float)lim) { s = floorf((float)lim / (float)big * 1000.0f) / 1000.0f; why = 1; }
    VkDeviceSize heap = 0;
    for (uint32_t i = 0; i < s_mem.memoryHeapCount; i++)
        if (s_mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) heap = std::max(heap, s_mem.memoryHeaps[i].size);
    // DOTHEROES_RES_TEST_HEAP_MB (tests only): a smaller device-local heap, to exercise the lowering
    if (const char* e = getenv("DOTHEROES_RES_TEST_HEAP_MB")) if (atoll(e) > 0) heap = (VkDeviceSize)atoll(e) << 20;
    if (heap) {
        const double budget = (double)heap * 0.5 - (double)fixed;
        if (budget <= 0) { s = 1.0f; why = 2; }
        else if ((double)at1 * s * s > budget) { s = std::max(0.25f, floorf((float)sqrt(budget / (double)at1) * 100.0f) / 100.0f); why = 2; }
    }
    s_res_why = why;
    return s;
}

// Every scaled target made again at the new scale, its picture carried over (a linear blit); depth targets made
// again empty (the frame's own clears fill them); the snapshots and scratch images let go. Between two frames.
void rescale_targets(float ns, uint32_t frame)
{
    if (s_b[s_cur].open) submit();
    Batch& b = batch(frame);
    s_scale = ns;
    uint32_t remade = 0;
    for (auto& kv : s_targets) {
        Img* o = kv.second;
        if (!o) continue;
        const float want = target_scale((uint32_t)(kv.first >> 32), o->gw, o->gh);
        if (want == o->sc) continue;
        Img* n = make_image(o->fmt, sdim(o->gw, want), sdim(o->gh, want), 1, o->bpp, true);
        if (!n) continue;   // kept at its old scale: its draws keep using it as it is
        n->gw = o->gw; n->gh = o->gh; n->sc = want;
        n->guest_pitch = o->guest_pitch; n->asp_frame = o->asp_frame;
        if (o->written) {
            access(b.cb, o, kCopySrc);
            access(b.cb, n, kCopyDst);
            VkImageBlit bl = {};
            bl.srcSubresource = bl.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            bl.srcOffsets[1] = { (int32_t)o->w, (int32_t)o->h, 1 };
            bl.dstOffsets[1] = { (int32_t)n->w, (int32_t)n->h, 1 };
            F.vkCmdBlitImage(b.cb, o->img, layout_of(o), n->img, layout_of(n), 1, &bl, VK_FILTER_LINEAR);
            n->written = 1;
        }
        s_retired.push_back(o); stats().n_retired++;
        kv.second = n;
        remade++;
    }
    for (auto& kv : s_depths) {
        Img* o = kv.second;
        if (!o) continue;
        const float want = o->depth_only ? shadow_scale((uint32_t)(kv.first >> 32), o->gw, o->gh)
                                         : target_scale((uint32_t)(kv.first >> 32), o->gw, o->gh);
        if (want == o->sc) continue;
        s_retired.push_back(o); stats().n_retired++;
        kv.second = nullptr;   // made again at its next use (depth_image)
        remade++;
    }
    for (auto& kv : s_snap) if (kv.second) { s_retired.push_back(kv.second); stats().n_retired++; }
    s_snap.clear();
    for (auto& kv : s_down) if (kv.second) { s_retired.push_back(kv.second); stats().n_retired++; }
    s_down.clear();
    mark(b, kSectCopy);
    submit();
    s_res_now = [](float f) { uint32_t u; memcpy(&u, &f, 4); return u; }(ns);
    char line[200];
    snprintf(line, sizeof line, "render: the rendering resolution: %ux%u (scale %.3f)%s, %u targets made again", sdim(s_frame_gw, ns),
             sdim(s_frame_gh, ns), ns, s_res_why == 1 ? " -- lowered to the device's image limits"
             : s_res_why == 2 ? " -- lowered to fit the video memory" : "", remade);
    report_add(line);
    fprintf(stderr, "[render] %s\n", line + 8);
}

// After each present: the scale asked for (the output's size settled for 250 ms when it follows the window)
uint64_t s_res_key = ~0ull;   // what the scale was last worked out for: the request, the output's size, the frame's
void rescale_check(const Rec* r)
{
    const uint64_t req = s_res_req.load(std::memory_order_acquire);
    const bool follows = !(req >> 32) || !(uint32_t)req;   // the output's size: a window being resized settles first
    uint32_t ow = 0, oh = 0;
    if (follows) rsx_vk_bridge_output_size(&ow, &oh);
    const uint64_t key = fnv(&req, 8, fnv(&ow, 4, fnv(&oh, 4, fnv(&s_frame_gw, 4, fnv(&s_frame_gh, 4)))));
    if (key == s_res_key && s_res_pending == 0.0f) return;   // nothing changed: no work in a frame
    const float want = scale_for(req);
    if (want == s_scale) { s_res_pending = 0.0f; s_res_key = key; return; }
    const uint64_t now = now_ns();
    if (follows) {
        if (want != s_res_pending) { s_res_pending = want; s_res_since = now; return; }
        if (now - s_res_since < 250000000ull) return;
    }
    s_res_pending = 0.0f;
    s_res_key = key;
    rescale_targets(want, r->frame);
}

// ---- beta.7 G3: the present stage (docs/BETA7_GRAPHICS_PLAN.md section 4.1) ----------------------------------
// The frame reaches the window scaled by us, to the exact rectangle the backend letterboxes it into (the backend's own
// rule: the frame's aspect kept, centred), so the backend's blit is 1:1. Before, the backend's linear blit scaled it,
// and a blit takes one bilinear sample an output pixel: at 2:1 a true 2x2 average, at 1.5:1 uneven, at 3:1 the middle
// pixel of each 3x3 only -- no anti-aliasing from a rendering resolution above the window.
//   above the output (supersampling): an area filter of our own -- every source pixel under an output pixel averaged,
//     in linear light (the display buffer is gamma 2.2);
//   below it: DOTHEROES_SCALING=smooth (the default: bilinear, as before) or sharp (each source pixel a block of whole
//     output pixels, only the seams between blocks blended: the pixel art's edges kept);
//   the same size: copied, as before.
// DOTHEROES_PRESENT_FILTER=blit makes the scaling a linear blit again (comparisons). Offscreen there is no window:
// DOTHEROES_PRESENT_TEST_OUTPUT=WxH (tests) stands in for one, so the frame dumps show what a window would.
std::atomic<int> s_scaling{ -1 };   // 0 smooth, 1 sharp
int scaling_now()
{
    int v = s_scaling.load(std::memory_order_relaxed);
    if (v < 0) {
        const char* e = getenv("DOTHEROES_SCALING");
        v = e && !strcmp(e, "sharp") ? 1 : 0;
        s_scaling.store(v, std::memory_order_relaxed);
    }
    return v;
}
int present_filter_blit()
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("DOTHEROES_PRESENT_FILTER"); on = e && !strcmp(e, "blit"); }
    return on;
}
extern const char* const kPresentVs;
const char* const kPresentVs =
    "struct VO { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "VO main(uint id : SV_VertexID) {\n"
    "    VO o; float2 p = float2((id << 1) & 2, id & 2);\n"
    "    o.uv = p; o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0); return o;\n"
    "}\n";
const char* const kPresentPs =
    "Texture2D    rsx_tex[16] : register(t0);\n"
    "SamplerState rsx_samp[16] : register(s0);\n"
    "cbuffer PSConstants : register(b1) { float4 fp_constants[1]; float4 fp_alpha; };\n"
    "struct VO { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "float3 dec(float3 c) { return pow(max(c, 0.0), 2.2); }\n"
    "float3 enc(float3 c) { return pow(max(c, 0.0), 1.0 / 2.2); }\n"
    "float4 main(VO i) : SV_TARGET0 {\n"
    "    float sw, sh; rsx_tex[0].GetDimensions(sw, sh);\n"
    "    const float2 src = float2(sw, sh);\n"
    "    const float2 uv = i.uv * fp_constants[0].xy;\n"
    "    const float2 reg = src * fp_constants[0].xy;\n"
    "    const float2 dst = fp_constants[0].zw;\n"
    "    const float2 ratio = reg / dst;\n"
    "    if (fp_alpha.x < 0.5) {\n"
    "        const int nx = min((int)ceil(ratio.x) + 1, 8), ny = min((int)ceil(ratio.y) + 1, 8);\n"
    "        float3 acc = (float3)0;\n"
    "        for (int y = 0; y < ny; y++) for (int x = 0; x < nx; x++) {\n"
    "            const float2 o = (float2(x, y) + 0.5) / float2(nx, ny) - 0.5;\n"
    "            acc += dec(rsx_tex[0].SampleLevel(rsx_samp[0], uv + o * ratio / src, 0).rgb);\n"
    "        }\n"
    "        return float4(enc(acc / (float)(nx * ny)), 1.0);\n"
    "    }\n"
    "    const float2 t = uv * src;\n"
    "    const float2 k = max(floor(dst / reg), 1.0);\n"
    "    const float2 f = frac(t) - 0.5;\n"
    "    const float2 r = 0.5 - 0.5 / k;\n"
    "    const float2 e = (f - clamp(f, -r, r)) * k + 0.5;\n"
    "    return float4(rsx_tex[0].SampleLevel(rsx_samp[0], (floor(t) + e) / src, 0).rgb, 1.0);\n"
    "}\n";
VkPipeline s_present_pipe = VK_NULL_HANDLE;
bool s_present_failed = false;
VkSampler s_present_smp = VK_NULL_HANDLE;
Img* s_present_mid = nullptr;
VkPipeline present_pipeline()
{
    if (s_present_pipe || s_present_failed) return s_present_pipe;
    VkShaderModule vsm = spirv_module(kPresentVs, RSX_SHADER_STAGE_VERTEX), fsm = spirv_module(kPresentPs, RSX_SHADER_STAGE_FRAGMENT);
    PipeState ps = {};
    ps.kind = kPipeAsp; ps.rt = (uint32_t)VK_FORMAT_R8G8B8A8_UNORM; ps.df = (uint32_t)VK_FORMAT_UNDEFINED;
    ps.color_mask = 0xFFFFFFFFu;
    VkSamplerCreateInfo ci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    ci.magFilter = ci.minFilter = VK_FILTER_LINEAR; ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = ci.addressModeV = ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (!vsm || !fsm || make_pipeline(ps, vsm, fsm, &s_present_pipe) != VK_SUCCESS || !s_present_pipe ||
        F.vkCreateSampler(D.device, &ci, nullptr, &s_present_smp) != VK_SUCCESS) {
        s_present_failed = true; s_present_pipe = VK_NULL_HANDLE;
        report_add("render: the present stage's scaling pass could not be made -- the frame is scaled by a blit as before");
    }
    return s_present_pipe;
}
// the rectangle the backend letterboxes a frame of aspect fw:fh into, in an output of ow x oh (its own rule)
void present_rect(uint32_t fw, uint32_t fh, uint32_t ow, uint32_t oh, uint32_t* rw, uint32_t* rh)
{
    const double fa = (double)fw / (double)fh, wa = (double)ow / (double)oh;
    *rw = ow; *rh = oh;
    if (wa > fa + 1e-3) *rw = (uint32_t)((double)oh * fa + 0.5);
    else if (wa < fa - 1e-3) *rh = (uint32_t)((double)ow / fa + 0.5);
}
// the frame (t's fnw x fnh) scaled by the pass into an image of rw x rh (ours); nullptr when it can't be
Img* present_scale(Batch& b, Img* t, uint32_t fnw, uint32_t fnh, uint32_t rw, uint32_t rh, bool down)
{
    VkPipeline p = present_pipeline();
    if (!p) return nullptr;
    if (!s_present_mid || s_present_mid->w != rw || s_present_mid->h != rh) {
        if (s_present_mid) s_retired.push_back(s_present_mid);
        s_present_mid = make_image(VK_FORMAT_R8G8B8A8_UNORM, rw, rh, 1, 4, true);
        if (!s_present_mid) return nullptr;
        s_present_mid->gw = rw; s_present_mid->gh = rh;
    }
    Img* m = s_present_mid;
    const float c[8] = { (float)fnw / (float)t->w, (float)fnh / (float)t->h, (float)rw, (float)rh,
                         down ? 0.0f : 1.0f, 0.0f, 0.0f, 0.0f };
    const VkDeviceSize o = upload(b, c, sizeof c);
    if (o == ~(VkDeviceSize)0 || b.sets >= kSets) return nullptr;
    VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = b.dp; dai.descriptorSetCount = 1; dai.pSetLayouts = &s_dsl;
    VkDescriptorSet set;
    if (F.vkAllocateDescriptorSets(D.device, &dai, &set) != VK_SUCCESS) return nullptr;
    b.sets++;
    VkDescriptorImageInfo ii[16], si[16];
    Img* srcs[16] = {};
    for (uint32_t u = 0; u < 16; u++) {
        ii[u] = { VK_NULL_HANDLE, s_dummy->view, sampled_layout() };
        si[u] = { s_dummy_smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    ii[0].imageView = t->view; si[0].sampler = s_present_smp; srcs[0] = t;
    VkDescriptorBufferInfo bi[2] = { { b.up.b, o, sizeof c }, { b.up.b, o, sizeof c } };
    write_set(set, bi, ii, si, srcs);
    access(b.cb, t, kSampled);
    access(b.cb, m, kAttach);
    VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rbi.renderPass = render_pass(VK_FORMAT_R8G8B8A8_UNORM); rbi.framebuffer = framebuffer(m);
    rbi.renderArea = { { 0, 0 }, { rw, rh } };
    F.vkCmdBeginRenderPass(b.cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    F.vkCmdBindPipeline(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    VkViewport v = { 0.0f, 0.0f, (float)rw, (float)rh, 0.0f, 1.0f };
    F.vkCmdSetViewport(b.cb, 0, 1, &v);
    VkRect2D sc = { { 0, 0 }, { rw, rh } };
    F.vkCmdSetScissor(b.cb, 0, 1, &sc);
    F.vkCmdSetStencilReference(b.cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    F.vkCmdSetDepthBias(b.cb, 0.0f, 0.0f, 0.0f);
    const float bc[4] = { 0, 0, 0, 0 };
    F.vkCmdSetBlendConstants(b.cb, bc);
    F.vkCmdBindDescriptorSets(b.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_pl, 0, 1, &set, 0, nullptr);
    F.vkCmdBindVertexBuffers(b.cb, 0, 1, &b.up.b, &o);
    F.vkCmdDraw(b.cb, 3, 1, 0, 0);
    F.vkCmdEndRenderPass(b.cb);
    mark(b, kSectDraw);
    m->written = 1;
    stats().n_present_scaled++;
    return m;
}

void present_native(const Rec* r)
{
    frame_builds_end();   // M9.2d
    const uint64_t t0 = now_ns();
    // the clears made after the frame's last draw first (a frame that draws
    // nothing after the game's frame-start clear shows the cleared buffer)
    if (r->naclear) {
        Batch& b = batch(r->frame);
        wait_for(b, r);
        asp_clears(b, r);
        stats().r6_flip_clears += r->naclear;
    }
    auto it = s_targets.find((uint64_t)r->flip_offset);   // a display buffer: local memory (location 0)
    Img* t = it == s_targets.end() ? nullptr : it->second;
    VkImage target = VK_NULL_HANDLE;
    uint32_t tw = 0, th = 0;
    // the frame's work first, without the present's lock (its submission may
    // wait for the engine's: nothing the engine does then may need the lock)
    if (s_b[s_cur].open) submit();
    if (r->flip_w >= 16 && r->flip_h >= 16) { s_frame_gw = r->flip_w; s_frame_gh = r->flip_h; }
    // M11.2f: the presented frame at the display buffer's scale (made again at that size when it differs)
    const uint32_t fgw = t ? (r->flip_w < t->gw ? r->flip_w : t->gw) : 0, fgh = t ? (r->flip_h < t->gh ? r->flip_h : t->gh) : 0;
    const uint32_t fnw = t ? (spos(fgw, t->sc) < t->w ? spos(fgw, t->sc) : t->w) : 0;
    const uint32_t fnh = t ? (spos(fgh, t->sc) < t->h ? spos(fgh, t->sc) : t->h) : 0;
    // beta.7 G3: the frame at the output's letterboxed size (a window's, or the tests' stand-in), scaled by us
    uint32_t ow = 0, oh = 0, rw = fnw, rh = fnh;
    rsx_vk_bridge_output_size(&ow, &oh);
    if (!ow || !oh) {
        static uint32_t tow = ~0u, toh = 0;
        if (tow == ~0u) { tow = 0; const char* e = getenv("DOTHEROES_PRESENT_TEST_OUTPUT"); if (e) sscanf(e, "%ux%u", &tow, &toh); }
        ow = tow; oh = toh;
    }
    if (t && fnw && fnh && ow >= 16 && oh >= 16) present_rect(fgw ? fgw : fnw, fgh ? fgh : fnh, ow, oh, &rw, &rh);
    if (t && t->written && !rsx_vk_bridge_present_prepare_sized(&target, rw, rh, &tw, &th)) {
        Batch& b = batch(r->frame);
        wait_for(b, r);
        hl_present(b, r, t, fnw, fnh);   // beta.7 HDR H2: the highlights' gain for this frame, or none
        access(b.cb, t, kCopySrc);
        VkImageMemoryBarrier ib = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        ib.srcAccessMask = 0; ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL; ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = target; ib.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        F.vkCmdPipelineBarrier(b.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
        VkImageBlit bl = {};
        bl.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        bl.srcOffsets[1] = { (int32_t)fnw, (int32_t)fnh, 1 };
        bl.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        bl.dstOffsets[1] = { (int32_t)tw, (int32_t)th, 1 };
        const bool same = bl.srcOffsets[1].x == (int32_t)tw && bl.srcOffsets[1].y == (int32_t)th;
        // beta.7 G3: scaled by the pass when it is down (always) or sharp up; a blit otherwise (smooth up: as before)
        const bool down = tw < fnw || th < fnh;
        Img* scaled = !same && !present_filter_blit() && (down || scaling_now() == 1)
            ? present_scale(b, t, fnw, fnh, tw, th, down) : nullptr;
        if (scaled) {
            access(b.cb, scaled, kCopySrc);
            VkImageCopy cp = {};
            cp.srcSubresource = cp.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            cp.extent = { tw, th, 1 };
            F.vkCmdCopyImage(b.cb, scaled->img, layout_of(scaled), target, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        } else {
            access(b.cb, t, kCopySrc);
            F.vkCmdBlitImage(b.cb, t->img, layout_of(t), target, VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                             same ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        }
        ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; ib.dstAccessMask = 0;
        F.vkCmdPipelineBarrier(b.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
        mark(b, kSectOther);
        // DOTHEROES_R6_HAZARD=present (a negative control for the validation
        // layer): the present's submission does not wait for the blit
        static int hz = -1;
        if (hz < 0) { const char* e = getenv("DOTHEROES_R6_HAZARD"); hz = e && !strcmp(e, "present"); }
        VkSemaphore sem = s_present_sem[s_present_n++ & 1];
        if (!hz) b.signals.push_back(sem);
        submit();
        rsx_vk_bridge_present_submit(hz ? VK_NULL_HANDLE : sem, 0);
        dotheroes_present_finish_async();
        stats().r6_presents++;
    } else {
        stats().r6_present_missing++;
        static int said = 0;
        if (said++ < 8) {
            char line[160];
            snprintf(line, sizeof line, "render: flip %u of frame %u: no native image of display buffer 0:%08X -- not presented",
                     r->flip_id, r->frame, r->flip_offset);
            report_add(line);
        }
    }
    rescale_check(r);   // M11.2f: a new rendering resolution takes effect from the next frame
    queue().flips_presented.fetch_add(1, std::memory_order_release);
    if (r7_on()) { cellGcm_native_flip_executed(r->flip_id); stats().r7_flip_executed++; }   // R7: the flip's own completion
    else if (cellGcm_flip_immediate()) cellGcmTickFlip();   // benchmarks: the flip completes now
    stats().r6_present_ns += now_ns() - t0;
}

// ---- R4: handbacks ----------------------------------------------------------------------------

struct HbReq {
    uint64_t key;
    bool check;
    int state;        // 0 asked, 1 submitted, < 0 failed
    HandOut out;
};
std::mutex s_hb_lock;
std::condition_variable s_hb_cv;
HbReq* s_hb;             // the walker's request, while it waits
bool s_hb_serving;       // this thread is working on it (the walker does not leave before)
std::vector<Buf> s_hb_bufs;   // the checks' readbacks, by slot
std::vector<bool> s_hb_busy;

// This thread, with every record walked recorded: the image ready for the
// engine's copy, the batch submitted with the request's semaphore.
#ifndef DOTHEROES_NATIVE_RELEASE
void hb_service(uint32_t frame)
{
    HbReq* q;
    {
        std::lock_guard<std::mutex> g(s_hb_lock);
        q = s_hb;
        if (!q || q->state) return;
        s_hb_serving = true;
    }
    int rc = 0;
    auto it = s_targets.find(q->key);
    Img* t = it == s_targets.end() ? nullptr : it->second;
    uint64_t sem = 0;
    const int slot = t && t->written ? slot_semaphore(&sem) : -1;
    if (!t || !t->written) rc = -1;
    else if (slot < 0) rc = -2;
    else {
        Batch& b = batch(frame);
        access(b.cb, t, kCopySrc);
        int cs = -1;
        if (q->check) {
            const VkDeviceSize bytes = (VkDeviceSize)t->w * t->h * t->bpp;
            std::lock_guard<std::mutex> g(s_hb_lock);
            for (size_t i = 0; i < s_hb_busy.size(); i++)
                if (!s_hb_busy[i] && s_hb_bufs[i].n >= bytes) { cs = (int)i; break; }
            if (cs < 0 && s_hb_bufs.size() < 8) {
                Buf nb;
                if (make_buffer(nb, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) {
                    s_hb_bufs.push_back(nb); s_hb_busy.push_back(false); cs = (int)s_hb_bufs.size() - 1;
                }
            }
            if (cs >= 0) {
                s_hb_busy[cs] = true;
                VkBufferImageCopy c = {};
                c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                c.imageExtent = { t->w, t->h, 1 };
                F.vkCmdCopyImageToBuffer(b.cb, t->img, layout_of(t), s_hb_bufs[cs].b, 1, &c);
                mark(b, kSectReadback);
            }
        }
        b.signals.push_back((VkSemaphore)sem);
        submit();
        HandOut& o = q->out;
        o.image = (uint64_t)t->img; o.layout = (uint32_t)layout_of(t); o.w = t->w; o.h = t->h;
        o.vkformat = (uint32_t)t->fmt; o.bpp = t->bpp; o.sem_slot = slot; o.sem = sem;
        o.check_slot = cs; o.check_rows = cs >= 0 ? s_hb_bufs[cs].p : nullptr;
    }
    {
        std::lock_guard<std::mutex> g(s_hb_lock);
        q->state = rc ? rc : 1;
        s_hb_serving = false;
    }
    s_hb_cv.notify_all();
}
#endif  // DOTHEROES_NATIVE_RELEASE

// ---- R6: a native image read back (the snapshot, guest reads, the present comparison) ---------

struct RbReq {
    uint64_t key, upto;      // the image; served once every record before `upto` is recorded
    std::vector<uint8_t>* rows;
    uint32_t w, h, vkformat, bpp;
    int state;               // 0 asked, 1 done, < 0 failed
};
RbReq* s_rb;                 // under s_hb_lock
std::atomic<uint64_t> s_rb_upto{~0ull};   // the request's upto, for this thread's check without the lock
bool s_rb_serving;
Buf s_rb_buf;                // host-visible, grown as needed

// This thread, with every record before the request's `upto` recorded: the
// image copied into host memory in a batch of its own, waited for here.
void rb_service(uint32_t frame)
{
    RbReq* q;
    {
        std::lock_guard<std::mutex> g(s_hb_lock);
        q = s_rb;
        if (!q || q->state) return;
        s_rb_serving = true;
    }
    int rc = 0;
    auto it = s_targets.find(q->key);
    Img* t = it == s_targets.end() ? nullptr : it->second;
    if (!t || !t->written) rc = -1;
    else {
        const VkDeviceSize bytes = (VkDeviceSize)t->gw * t->gh * t->bpp;   // M11.2f: the guest's size
        if (s_rb_buf.n < bytes) {
            // the old one: its readbacks' batches were waited for (below), nothing uses it
            if (s_rb_buf.b) { F.vkDestroyBuffer(D.device, s_rb_buf.b, nullptr); F.vkFreeMemory(D.device, s_rb_buf.m, nullptr); s_rb_buf = Buf(); }
            if (!make_buffer(s_rb_buf, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) rc = -2;
        }
        if (!rc) {
            if (s_b[s_cur].open) submit();
            const int bi = s_cur;
            Batch& b = batch(frame);
            uint32_t gx = 0, gy = 0;
            Img* g = guest_sized(b, t, gx, gy, t->gw, t->gh);   // M11.2f: a scaled frame read at the game's size
            if (!g) g = t;
            access(b.cb, g, kCopySrc);
            VkBufferImageCopy c = {};
            c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            c.imageExtent = { t->gw, t->gh, 1 };
            F.vkCmdCopyImageToBuffer(b.cb, g->img, layout_of(g), s_rb_buf.b, 1, &c);
            mark(b, kSectReadback);
            submit();
            retire(s_b[bi]);   // its fence: the copy is in host memory
            q->rows->assign(s_rb_buf.p, s_rb_buf.p + bytes);
            q->w = t->gw; q->h = t->gh; q->vkformat = (uint32_t)t->fmt; q->bpp = t->bpp;
        }
    }
    {
        std::lock_guard<std::mutex> g(s_hb_lock);
        q->state = rc ? rc : 1;
        s_rb_serving = false;
    }
    s_hb_cv.notify_all();
}

// A draw record (asp's or PPFX's). B-006: when its uploads no longer fit the open batch, it is given up before
// anything of its own is drawn, the batch submitted and the draw recorded again in the next one; in a batch with
// nothing uploaded yet it fails as before (said: "the batch is full").
void draw_record(const Rec* r)
{
    static const bool once = [] {
        const char* e = getenv("DOTHEROES_PPFX_SUBMIT_KB");   // a test: batches carried nearly full
        if (e && atoi(e) > 0) s_submit_at = std::min<VkDeviceSize>((VkDeviceSize)atoi(e) << 10, kUpload - (64u << 10));
        return true;
    }();
    (void)once;
    s_bfull = false;
    s_bfull_retry = s_b[s_cur].open && s_b[s_cur].used > 0;
    if (r->kind == kAspDraw) asp_draw(r); else draw(r);
    if (s_bfull) {
        submit();
        s_bfull_redraws++;
        s_bfull = false; s_bfull_retry = false; s_bfull_redo = true;
        if (r->kind == kAspDraw) asp_draw(r); else draw(r);
        s_bfull_redo = false;
    }
    s_bfull = false; s_bfull_retry = false;
}

void run()
{
#ifdef _WIN32
    SetThreadDescription(GetCurrentThread(), L"ppfx native");
#endif
    if (!init()) { report_add("render: the native renderer did not start"); return; }
    Queue& q = queue();
    uint64_t next = 0;
    uint32_t frame = 0;
    for (;;) {
        if (s_stop.load()) {   // R6: the exit drain is done: everything waited for, nothing more
            submit();
            for (Batch& b : s_b) retire(b);
            s_stopped = 1;
            return;
        }
        for (Batch& b : s_b) if (retire_ready(b)) retire(b);
        if (!s_static_swept.empty()) {   // R6: into the pool once unused, as retired images are destroyed
            Batch& cur = s_b[s_cur];
            std::vector<Img*> v;
            v.swap(s_static_swept);
            if (cur.open) cur.done.push_back([v] { for (Img* o : v) static_pool_put(o); });
            else {
                bool idle = true;
                for (Batch& b : s_b) idle &= !b.pending;
                if (idle) for (Img* o : v) static_pool_put(o);
                else s_static_swept.swap(v);   // later
            }
        }
        if (!s_retired.empty()) {
            // retired images: destroyed once every batch that may use them has
            // completed -- the batch being recorded too (R5: an image retired
            // while it was open, used by its earlier records, was destroyed
            // before it was submitted, and the device was lost)
            Batch& cur = s_b[s_cur];
            if (cur.open) {
                std::vector<Img*> v;
                v.swap(s_retired);
                cur.done.push_back([v] { for (Img* o : v) destroy_image(o); });
            } else {
                bool idle = true;
                for (Batch& b : s_b) idle &= !b.pending;
                if (idle) { for (Img* o : s_retired) destroy_image(o); s_retired.clear(); }
            }
        }
        if (next >= s_rb_upto.load(std::memory_order_acquire)) rb_service(frame);   // R6: a readback asked for
        const uint64_t avail = r7_on() ? q.flushed.load(std::memory_order_acquire) : q.walked.load(std::memory_order_acquire);
        if (next >= avail) {
            // R4: a handback asked for (everything walked is recorded now)
#ifndef DOTHEROES_NATIVE_RELEASE
            hb_service(frame);
#endif
            // nothing walked yet: submit what is open, so its work and
            // comparisons go ahead, and wait for the walker
            const uint64_t t0 = now_ns();
            submit();
            s_where = 2;
            if (s_draining) { for (Batch& b : s_b) retire(b); s_idle = 1; }
            std::unique_lock<std::mutex> lk(q.m);
            q.cv.wait_for(lk, std::chrono::milliseconds(2),
                          [&] { return next < (r7_on() ? q.flushed : q.walked).load(std::memory_order_acquire) || s_hb != nullptr ||
                                       s_stop.load() || next >= s_rb_upto.load(std::memory_order_acquire); });
            stats().wait_walker_us += (now_ns() - t0) / 1000;
            continue;
        }
        s_idle = 0;
        Rec* r = q.at(next);
        apply_vconst(r);   // R6: every record's constants, in order, whatever is drawn of it
        if (r->kind == kAspDraw && !asp_native()) {   // R5: checked, not rendered
            next++;
            q.done.store(next, std::memory_order_release);
            q.cv.notify_all();
            continue;
        }
        if (r->frame != frame && s_b[s_cur].open) submit();   // a frame's work in a batch of its own
        if (r->frame != frame) {
            stats().n_frames++;
            frames_close(r->frame);
            // R7 (memory over area cycles): what the renderer holds, every
            // 1800 frames (DOTHEROES_R7_CENSUS=1, development)
            static int census = -1;
            if (census < 0) { const char* e = getenv("DOTHEROES_R7_CENSUS"); census = e && *e == '1'; }
            if (census && r->frame % 1800 == 0)
                fprintf(stderr, "[census] renderer frame %u gtex %zu static %zu pipes %zu vcache %zu vseen %zu rhash %zu "
                                "isum %zu arenas %zu targets %zu snap %zu depths %zu fpinfo %zu vpmask %zu frames %zu vars %zu "
                                "retired %zu samplers %zu\n",
                        r->frame, s_gtex.size(), s_static.size(), s_pipes.size(), s_vcache.size(), s_vseen.size(),
                        s_rhash.size(), s_isum.size(), s_arenas.size(), s_targets.size(), s_snap.size(), s_depths.size(),
                        s_fpinfo.size(), s_vpmask.size(), s_frames.size(), s_vars.size(), s_retired.size(), s_samplers.size());
            // DOTHEROES_PPFX_REALLOC_EVERY=<n> (a test of image lifetime):
            // every n frames every native image is retired -- destroyed once
            // the batches in flight are done -- and made again at its next use
            static int every = -1;
            if (every < 0) { const char* e = getenv("DOTHEROES_PPFX_REALLOC_EVERY"); every = e && *e ? atoi(e) : 0; }
            if (every > 0 && r->frame % (uint32_t)every == 0 && !s_targets.empty()) {
                if (s_b[s_cur].open) submit();
                for (auto& kv : s_targets) { s_retired.push_back(kv.second); stats().n_retired++; }
                s_targets.clear();
                for (auto& kv : s_snap) if (kv.second) { s_retired.push_back(kv.second); stats().n_retired++; }
                s_snap.clear();
                // R6: the depth images, the guest textures and the static ones too
                for (auto& kv : s_depths) if (kv.second) { s_retired.push_back(kv.second); stats().n_retired++; }
                s_depths.clear();
                for (auto& kv : s_gtex) if (kv.second.img) { s_retired.push_back(kv.second.img); stats().n_retired++; }
                s_gtex.clear();
                for (auto& kv : s_static) if (kv.second.img) { s_static_swept.push_back(kv.second.img); stats().n_retired++; }
                s_static.clear();
            }
        }
        frame = r->frame;
        // DOTHEROES_PPFX_DELAY_MS=<n> (a test): a slow consumer, n ms a record
        static int delay = -1;
        if (delay < 0) { const char* e = getenv("DOTHEROES_PPFX_DELAY_MS"); delay = e && *e ? atoi(e) : 0; }
        if (delay) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        // R6: DOTHEROES_PPFX_DELAY_US=<n> (the backpressure test): n us a record, spun
        static int delay_us = -1;
        if (delay_us < 0) { const char* e = getenv("DOTHEROES_PPFX_DELAY_US"); delay_us = e && *e ? atoi(e) : 0; }
        if (delay_us) { const uint64_t until = now_ns() + 1000ull * delay_us; while (now_ns() < until) {} }
        const uint64_t t0 = now_ns();
        if (r7_on()) {   // R7: no walker -- nothing handed over, nothing to wait for on the engine's side
            Walk& w = r->walk;
            w.matched = 0; w.ref = -1; w.sem = -1; w.ordinal = -1; w.want_cmp = 0; w.cmp_why = 0;
            for (int16_t& h : w.hand) h = -1;
            for (int16_t& k : w.release_sem) k = -1;
        }
        if (r->fh) { capture_compare(r); r->fh = 0; }   // R7: written since the flush? (development)
        if (r->deferred) capture(r);            // R7: a PPFX draw's inputs, taken now
        if (r->kind == kAspDraw || r->kind == kDraw) draw_record(r);   // asp's (R5), PPFX's
        else if (r->kind == kClear) clear(r);
        else if (r->kind == kFlip) present_native(r);   // R6 (DOTHEROES_R6_PRESENT=1)
        else if (r->kind == kReport) report_op(r);      // R6 (DOTHEROES_R6_OCCLUSION=1)
        else if (r->kind == kLabel) label_op(r);        // R7
        else if (r->kind == kRef) ref_op(r);
        else if (r->kind == kWait) wait_op(r);
        else if (r->kind == kTransfer) transfer_op(r);
        stats().cpu_record_ns += now_ns() - t0;
        if (s_b[s_cur].open && (s_b[s_cur].used > s_submit_at || s_b[s_cur].sets > kSets / 2 ||
                                s_b[s_cur].nq > kQueries - 64 || s_b[s_cur].nocc > kOcc - 64)) submit();
        next++;
        s_next = next;
        s_where = 1;
        q.done.store(next, std::memory_order_release);
        q.cv.notify_all();
    }
}

}  // namespace

// An R5G6B5 colour surface (CELL_GCM_SURFACE_R5G6B5, the castle's floor
// reflection) as R5G6B5_UNORM_PACK16, the guest's own 16 bits, as RPCS3 keeps
// it: the old engine's RGBA8 kept 8 bits a channel (RPCS3's reflection is
// quantised where ours was not) and the alpha the shader wrote, where the RSX
// reads a 565 surface's alpha as 1. DOTHEROES_PPFX_TARGET_565=0: RGBA8 as
// before; a device without the format's attachment, blend and sampling
// features keeps RGBA8 and says so in the report.
static bool target_565()
{
    static int ok = -1;
    if (ok < 0) {
        if (!D.phys) return false;   // not yet: asked again once the device is up
        const char* e = getenv("DOTHEROES_PPFX_TARGET_565");
        if (e && *e == '0') ok = 0;
        else {
            VkFormatProperties fp;
            F.GetPhysicalDeviceFormatProperties(D.phys, VK_FORMAT_R5G6B5_UNORM_PACK16, &fp);
            const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
                                              VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                              VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            ok = (fp.optimalTilingFeatures & need) == need;
            if (!ok) report_add("render: the device cannot render R5G6B5: those surfaces held as RGBA8");
        }
    }
    return ok == 1;
}

uint32_t surface_vkformat(uint32_t color_format, uint32_t* bpp)
{
    if ((color_format & 0x1Fu) == 0x03u && target_565()) { *bpp = 2; return VK_FORMAT_R5G6B5_UNORM_PACK16; }
    rsx_be_format f;   // the engine's eng_surface_format
    switch (color_format & 0x1Fu) {
    case RSX_SURFACE_FMT_F_W16Z16Y16X16: f = RSX_BE_FMT_R16G16B16A16F; break;
    case 0x0C: f = RSX_BE_FMT_R32G32B32A32F; break;
    case 0x0D: f = RSX_BE_FMT_R32F; break;
    default: f = RSX_BE_FMT_R8G8B8A8; break;
    }
    return (uint32_t)be_vkformat(f, bpp);
}

uint32_t be_vkformat_pub(uint32_t be_format, uint32_t* bpp) { return (uint32_t)be_vkformat((rsx_be_format)be_format, bpp); }

bool render_ready() { return s_ready.load() != 0; }

uint32_t surface_beformat(uint32_t color_format)
{
    switch (color_format & 0x1Fu) {   // the engine's eng_surface_format
    case RSX_SURFACE_FMT_F_W16Z16Y16X16: return RSX_BE_FMT_R16G16B16A16F;
    case 0x0C: return RSX_BE_FMT_R32G32B32A32F;
    case 0x0D: return RSX_BE_FMT_R32F;
    default: return RSX_BE_FMT_R8G8B8A8;
    }
}

#ifndef DOTHEROES_NATIVE_RELEASE
int handback_take(uint32_t location, uint32_t offset, bool check, uint32_t timeout_ms, HandOut* out)
{
    if (!render_ready()) return -10;
    HbReq q;
    q.key = akey(location, offset); q.check = check; q.state = 0;
    memset(&q.out, 0, sizeof q.out);
    q.out.check_slot = -1;
    std::unique_lock<std::mutex> lk(s_hb_lock);
    s_hb = &q;
    lk.unlock();
    { std::lock_guard<std::mutex> g(queue().m); }
    queue().cv.notify_all();
    lk.lock();
    const bool ok = s_hb_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return q.state != 0; });
    // not before the native thread has left the request alone (it lives on this stack)
    s_hb_cv.wait(lk, [&] { return !s_hb_serving; });
    s_hb = nullptr;
    if (!ok && q.state == 0) return -11;
    if (q.state < 0) return q.state;
    *out = q.out;
    return 0;
}
#endif  // DOTHEROES_NATIVE_RELEASE

int readback_take(uint32_t location, uint32_t offset, uint64_t upto, uint32_t timeout_ms, std::vector<uint8_t>& rows,
                  uint32_t* w, uint32_t* h, uint32_t* vkformat, uint32_t* bpp)
{
    if (!render_ready()) return -10;
    static std::mutex one;   // one request at a time (the walker's comparison, the game's snapshot)
    std::lock_guard<std::mutex> only(one);
    RbReq q;
    q.key = akey(location, offset); q.upto = upto; q.rows = &rows; q.w = q.h = q.vkformat = q.bpp = 0; q.state = 0;
    std::unique_lock<std::mutex> lk(s_hb_lock);
    s_rb = &q;
    s_rb_upto.store(upto, std::memory_order_release);
    lk.unlock();
    { std::lock_guard<std::mutex> g(queue().m); }
    queue().cv.notify_all();
    lk.lock();
    const bool ok = s_hb_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return q.state != 0; });
    s_hb_cv.wait(lk, [&] { return !s_rb_serving; });
    s_rb = nullptr;
    s_rb_upto.store(~0ull, std::memory_order_release);
    if (!ok && q.state == 0) {
        char line[200];
        snprintf(line, sizeof line, "render: readback of %u:%08X timed out: the native thread at record %llu (wanted %llu, "
                 "walked %llu), where %d", location, offset, (unsigned long long)s_next.load(), (unsigned long long)upto,
                 (unsigned long long)queue().walked.load(), s_where.load());
        report_add(line);
        return -11;
    }
    if (q.state < 0) return q.state;
    *w = q.w; *h = q.h; *vkformat = q.vkformat; *bpp = q.bpp;
    return 0;
}

#ifndef DOTHEROES_NATIVE_RELEASE
void handback_check_done(int slot)
{
    std::lock_guard<std::mutex> g(s_hb_lock);
    if (slot >= 0 && (size_t)slot < s_hb_busy.size()) s_hb_busy[slot] = false;
}
#endif  // DOTHEROES_NATIVE_RELEASE

void frame_flag_inherited(uint32_t frame)
{
    std::lock_guard<std::mutex> g(s_inh_lock);
    s_inherited.insert(frame);
    while (s_inherited.size() > 4096) s_inherited.erase(s_inherited.begin());
}

// At exit: the native thread submits everything walked and the comparisons
// queued run, within the time given; what is still in flight then is
// counted as unfinished (wanted = equal + differ + skipped + unfinished).
void render_drain(uint32_t timeout_ms)
{
    if (!render_ready()) return;
    const uint64_t t0 = now_ns(), limit = (uint64_t)timeout_ms * 1000000ull;
    s_draining = 1;
    Queue& q = queue();
    if (r7_on()) {   // R7: what the game recorded after its last flush goes too
        { std::lock_guard<std::mutex> g(q.m); q.flushed.store(q.put.load()); }
        q.cv.notify_all();
    }
    while (now_ns() - t0 < limit) {
        const bool walked_done = q.done.load() >= (r7_on() ? q.flushed.load() : q.walked.load()) && s_idle.load();
        bool cmp_done;
        { std::lock_guard<std::mutex> g(s_cmp_lock); cmp_done = s_cmp_q.empty() && !s_cmp_running; }
        if (walked_done && cmp_done) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    // R6: the native thread stops here -- every batch it submitted completed
    // (waited for), nothing more submitted -- so no native work is in flight
    // when the process ends, whatever the walker still passes it
    s_stop = 1;
    { std::lock_guard<std::mutex> g(queue().m); }
    queue().cv.notify_all();
    for (int i = 0; i < 400 && !s_stopped.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    {
        char line[200];
        snprintf(line, sizeof line, "render: exit drain %.1f ms, the native thread %s; batches cancelled (an engine signal "
                 "that never came) %llu", (now_ns() - t0) / 1e6, s_stopped.load() ? "stopped, its batches complete" : "NOT stopped",
                 (unsigned long long)s_cancelled);
        report_add(line);
    }
    Stats& s = stats();
    const uint64_t ended = s.cmp_equal + s.cmp_differ + s.cmp_skip_no_ref + s.cmp_skip_no_readback +
                           s.cmp_skip_extent + s.cmp_skip_not_drawn;
    s.cmp_unfinished = s.cmp_wanted > ended ? s.cmp_wanted - ended : 0;
}

void render_report(std::vector<std::string>& out)
{
    {   // R6: where the native thread is (a diagnostic for a stall: the record it takes next)
        Queue& q = queue();
        const uint64_t n = s_next.load();
        char line[220];
        const Rec* r = n < q.put.load() && q.at(n) ? q.at(n) : nullptr;
        snprintf(line, sizeof line, "render: the native thread at record %llu (kind %u frame %u bypassed %u sem %d ord %lld), "
                 "where %d; put %llu walked %llu done %llu", (unsigned long long)n, r ? r->kind : 0u, r ? r->frame : 0u,
                 r ? r->bypassed : 0u, r ? r->walk.sem : -1, r ? (long long)r->walk.ordinal : -1LL, s_where.load(),
                 (unsigned long long)q.put.load(), (unsigned long long)q.walked.load(), (unsigned long long)q.done.load());
        out.push_back(line);
    }
    if (s_ap_draws) {
        std::string line = "asp draw profile (us a draw, " + std::to_string(s_ap_draws) + " draws):";
        uint64_t tot = 0;
        for (int i = 0; i < kApHash; i++) tot += s_ap_ns[i];
        char x[96];
        for (int i = 0; i < kApN; i++) {
            snprintf(x, sizeof x, " %s %.2f", kApName[i], s_ap_ns[i] / 1e3 / (double)s_ap_draws);
            line += x;
        }
        snprintf(x, sizeof x, " | total %.2f us, %.1f s | %llu draws joined the previous one's pass", tot / 1e3 / (double)s_ap_draws,
                 tot / 1e9, (unsigned long long)s_pass_merged);
        line += x;
        out.push_back(line);
    }
    if (s_tw_checked) {
        char line[200];
        snprintf(line, sizeof line, "r7 target watch: native images sampled %llu, of them with their guest memory written by the "
                 "CPU since drawn %llu", (unsigned long long)s_tw_checked, (unsigned long long)s_tw_newer);
        out.push_back(line);
    }
    if (s_rh_memo_bytes || s_rh_rehashed || s_rh_ww_bytes) {
        char line[400];
        snprintf(line, sizeof line, "asp range hashes: %.1f MB unwritten since hashed (the write watch), %.1f MB taken from earlier in "
                 "the frame, %llu ranges rewritten within a frame | write watch %s: %llu polls, %.1f ms, %llu pages scanned, %llu found "
                 "written, %zu runs now%s",
                 s_rh_ww_bytes / 1048576.0, s_rh_memo_bytes / 1048576.0, (unsigned long long)s_rh_rehashed,
                 vm_write_watch ? "on" : "off", (unsigned long long)s_ww_polls, s_ww_ns / 1e6, (unsigned long long)s_ww_scanned,
                 (unsigned long long)s_ww_pages, s_ww_runs.size(), s_ww_failed ? " (failed: turned off)" : "");
        out.push_back(line);
    }
    if (s_vc_hits || s_vc_misses) {
        char line[300];
        snprintf(line, sizeof line, "asp vertex cache: vertices %llu hits %llu misses, indices %llu hits %llu misses, %llu not cached "
                 "(changed since their last use), %.1f MB hashed, %zu arenas, %llu retired", (unsigned long long)s_vc_hits.load(),
                 (unsigned long long)s_vc_misses.load(), (unsigned long long)s_ic_hits.load(), (unsigned long long)s_ic_misses.load(),
                 (unsigned long long)s_vc_uncached.load(), s_vc_hashed / 1048576.0, s_arenas.size(), (unsigned long long)s_arenas_retired.load());
        out.push_back(line);
    }
    {
        char line[200];
        snprintf(line, sizeof line, "static textures: %zu live, %llu images reused from the pool (%zu pooled, %llu destroyed past it)",
                 s_static.size(), (unsigned long long)s_static_reused, s_static_pool.size(),
                 (unsigned long long)s_static_pool_destroyed);
        out.push_back(line);
    }
    if (s_bfull_redraws) {   // B-006
        char line[200];
        snprintf(line, sizeof line, "batches submitted early: %llu draws whose uploads no longer fit, recorded again in "
                 "the next batch", (unsigned long long)s_bfull_redraws);
        out.push_back(line);
    }
    if (s_aspc_n) {
        char line[300];
        snprintf(line, sizeof line, "asp compare: %llu targets compared, %llu equal; %.4f%% of pixels differ, the largest difference %llu",
                 (unsigned long long)s_aspc_n.load(), (unsigned long long)s_aspc_equal.load(),
                 s_aspc_px_total ? 100.0 * s_aspc_px / s_aspc_px_total : 0.0, (unsigned long long)s_aspc_maxd.load());
        out.push_back(line);
        snprintf(line, sizeof line, "asp vertex cache: converted without the cache %llu draws, %.1f MB, the largest %.1f MB",
                 (unsigned long long)s_vc_direct.load(), s_vc_direct_bytes / 1048576.0, s_vc_direct_max / 1048576.0);
        out.push_back(line);
    }
    {
        std::lock_guard<std::mutex> g(s_why_lock);
        for (auto& kv : s_why) {
            char line[300];
            snprintf(line, sizeof line, "not rendered: %llu %s", (unsigned long long)kv.second, kv.first.c_str());
            out.push_back(line);
        }
    }
    std::lock_guard<std::mutex> g(s_var_lock);
    char line[512];
    for (auto& kv : s_vars) {
        const VarAcc& v = kv.second;
        snprintf(line, sizeof line, "variant %016llx: %llu frames (%zu program variants), %llu with every draw compared; "
                 "draws equal %llu differ %llu; finals equal %llu of %llu | %s", (unsigned long long)kv.first,
                 (unsigned long long)v.frames, v.progs.size(), (unsigned long long)v.cmp_frames,
                 (unsigned long long)v.eq, (unsigned long long)v.diff, (unsigned long long)v.fin_eq,
                 (unsigned long long)v.fin, v.desc.c_str());
        out.push_back(line);
    }
    // frames not closed yet (their comparisons in flight, or the run's last)
    for (auto& kv : s_frames) {
        const FrameAcc& f = kv.second;
        if (!f.eq && !f.diff && !f.pending) continue;
        snprintf(line, sizeof line, "open frame %u: %u draws, compared equal %u differ %u, pending %d",
                 kv.first, f.draws, f.eq, f.diff, f.pending);
        out.push_back(line);
    }
}

#ifndef DOTHEROES_NATIVE_RELEASE
int slot_image(uint32_t vkformat, uint32_t w, uint32_t h, uint64_t* image)
{
    if (!render_ready()) return -1;
    std::lock_guard<std::mutex> g(s_slot_lock);
    for (size_t i = 0; i < s_simg.size(); i++) {
        SlotImg& s = s_simg[i];
        if (!s.busy && s.im->fmt == (VkFormat)vkformat && s.im->w == w && s.im->h == h) {
            s.busy = true; *image = (uint64_t)s.im->img; return (int)i;
        }
    }
    if (s_simg.size() >= kMaxSlotImages) return -1;
    uint32_t bpp = 0;
    switch ((VkFormat)vkformat) {
    case VK_FORMAT_R16G16B16A16_SFLOAT: bpp = 8; break;
    case VK_FORMAT_R32G32B32A32_SFLOAT: bpp = 16; break;
    default: bpp = 4; break;
    }
    // created here (the walker's thread): vkCreateImage is free-threaded; the
    // engine's copy takes it to GENERAL with its own barrier, and it stays
    // there (the native side reads it in GENERAL, ordered by the semaphore)
    Img* o = make_image((VkFormat)vkformat, w, h, 1, bpp, false);
    if (!o) return -1;
    o->external = true;
    o->layout = VK_IMAGE_LAYOUT_GENERAL;
    s_simg.push_back({ o, true });
    *image = (uint64_t)o->img;
    return (int)s_simg.size() - 1;
}
#endif  // DOTHEROES_NATIVE_RELEASE

#ifndef DOTHEROES_NATIVE_RELEASE
int slot_buffer(uint64_t bytes, uint64_t* buffer, int prio)
{
    if (!render_ready()) return -1;
    std::lock_guard<std::mutex> g(s_slot_lock);
    size_t busy = 0;
    for (const SlotBuf& b : s_sbuf) busy += b.busy;
    // the reserves: a sampled comparison leaves room for the change frames'
    // and the finals', a change frame's for the finals'
    const size_t keep = prio >= 2 ? 0 : prio == 1 ? kFinalReserve : kFinalReserve + kChangeReserve;
    if (busy + keep >= kMaxSlotBuffers) return -1;
    int best = -1;
    for (size_t i = 0; i < s_sbuf.size(); i++)
        if (!s_sbuf[i].busy && s_sbuf[i].b.n >= bytes && (best < 0 || s_sbuf[i].b.n < s_sbuf[best].b.n)) best = (int)i;
    if (best >= 0) { s_sbuf[best].busy = true; *buffer = (uint64_t)s_sbuf[best].b.b; return best; }
    if (s_sbuf.size() >= kMaxSlotBuffers) return -1;
    // bounded in bytes too, with the same reserves in bytes
    VkDeviceSize total = 0;
    for (const SlotBuf& b : s_sbuf) total += b.b.n;
    const VkDeviceSize cap = prio >= 2 ? kSlotBufferBytes : prio == 1 ? kSlotBufferBytes * 7 / 8 : kSlotBufferBytes * 5 / 8;
    if (total + bytes > cap) return -1;
    SlotBuf s;
    if (!make_buffer(s.b, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) return -1;
    s.busy = true; s.prio = prio;
    s_sbuf.push_back(s);
    *buffer = (uint64_t)s.b.b;
    return (int)s_sbuf.size() - 1;
}
#endif  // DOTHEROES_NATIVE_RELEASE

#ifndef DOTHEROES_NATIVE_RELEASE
int slot_semaphore(uint64_t* semaphore)
{
    if (!render_ready()) return -1;
    std::lock_guard<std::mutex> g(s_slot_lock);
    for (size_t i = 0; i < s_ssem.size(); i++)
        if (!s_ssem[i].busy) { s_ssem[i].busy = true; *semaphore = (uint64_t)s_ssem[i].s; return (int)i; }
    if (s_ssem.size() >= kMaxSlotSems) return -1;
    VkSemaphoreCreateInfo ci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkSemaphore s = VK_NULL_HANDLE;
    if (F.vkCreateSemaphore(D.device, &ci, nullptr, &s) != VK_SUCCESS) return -1;
    s_ssem.push_back({ s, true });
    *semaphore = (uint64_t)s;
    return (int)s_ssem.size() - 1;
}
#endif  // DOTHEROES_NATIVE_RELEASE

#ifndef DOTHEROES_NATIVE_RELEASE
void slot_release_image(int slot)
{
    std::lock_guard<std::mutex> g(s_slot_lock);
    if (slot >= 0 && (size_t)slot < s_simg.size()) s_simg[slot].busy = false;
}
#endif  // DOTHEROES_NATIVE_RELEASE

#ifndef DOTHEROES_NATIVE_RELEASE
void slot_release_buffer(int slot)
{
    std::lock_guard<std::mutex> g(s_slot_lock);
    if (slot >= 0 && (size_t)slot < s_sbuf.size()) s_sbuf[slot].busy = false;
}
#endif  // DOTHEROES_NATIVE_RELEASE

#ifndef DOTHEROES_NATIVE_RELEASE
void slot_release_semaphore(int slot)
{
    std::lock_guard<std::mutex> g(s_slot_lock);
    if (slot >= 0 && (size_t)slot < s_ssem.size()) s_ssem[slot].busy = false;
}
#endif  // DOTHEROES_NATIVE_RELEASE

// Which records' outputs are compared: the final composite of every
// DOTHEROES_PPFX_COMPARE_FINALS-th frame (default 1: every frame's), every
// draw of every DOTHEROES_PPFX_COMPARE_EVERY-th frame (default 30), and (the
// bridge decides) every draw after a structure change. A final's comparison
// waits for a readback buffer when all are busy, which at the display's pace
// costs frames (the owner's boss session, docs/NATIVE_R4.md section 6): play
// sessions sample the finals instead.
#ifndef DOTHEROES_NATIVE_RELEASE
int compare_wanted(const Rec* r)
{
    static int every = -1, finals = -1, off = -1;
    if (every < 0) { const char* e = getenv("DOTHEROES_PPFX_COMPARE_EVERY"); every = e && *e ? atoi(e) : 30; }
    if (finals < 0) { const char* e = getenv("DOTHEROES_PPFX_COMPARE_FINALS"); finals = e && *e ? atoi(e) : 1; }
    // DOTHEROES_PPFX_COMPARE=0: no comparison at all (the native renderer's own cost)
    if (off < 0) { const char* e = getenv("DOTHEROES_PPFX_COMPARE"); off = e && *e == '0'; }
    if (off) return kCmpNone;
    if (r->kind == kAspDraw) {   // R5: DOTHEROES_ASP_COMPARE_DRAWS=<n>: every asp draw of every n-th frame
        static int ad = -1;
        if (ad < 0) { const char* e = getenv("DOTHEROES_ASP_COMPARE_DRAWS"); ad = e && *e ? atoi(e) : 0; }
        return ad > 0 && asp_native() && r->frame % (uint32_t)ad == 0 && r->nneed && r->need[0].unit == 0xFF &&
               r->st.raster.color_mask ? kCmpEvery : kCmpNone;
    }
    if (r->kind != kDraw) return kCmpNone;
    const bool every_frame = every > 0 && r->frame % (uint32_t)every == 0;
    if (r->need[0].format == 0x08 && finals > 0 && r->frame % (uint32_t)finals == 0)
        return kCmpFinal;   // the final composite: the A8R8G8B8 display buffer
    return every_frame ? kCmpEvery : kCmpNone;
}
#endif  // DOTHEROES_NATIVE_RELEASE

void render_start()
{
    std::thread(run).detach();
#ifndef DOTHEROES_NATIVE_RELEASE
    std::thread(cmp_thread).detach();   // R3's comparisons with the engine's outputs (development)
#endif
}

}  // namespace ppfx

// ---- M9.2's entry points ----------------------------------------------------------------------------------

void (*g_ppfx_unforeseen_hook)(uint64_t key, const char* kind, double ms) = nullptr;

// M11.0f: the counters the session's report gives, now (port/devtools `coverage`): [0] pipelines built in play that the
// preparation had made, [1] that it had not, [2] [3] their milliseconds, [4] frames held building, [5] the longest
// (ms), [6] pipelines prepared for this GPU, [7] the warm-up's made so far
extern "C" void ppfx_render_coverage(double out[8])
{
    ppfx::Stats& st = ppfx::stats();
    out[0] = (double)st.n_pipe_prepared; out[1] = (double)st.n_pipe_unforeseen;
    out[2] = st.pipe_prepared_ns / 1e6; out[3] = st.pipe_unforeseen_ns / 1e6;
    out[4] = (double)st.n_build_frames; out[5] = st.build_frame_max_ns / 1e6;
    out[6] = (double)ppfx::s_prepared.size(); out[7] = (double)ppfx::s_warm_made.load();
}

// the pipeline cache saved now (a test's stop, the game's exit: ppfx_recorder.cpp, dev_state.cpp)
extern "C" void ppfx_native_cache_save(void)
{
    ppfx::pcache_save();
    {   // M9.2d: what play built, prepared or not, and the worst frame that held building
        ppfx::Stats& st = ppfx::stats();
        char line[400];
        snprintf(line, sizeof line, "render: pipelines built in play %llu: %llu prepared (%.1f ms), %llu not prepared "
                 "(%.1f ms, recorded for the next preparation); %llu frames held building, the longest %.1f ms (%.1f ms "
                 "of building); %zu pipelines prepared for this GPU (%u of them met in play before)",
                 (unsigned long long)(st.n_pipe_prepared + st.n_pipe_unforeseen), (unsigned long long)st.n_pipe_prepared,
                 st.pipe_prepared_ns / 1e6, (unsigned long long)st.n_pipe_unforeseen, st.pipe_unforeseen_ns / 1e6,
                 (unsigned long long)st.n_build_frames, st.build_frame_max_ns / 1e6, st.build_frame_max_build_ns / 1e6,
                 ppfx::s_prepared.size(), ppfx::s_met_before);
        ppfx::report_add(line);
        if (ppfx::s_gpl_mode) {   // M9.2g
            const std::string g = ppfx::gpl_report();
            ppfx::report_add(g.c_str());
            if (dh_log_session_active && dh_log_session_active()) dh_log(2, "shader", "%s", g.c_str() + 8);
        }
        if (ppfx::s_warm_total) {
            char w[300];
            const uint64_t t1 = ppfx::s_warm_t1.load();
            snprintf(w, sizeof w, "render: warm-up: %u of %u prepared pipelines made %s %.1f s, %llu taken by draws, %u "
                     "failed", ppfx::s_warm_made.load(), ppfx::s_warm_total.load(), t1 ? "in" : "so far, over",
                     ((t1 ? t1 : ppfx::now_ns()) - ppfx::s_warm_t0.load()) / 1e9,
                     (unsigned long long)st.n_pipe_warm.load(), ppfx::s_warm_failed.load());
            ppfx::report_add(w);
            if (dh_log_session_active && dh_log_session_active()) dh_log(2, "shader", "%s", w + 8);
        }
        if (dh_log_session_active && dh_log_session_active()) dh_log(2, "shader", "%s", line + 8);
    }
    std::lock_guard<std::mutex> lk(ppfx::s_rc_mu);
    char line[200];
    snprintf(line, sizeof line, "render: recipes %u kept, %u new this session; pipeline cache: %s",
             ppfx::s_rc_loaded, ppfx::s_rc_new, ppfx::s_pc_state.c_str());
    ppfx::report_add(line);
}

// `dotheroes --prepare` (main.cpp): the renderer's device and state set up on this thread (no game, no window),
// then every recipe's pipeline made through the pipeline cache; a JSON summary into `summary`. 0: every recipe
// made; 1: some failed; -1: the renderer did not start.
extern "C" int ppfx_native_prepare(void (*progress)(uint32_t done, uint32_t total, void* ctx), void* ctx,
                                   char* summary, int n, int check_only)
{
    ppfx::s_no_warm = true;   // M9.2d: the warm-up is the game's
    if (!ppfx::init()) {
        snprintf(summary, (size_t)n, "{\"error\":\"the renderer did not start\"}");
        return -1;
    }
    // the GPU and its driver (the diagnostics; a cache is valid for these only)
    VkPhysicalDeviceProperties props;
    ppfx::F.GetPhysicalDeviceProperties(ppfx::D.phys, &props);
    char gpu[400], name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE + 1];
    size_t j = 0;
    for (size_t i = 0; props.deviceName[i] && j + 1 < sizeof name; i++)
        if (props.deviceName[i] != '"' && props.deviceName[i] != '\\' && (unsigned char)props.deviceName[i] >= 0x20)
            name[j++] = props.deviceName[i];
    name[j] = 0;
    const uint32_t dv = props.driverVersion;
    char driver[48];
    if (props.vendorID == 0x10DE)   // NVIDIA's packing: 10.8.8.6 bits
        snprintf(driver, sizeof driver, "%u.%u", dv >> 22, (dv >> 14) & 0xFF);
    else
        snprintf(driver, sizeof driver, "%u.%u.%u", VK_VERSION_MAJOR(dv), VK_VERSION_MINOR(dv), VK_VERSION_PATCH(dv));
    snprintf(gpu, sizeof gpu, "\"gpu\":{\"name\":\"%s\",\"vendor\":\"0x%04X\",\"device\":\"0x%04X\",\"driver\":\"%s\","
             "\"driver_raw\":%u,\"vulkan\":\"%u.%u.%u\"}", name, props.vendorID, props.deviceID, driver, dv,
             VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion));
    if (check_only) {   // the state a launcher decides by: the cache valid here, how many recipes
        snprintf(summary, (size_t)n, "{\"check\":true,\"recipes\":%u,\"cache\":\"%s\",\"cache_mb\":%.2f,"
                 "\"prepared\":%s,%s}", ppfx::s_rc_loaded, ppfx::s_pc_state.c_str(), ppfx::s_pc_loaded / 1048576.0,
                 ppfx::s_pc_state == "reused" ? "true" : "false", gpu);
        return 0;
    }
    const ppfx::PrepareResult r = ppfx::prepare_run(progress, ctx);
    // M9.2b/c: the recorded recipes (made, failed: as before), the package's records from the disc, every distinct
    // translation and the disc's programs on their own, the time of each phase, what failed
    snprintf(summary, (size_t)n,
             "{\"recipes\":%u,\"made\":%u,\"failed\":%u,\"translated\":%u,\"from_cache\":%u,\"ms\":%.1f,"
             "\"cache\":\"%s\",\"cache_mb_before\":%.2f,\"cache_mb\":%.2f,\"threads\":%u,"
             "\"package\":{\"records\":%u,\"by_group\":%u,\"by_class\":%u,\"none\":%u,\"pipelines\":%u,"
             "\"made\":%u,\"failed\":%u},\"shaders\":{\"translations\":%u,\"text_failed\":%u,"
             "\"spirv_failed\":%u,\"disc_vertex\":%u,\"disc_fragment\":%u,\"disc_failed\":%u},"
             "\"ms_translate\":%.1f,\"ms_pipelines\":%.1f,\"failures\":[%s],\"probe\":%s,%s}",
             r.recipes, r.made, r.failed, r.translated, r.from_cache, r.ms, ppfx::s_pc_state.c_str(),
             ppfx::s_pc_loaded / 1048576.0, ppfx::s_pc_saved / 1048576.0, r.threads, r.pairs, r.pairs_group,
             r.pairs_class, r.pairs_none, r.static_recipes, r.static_made, r.static_failed, r.texts, r.text_failed,
             r.spirv_failed, r.programs_vp, r.programs_fp, r.programs_failed, r.ms_translate, r.ms_pipelines,
             r.failures.c_str(), r.probe.empty() ? "null" : r.probe.c_str(), gpu);
    return r.failed || r.static_failed ? 1 : 0;
}

// M9.2a (shader_discovery.cpp): a recipes file's records as the inventory checks them
namespace ppfx {
std::vector<sd::RecipeView> recipe_views(const std::string& path)
{
    long end = 0;
    std::vector<sd::RecipeView> out;
    for (const Recipe& r : recipes_read(path, &end))
        out.push_back({ r.s.kind, r.vp, r.fp, r.f.fp_ctrl, r.f.layout_mask, r.f.alpha_test, r.f.shadow_mask, r.s.rt,
                        r.s.df });
    return out;
}
}  // namespace ppfx

// M11.2f: the rendering resolution (ppfx_native.h)
namespace ppfx {
void render_resolution(uint32_t w, uint32_t h) { s_res_req.store((uint64_t)w << 32 | h, std::memory_order_release); }
void render_resolution_now(uint32_t* w, uint32_t* h, int* why)
{
    const uint32_t u = s_res_now.load(std::memory_order_relaxed);
    float sc;
    memcpy(&sc, &u, 4);
    if (w) *w = sdim(s_frame_gw, sc);
    if (h) *h = sdim(s_frame_gh, sc);
    if (why) *why = (int)s_res_why.load(std::memory_order_relaxed);
}
}  // namespace ppfx

// beta.7 G0: the measured frames' GPU time by PPFX pass, and the described frame (DOTHEROES_PPFX_PASSTIME)
namespace ppfx {
void passtime_report(FILE* f)
{
    if (!pt_on()) return;
    std::lock_guard<std::mutex> g(s_pt_lock);
    const size_t nf = s_pt_frames.size();
    if (!nf) { fprintf(f, "passtime: no frame measured (no passtime.on)\n"); return; }
    uint64_t ppfx = 0;
    for (int i = 0; i < kPtMax; i++) ppfx += s_pt[i].ns;
    fprintf(f, "passtime frames %zu gpu_us_per_frame %.1f: ppfx %.1f, other draws (scene, HUD) %.1f, copies %.1f, "
               "readbacks %.1f, other %.1f, ao %.1f, hdr %.1f; area copies made %llu\n", nf, s_pt_total / 1e3 / nf,
            ppfx / 1e3 / nf, s_pt_other[0] / 1e3 / nf, s_pt_other[1] / 1e3 / nf, s_pt_other[2] / 1e3 / nf,
            s_pt_other[3] / 1e3 / nf, s_pt_ao / 1e3 / nf, s_pt_hdr / 1e3 / nf, (unsigned long long)s_area_made);
    for (int i = 0; i < kPtMax; i++)
        if (s_pt[i].n)
            fprintf(f, "passtime pass %d n %llu mean_us %.2f %s\n", i, (unsigned long long)s_pt[i].n,
                    s_pt[i].ns / 1e3 / s_pt[i].n, s_pt[i].desc.c_str());
    fputs(s_pt_map.c_str(), f);
}
}  // namespace ppfx

// beta.7 G5: the sampler census (DOTHEROES_PPFX_SAMPLER_CENSUS)
namespace ppfx {
void hl_report(FILE* f)   // beta.7 HDR H2
{
    if (!s_hl.captures && !s_hl.said) return;
    fprintf(f, "native hdr_highlights captures %llu presents %llu with_gain %llu\n", (unsigned long long)s_hl.captures,
            (unsigned long long)s_hl.presents, (unsigned long long)s_hl.gained);
}
void ao_report(FILE* f)
{
    if (!ao_on() && !s_ao.runs && !s_ao_switches) return;
    fprintf(f, "native ao %d%% (%s resolution): runs %llu, failed %llu; switches %llu, images released %llu, live now %d\n",
            ao_strength_now(), ao_cfg().half ? "half" : "full", (unsigned long long)s_ao.runs,
            (unsigned long long)s_ao.no_scene, (unsigned long long)s_ao_switches.load(), (unsigned long long)s_ao.released,
            (s_ao.a ? 1 : 0) + (s_ao.b ? 1 : 0));
}

void shadow_report(FILE* f)
{
    std::lock_guard<std::mutex> g(s_shadow_lock);
    if (s_shadow_sizes.empty()) return;
    fprintf(f, "native shadow_maps x%g (switches %llu): made", shadow_factor(), (unsigned long long)s_shadow_switches.load());
    for (const auto& z : s_shadow_sizes) fprintf(f, " %s;", z.c_str());
    fprintf(f, " live now:");
    for (const auto& kv : s_depths)
        if (kv.second && kv.second->depth_only) fprintf(f, " %ux%u;", kv.second->w, kv.second->h);
    fprintf(f, "\n");
}

void census_report(FILE* f)
{
    if (!census_on()) return;
    std::lock_guard<std::mutex> g(s_cs_lock);
    if (s_cs_frames.empty()) { fprintf(f, "census: no frame counted (no passtime.on)\n"); return; }
    uint64_t all = 0, all3d = 0, elig = 0;
    std::set<uint64_t> tex3d, texelig;
    for (auto& [k, c] : s_cs) {
        const bool is3d = k >> 20 & 1, tgt = k >> 19 & 1, mip = k >> 4 & 1;
        const uint32_t minf = k >> 12 & 7, magf = k >> 8 & 7;
        all += c.units;
        if (is3d && !tgt) { all3d += c.units; tex3d.insert(c.tex.begin(), c.tex.end()); }
        if (is3d && !tgt && mip && (minf == 4 || minf == 6) && magf == 2) { elig += c.units; texelig.insert(c.tex.begin(), c.tex.end()); }
    }
    fprintf(f, "census frames %zu units %llu; 3D textures: units %llu, distinct %zu; eligible for anisotropy (3D, a texture, "
               "linear min and mag, mipmapped): units %llu (%.1f%% of 3D), distinct %zu\n", s_cs_frames.size(),
            (unsigned long long)all, (unsigned long long)all3d, tex3d.size(), (unsigned long long)elig,
            all3d ? 100.0 * elig / all3d : 0.0, texelig.size());
    for (auto& [k, c] : s_cs)
        fprintf(f, "census class %s %s min %u mag %u mips %s aniso %u: units %llu (%.1f a frame), distinct %zu\n",
                k >> 20 & 1 ? "3D" : "2D", k >> 19 & 1 ? "target" : "texture", k >> 12 & 7, k >> 8 & 7,
                k >> 4 & 1 ? "yes" : "no", k & 7, (unsigned long long)c.units, (double)c.units / s_cs_frames.size(), c.tex.size());
}
}  // namespace ppfx

// beta.7 G2: the depth of field's strength, live (the in-game menu)
extern "C" void dotheroes_set_dof_strength(int pct)
{
    ppfx::s_dof.store(pct < 0 ? 0 : pct > 100 ? 100 : pct, std::memory_order_relaxed);
}

// beta.7 G5: the texture filtering, live (the in-game menu): the anisotropy ratio (0 or 1: the game's own)
extern "C" void dotheroes_set_texture_filtering(int ratio)
{
    ppfx::s_texfilt.store(ratio >= 16 ? 16 : ratio >= 8 ? 8 : ratio >= 4 ? 4 : ratio >= 2 ? 2 : 1, std::memory_order_relaxed);
}

// beta.7 G6: Shadow detail (0 standard, 1 high) and Ambient occlusion (0 off, 1 on), live (the in-game menu)
extern "C" void dotheroes_set_shadow_detail(int high)
{
    const int v = high ? 1 : 0;
    ppfx::shadow_factor();   // the start's value read first
    if (ppfx::s_shadow_detail.exchange(v, std::memory_order_relaxed) != v) ppfx::s_shadow_switches++;
}
// beta.7 HDR H2: Settings > Display > HDR highlights (0 off: H1's output; 1 low, 2 medium, 3 high), live
extern "C" void dotheroes_set_hdr_highlights(int level) { ppfx::s_hl_level.store(level < 0 ? 0 : level > 3 ? 3 : level); }

extern "C" void dotheroes_set_ambient_occlusion(int on)
{
    const int v = on ? ppfx::kAoOn : 0;
    ppfx::ao_strength_now();
    if (ppfx::s_ao_strength.exchange(v, std::memory_order_relaxed) != v) ppfx::s_ao_switches++;
}

// beta.7 G3: the scaling below the output's size, live (the in-game menu): 0 smooth, 1 sharp
extern "C" void dotheroes_set_scaling(int sharp)
{
    ppfx::s_scaling.store(sharp ? 1 : 0, std::memory_order_relaxed);
}
