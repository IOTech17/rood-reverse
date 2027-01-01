/* Vulkan end of the hardware renderer (see pc_gpu_backend.h; what is drawn
 * is decided in gpu_gl.c, whose shaders and rules it shares).
 *
 * Commands are recorded in order into one of SLOTS command buffers, each
 * with its own memory for vertices and uploads; it is submitted when the
 * picture is shown, when its memory is full, or before a read-back. The
 * queue is the one of SDL's renderer (same thread), which submits after us
 * and so shows a finished picture without further synchronisation.
 *
 * Images: vram (native, R16UI), target (scaled; several samples with
 * --antialias), tmp (a copy of target areas: mask test, moves, averaged
 * samples), kept (drawn VRAM read as a texture), pics (what is shown).
 * Only core Vulkan 1.0, without optional features: SDL's device has none.
 * Hence the shader itself does the anisotropic filtering of texture packs. */
#include "pc_gpu_vk.h"
#include "pc_gpu.h"
#include "pc_gpu_backend.h"
#include "pc_gpu_gl.h"
#include "pc_platform.h"
#include "pc_steady.h"
#include "pc_times.h"

#ifdef PC_VULKAN
#define VK_NO_PROTOTYPES
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan_core.h>

#include "pc_vk_shaders.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define INSTANCE_FUNCTIONS(X)                                                                                         \
    X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceFormatProperties)          \
    X(GetDeviceProcAddr)
#define DEVICE_FUNCTIONS(X)                                                                                           \
    X(GetDeviceQueue) X(QueueSubmit) X(DeviceWaitIdle) X(CreateImage) X(DestroyImage) X(CreateImageView)               \
    X(DestroyImageView) X(GetImageMemoryRequirements) X(BindImageMemory) X(AllocateMemory) X(FreeMemory)               \
    X(MapMemory) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory)                   \
    X(CreateRenderPass) X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateSampler)               \
    X(DestroySampler) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreateDescriptorPool)               \
    X(DestroyDescriptorPool) X(ResetDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets)                  \
    X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateShaderModule) X(DestroyShaderModule)                      \
    X(CreateGraphicsPipelines) X(DestroyPipeline) X(CreateCommandPool) X(DestroyCommandPool)                           \
    X(AllocateCommandBuffers) X(ResetCommandPool) X(BeginCommandBuffer) X(EndCommandBuffer) X(CreateFence)              \
    X(DestroyFence) X(WaitForFences) X(ResetFences) X(CmdPipelineBarrier) X(CmdCopyBufferToImage)                      \
    X(CmdCopyImageToBuffer) X(CmdCopyImage) X(CmdResolveImage) X(CmdBlitImage) X(CmdBeginRenderPass)                   \
    X(CmdEndRenderPass) X(CmdClearAttachments) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdBindVertexBuffers)     \
    X(CmdPushConstants) X(CmdSetViewport) X(CmdSetScissor) X(CmdSetBlendConstants) X(CmdDraw)                          \
    X(CreateQueryPool) X(DestroyQueryPool) X(CmdResetQueryPool) X(CmdWriteTimestamp) X(GetQueryPoolResults)
#define DECLARE(n) static PC_HOST PFN_vk##n vk##n;
INSTANCE_FUNCTIONS(DECLARE)
DEVICE_FUNCTIONS(DECLARE)
#undef DECLARE

enum {
    SLOTS = 3,
    SLOT_BYTES = 16 << 20, /* vertices and uploads of one command buffer */
    MARKS = 1024,          /* --times: timestamps of one command buffer */
    SETS_MAX = 1024,       /* texture pack images changed in one command buffer */
    PACK_MAX = 4096,
    PIPE_MASK = 18, /* after the 6 blends x 3 stencil uses */
    PIPE_COPY,
    PIPE_MOVE,
    PIPE_PICTURE,
    PIPE_ROOM, /* in roomPass: the 6 blends x without, with the depth test; the depth only */
    PIPE_DEPTH = PIPE_ROOM + 12,
    PIPES,
    /* The part of the VRAM with a depth: where the game draws rooms, two
     * pictures side by side. */
    ROOM_W = 640,
    ROOM_H = 256
};

typedef struct {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    VkImageAspectFlags aspect;
    int w, h, levels;
    /* Its last use: what the next one waits for. */
    VkImageLayout layout;
    VkPipelineStageFlags stage;
    VkAccessFlags access;
} Image;

typedef struct {
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    int pending;
    VkBuffer buffer;
    VkDeviceMemory memory;
    uint8_t* map;
    size_t used;
    VkDescriptorPool sets;
    int setCount;
    VkQueryPool times; /* --times */
    int marks, batches, passes;
    uint8_t* part; /* what the time up to each mark went to; heap */
} Slot;

typedef struct {
    int32_t texWin[4];
    int32_t pass, exact, smoothTex, scaleI;
} DrawPush;
typedef struct {
    int32_t rect[4];
    int32_t from[2], scaleD, exact;
} CopyPush;

static PC_HOST SDL_Renderer* sdl;
static PC_HOST VkPhysicalDevice physical;
static PC_HOST VkDevice device;
static PC_HOST VkQueue queue;
static PC_HOST uint32_t family;
static PC_HOST int scale, exactColours, failed;
static PC_HOST VkFormat colourFormat, stencilFormat;
static PC_HOST VkSampleCountFlagBits samples;
/* 16 bits of depth: 47 MB at scale 6 with 4 samples. */
#define DEPTH_FORMAT VK_FORMAT_D16_UNORM
static PC_HOST Image depth;
static PC_HOST VkRenderPass roomPass;
static PC_HOST VkFramebuffer roomFb;
static PC_HOST int inRoom;
static PC_HOST Image vram, target, stencil, tmp, kept, none, stash;
static PC_HOST Image pics[2]; /* the game's, and the one between (pc_between.h) */
static PC_HOST VkRenderPass targetPass, picPass;
static PC_HOST VkFramebuffer targetFb, picFbs[2];
static PC_HOST VkSampler nearest, smooth;
static PC_HOST VkDescriptorSetLayout setLayout;
static PC_HOST VkPipelineLayout layout;
static PC_HOST VkPipeline pipes[PIPES];
static PC_HOST VkDescriptorPool ownSets;
static PC_HOST VkDescriptorSet keptSet, tmpSet, targetSet;
static PC_HOST Slot slots[SLOTS];
static PC_HOST Slot* slot; /* being recorded, or NULL */
static PC_HOST int slotNext, inPass;
static PC_HOST SDL_Texture* picTextures[2];
static PC_HOST struct Pack {
    Image image;
    int sharp;
}* packs; /* PACK_MAX, heap */
static PC_HOST int packCount;
/* The last set made for a pack's images, while its slot is recorded. */
static PC_HOST VkDescriptorSet packSet;
static PC_HOST unsigned packSetTex, packSetPal;

/* An error: Vulkan is given up, the window goes on with the software picture. */
static int ok(VkResult r, const char* what)
{
    if (r == VK_SUCCESS) {
        return 1;
    }
    if (!failed) {
        pc_log("vulkan: %s failed (%d): showing the software picture", what, (int)r);
    }
    failed = 1;
    return 0;
}
#define TRY(call) ok(call, #call)

static int memory_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties m;
    vkGetPhysicalDeviceMemoryProperties(physical, &m);
    for (uint32_t i = 0; i < m.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (m.memoryTypes[i].propertyFlags & want) == want) {
            return (int)i;
        }
    }
    return -1;
}

static int allocate(VkMemoryRequirements need, VkMemoryPropertyFlags want, VkDeviceMemory* out)
{
    VkMemoryAllocateInfo a = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, need.size, 0 };
    int type = memory_type(need.memoryTypeBits, want);
    if (type < 0) {
        type = memory_type(need.memoryTypeBits, 0);
    }
    a.memoryTypeIndex = (uint32_t)type;
    return TRY(vkAllocateMemory(device, &a, NULL, out));
}

static void destroy_image(Image* i)
{
    vkDestroyImageView(device, i->view, NULL);
    vkDestroyImage(device, i->image, NULL);
    vkFreeMemory(device, i->memory, NULL);
    memset(i, 0, sizeof *i);
}

static int make_image(Image* i, VkFormat format, int w, int h, int levels, VkSampleCountFlagBits count,
    VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    VkImageCreateInfo c = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkImageViewCreateInfo v = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkMemoryRequirements need;
    memset(i, 0, sizeof *i);
    c.imageType = VK_IMAGE_TYPE_2D;
    c.format = format;
    c.extent = (VkExtent3D) { (uint32_t)w, (uint32_t)h, 1 };
    c.mipLevels = (uint32_t)levels;
    c.arrayLayers = 1;
    c.samples = count;
    c.tiling = VK_IMAGE_TILING_OPTIMAL;
    c.usage = usage;
    if (!TRY(vkCreateImage(device, &c, NULL, &i->image))) {
        return 0;
    }
    vkGetImageMemoryRequirements(device, i->image, &need);
    if (!allocate(need, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &i->memory)
        || !TRY(vkBindImageMemory(device, i->image, i->memory, 0))) {
        return 0;
    }
    v.image = i->image;
    v.viewType = VK_IMAGE_VIEW_TYPE_2D;
    v.format = format;
    v.subresourceRange = (VkImageSubresourceRange) { aspect, 0, (uint32_t)levels, 0, 1 };
    i->aspect = aspect;
    i->w = w;
    i->h = h;
    i->levels = levels;
    i->stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    return TRY(vkCreateImageView(device, &v, NULL, &i->view));
}

/* --times: the time since the last mark went to this part. */
static int finish(void);

static void mark(int part)
{
    if (pc_times_on && slot->marks < MARKS) {
        slot->part[slot->marks] = (uint8_t)part;
        vkCmdWriteTimestamp(slot->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, slot->times, (uint32_t)slot->marks++);
    }
}

static void read_marks(Slot* s)
{
    uint64_t at[MARKS];
    static PC_HOST float period;
    int64_t parts[PC_TIME_PARTS] = { 0 };
    if (period == 0) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(physical, &p);
        period = p.limits.timestampPeriod;
    }
    if (s->marks > 1 && vkGetQueryPoolResults(device, s->times, 0, (uint32_t)s->marks, sizeof at, at, sizeof at[0],
            VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        for (int i = 1; i < s->marks; ++i) {
            parts[s->part[i]] += (int64_t)((double)(at[i] - at[i - 1]) * period);
        }
        pc_times_gpu(parts, s->batches, s->passes);
    }
}

static void end_pass(void)
{
    if (inPass) {
        vkCmdEndRenderPass(slot->cb);
        inPass = 0;
    }
}

/* The commands recorded so far go to the GPU. */
static void submit(void)
{
    VkSubmitInfo s = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    if (slot == NULL) {
        return;
    }
    end_pass();
    mark(PC_TIME_DRAW);
    s.commandBufferCount = 1;
    s.pCommandBuffers = &slot->cb;
    if (TRY(vkEndCommandBuffer(slot->cb)) && TRY(vkQueueSubmit(queue, 1, &s, slot->fence))) {
        slot->pending = 1;
    }
    slot = NULL;
}

/* A command buffer being recorded with size bytes free; 0 after a failure. */
static int record(size_t size)
{
    VkCommandBufferBeginInfo b = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    if (slot != NULL && slot->used + size + 16 > SLOT_BYTES) {
        submit();
    }
    if (failed) {
        return 0;
    }
    if (slot != NULL) {
        return 1;
    }
    Slot* s = &slots[slotNext];
    slotNext = (slotNext + 1) % SLOTS;
    if (s->pending) {
        if (!TRY(vkWaitForFences(device, 1, &s->fence, VK_TRUE, UINT64_MAX))
            || !TRY(vkResetFences(device, 1, &s->fence))) {
            return 0;
        }
        s->pending = 0;
        if (pc_times_on) {
            read_marks(s);
        }
    }
    vkResetCommandPool(device, s->pool, 0);
    vkResetDescriptorPool(device, s->sets, 0);
    s->setCount = 0;
    s->used = 0;
    packSet = VK_NULL_HANDLE;
    b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!TRY(vkBeginCommandBuffer(s->cb, &b))) {
        return 0;
    }
    slot = s;
    if (pc_times_on) {
        s->marks = s->batches = s->passes = 0;
        vkCmdResetQueryPool(s->cb, s->times, 0, MARKS);
        mark(PC_TIME_DRAW);
    }
    return 1;
}

/* size bytes of the slot's memory (record() made room): their offset. */
static size_t take(size_t size)
{
    size_t at = (slot->used + 15) & ~(size_t)15;
    slot->used = at + size;
    return at;
}

/* The image's next use, after its last one (outside a render pass). */
static void use(Image* i, VkImageLayout to, VkPipelineStageFlags stage, VkAccessFlags access)
{
    const VkAccessFlags writes
        = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    if (i->layout == to && !((i->access | access) & writes)) {
        i->stage |= stage;
        i->access |= access;
        return;
    }
    b.srcAccessMask = i->access & writes;
    b.dstAccessMask = access;
    b.oldLayout = i->layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = i->image;
    b.subresourceRange = (VkImageSubresourceRange) { i->aspect, 0, (uint32_t)i->levels, 0, 1 };
    vkCmdPipelineBarrier(slot->cb, i->stage, stage, 0, 0, NULL, 0, NULL, 1, &b);
    i->layout = to;
    i->stage = stage;
    i->access = access;
}

static void use_from(Image* i)
{
    use(i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
}
static void use_to(Image* i)
{
    use(i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
}
static void use_read(Image* i)
{
    use(i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
}

/* Begins drawing into the target, if not already. What the shaders read
 * must be in place: every change of an image ends the pass. */
static void begin_pass_in(int room)
{
    VkRenderPassBeginInfo b = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    VkViewport v = { 0, 0, (float)target.w, (float)target.h, 0, 1 };
    if (inPass) {
        if (inRoom == room) {
            return;
        }
        end_pass();
    }
    use_read(&vram);
    use_read(&kept);
    use_read(&tmp);
    use(&target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    use(room ? &depth : &stencil, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    b.renderPass = room ? roomPass : targetPass;
    b.framebuffer = room ? roomFb : targetFb;
    b.renderArea.extent = (VkExtent2D) { (uint32_t)(room ? depth.w : target.w), (uint32_t)(room ? depth.h : target.h) };
    vkCmdBeginRenderPass(slot->cb, &b, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdSetViewport(slot->cb, 0, 1, &v);
    ++slot->passes;
    inPass = 1;
    inRoom = room;
}

static void begin_pass(void) { begin_pass_in(0); }

/* A rectangle in target pixels, cut to the target. */
static VkRect2D cut(int x, int y, int w, int h)
{
    int x1 = x + w > target.w ? target.w : x + w, y1 = y + h > target.h ? target.h : y + h;
    x = x < 0 ? 0 : x;
    y = y < 0 ? 0 : y;
    return (VkRect2D) { { x, y }, { (uint32_t)(x1 > x ? x1 - x : 0), (uint32_t)(y1 > y ? y1 - y : 0) } };
}

static void vk_upload(int x, int y, int w, int h)
{
    size_t size = (size_t)w * h * 2, at;
    VkBufferImageCopy c = { 0 };
    if (!record(size)) {
        return;
    }
    end_pass();
    at = take(size);
    for (int row = 0; row < h; ++row) {
        memcpy(slot->map + at + (size_t)row * w * 2, &pc_vram[y + row][x], (size_t)w * 2);
    }
    c.bufferOffset = at;
    c.imageSubresource = (VkImageSubresourceLayers) { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    c.imageOffset = (VkOffset3D) { x, y, 0 };
    c.imageExtent = (VkExtent3D) { (uint32_t)w, (uint32_t)h, 1 };
    mark(PC_TIME_DRAW);
    use_to(&vram);
    vkCmdCopyBufferToImage(slot->cb, slot->buffer, vram.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    mark(PC_TIME_UPLOAD);
}

/* A rectangle of the target drawn from an image: the native VRAM's copy
 * (PIPE_COPY) or tmp, moved by dx, dy target pixels (PIPE_MOVE). */
static void draw_rect(int pipe, int x, int y, int w, int h, int dx, int dy)
{
    CopyPush p = { { x, y, w, h }, { dx, dy }, scale, exactColours };
    VkRect2D r = cut(x * scale, y * scale, w * scale, h * scale);
    begin_pass();
    vkCmdSetScissor(slot->cb, 0, 1, &r);
    vkCmdBindPipeline(slot->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[pipe]);
    vkCmdBindDescriptorSets(slot->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &tmpSet, 0, NULL);
    vkCmdPushConstants(slot->cb, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
    vkCmdDraw(slot->cb, 4, 1, 0, 0);
}

static void vk_copy(int x, int y, int w, int h)
{
    if (record(0)) {
        draw_rect(PIPE_COPY, x, y, w, h, 0, 0);
    }
}

static void vk_fill(int x, int y, int w, int h, float r, float g, float b)
{
    VkClearAttachment a = { VK_IMAGE_ASPECT_COLOR_BIT, 0, { .color = { .float32 = { r, g, b, 0 } } } };
    VkClearRect c = { cut(x * scale, y * scale, w * scale, h * scale), 0, 1 };
    if (c.rect.extent.width == 0 || c.rect.extent.height == 0 || !record(0)) {
        return;
    }
    begin_pass();
    vkCmdClearAttachments(slot->cb, 1, &a, 1, &c);
}

/* An area of the target (its pixels) into an image of the same size, its
 * samples averaged. */
static void from_target(Image* to, VkRect2D r)
{
    VkImageSubresourceLayers one = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    VkOffset3D at = { r.offset.x, r.offset.y, 0 };
    VkExtent3D size = { r.extent.width, r.extent.height, 1 };
    if (size.width == 0 || size.height == 0) {
        return;
    }
    end_pass();
    mark(PC_TIME_DRAW);
    use_from(&target);
    use_to(to);
    if (samples == VK_SAMPLE_COUNT_1_BIT) {
        VkImageCopy c = { one, at, one, at, size };
        vkCmdCopyImage(slot->cb, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to->image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    } else {
        VkImageResolve c = { one, at, one, at, size };
        vkCmdResolveImage(slot->cb, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to->image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    }
    mark(PC_TIME_COPY);
}

static void vk_keep(int x0, int y0, int x1, int y1)
{
    if (record(0)) {
        from_target(&kept, cut(x0 * scale, y0 * scale, (x1 - x0 + 1) * scale, (y1 - y0 + 1) * scale));
    }
}

static void vk_move(int sx, int sy, int dx, int dy, int w, int h)
{
    if (record(0)) {
        from_target(&tmp, cut(sx * scale, sy * scale, w * scale, h * scale));
        draw_rect(PIPE_MOVE, dx, dy, w, h, (sx - dx) * scale, (sy - dy) * scale);
    }
}

/* An area of the target with all its samples. */
static int vk_stash(int x, int y, int w, int h, int back)
{
    VkImageSubresourceLayers one = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    VkOffset3D at = { x * scale, y * scale, 0 }, origin = { 0, 0, 0 };
    VkImageCopy c = { one, back ? origin : at, one, back ? at : origin, { (uint32_t)(w * scale), (uint32_t)(h * scale), 1 } };
    if (w * scale > stash.w || h * scale > stash.h) {
        if (!finish()) {
            return 0;
        }
        destroy_image(&stash);
        if (!make_image(&stash, colourFormat, w * scale, h * scale, 1, samples,
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            return 0;
        }
    }
    if (!record(0)) {
        return 0;
    }
    end_pass();
    mark(PC_TIME_DRAW);
    use_from(back ? &stash : &target);
    use_to(back ? &target : &stash);
    vkCmdCopyImage(slot->cb, back ? stash.image : target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        back ? target.image : stash.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    mark(PC_TIME_COPY);
    return 1;
}

static void write_set(VkDescriptorSet set, const Image* source, const Image* rep, VkSampler repSampler, const Image* pal)
{
    VkDescriptorImageInfo i[4] = {
        { nearest, vram.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
        { nearest, source->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
        { repSampler, rep->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
        { nearest, pal->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
    };
    VkWriteDescriptorSet w[4];
    memset(w, 0, sizeof w);
    for (uint32_t k = 0; k < 4; ++k) {
        w[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[k].dstSet = set;
        w[k].dstBinding = k;
        w[k].descriptorCount = 1;
        w[k].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[k].pImageInfo = &i[k];
    }
    vkUpdateDescriptorSets(device, 4, w, 0, NULL);
}

/* The set reading a texture pack's image and palette (0: none). */
static VkDescriptorSet pack_set(unsigned tex, unsigned pal)
{
    VkDescriptorSetAllocateInfo a = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, slot->sets, 1, &setLayout };
    if (tex == 0 && pal == 0) {
        return keptSet;
    }
    if (packSet == VK_NULL_HANDLE || tex != packSetTex || pal != packSetPal) {
        if (!TRY(vkAllocateDescriptorSets(device, &a, &packSet))) {
            packSet = VK_NULL_HANDLE;
            return keptSet;
        }
        ++slot->setCount;
        packSetTex = tex;
        packSetPal = pal;
        write_set(packSet, &kept, tex ? &packs[tex - 1].image : &none,
            tex && !packs[tex - 1].sharp ? smooth : nearest, pal ? &packs[pal - 1].image : &none);
    }
    return packSet;
}

static void vk_draw(const PcGpuBatch* b, const PcGpuVert* v, int count)
{
    size_t size = sizeof *v * (size_t)count;
    VkRect2D r = cut(b->clip[0] * scale, b->clip[1] * scale, (b->clip[2] - b->clip[0] + 1) * scale,
        (b->clip[3] - b->clip[1] + 1) * scale);
    /* As the GL end: exact colours keep mode 0's halves just below. */
    float half = exactColours ? 0.493f : 0.5f;
    float constant[4] = { half, half, half, 1 };
    int stencilUse = !b->checkMask ? 0 : b->setMask ? 2 : 1;
    int exactBlended = exactColours && b->blend == 3 ? 2 : exactColours;
    DrawPush p = { { b->texWin[0], b->texWin[1], b->texWin[2], b->texWin[3] }, 0, 0,
        pc_gpu_gl_filter | pc_gpu_gl_aniso << 4 | 512, scale };
    VkDeviceSize at;
    VkDescriptorSet set;
    /* With the depth, and what comes between: without leaving its pass. */
    int room = roomFb != VK_NULL_HANDLE && !b->checkMask && b->clip[2] < ROOM_W && b->clip[3] < ROOM_H && (b->depth != 0 || (inPass && inRoom));
    if (b->depth == 1 && !room) {
        return;
    }
    if (r.extent.width == 0 || r.extent.height == 0) {
        return;
    }
    if (slot != NULL && slot->setCount >= SETS_MAX) {
        submit();
    }
    if (!record(size)) {
        return;
    }
    at = take(size);
    memcpy(slot->map + at, v, size);
    if (b->blend == 3) {
        constant[0] = constant[1] = constant[2] = exactColours ? 1.0f : 0.25f; /* exact: a quarter already */
    }
    if (b->checkMask) {
        /* Stencil 1 where the mask bit is set; the batch draws where it is 0. */
        VkClearAttachment a = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, { .depthStencil = { 0, 0 } } };
        VkClearRect c = { r, 0, 1 };
        from_target(&tmp, r);
        begin_pass();
        vkCmdClearAttachments(slot->cb, 1, &a, 1, &c);
        vkCmdSetScissor(slot->cb, 0, 1, &r);
        vkCmdBindPipeline(slot->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[PIPE_MASK]);
        vkCmdBindDescriptorSets(slot->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &tmpSet, 0, NULL);
        vkCmdDraw(slot->cb, 4, 1, 0, 0);
    }
    begin_pass_in(room);
    ++slot->batches;
    if (b->blend == 4) {
        mark(PC_TIME_DRAW);
    }
    set = pack_set(b->repTex, b->refPal);
    vkCmdSetScissor(slot->cb, 0, 1, &r);
    vkCmdSetBlendConstants(slot->cb, constant);
    vkCmdBindDescriptorSets(slot->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    vkCmdBindVertexBuffers(slot->cb, 0, 1, &slot->buffer, &at);
    if (b->depthClear) {
        VkClearAttachment a = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, { .depthStencil = { 1, 0 } } };
        VkClearRect c = { r, 0, 1 };
        vkCmdClearAttachments(slot->cb, 1, &a, 1, &c);
    }
    if (b->depth == 1) {
        p.pass = 3;
        vkCmdBindPipeline(slot->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[PIPE_DEPTH]);
        vkCmdPushConstants(slot->cb, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
        vkCmdDraw(slot->cb, (uint32_t)count, 1, 0, 0);
        return;
    }
    for (int pass = b->twoPass ? 1 : 0; pass <= (b->twoPass ? 2 : 0); ++pass) {
        int blend = pass == 1 ? -1 : b->blend;
        p.pass = pass;
        p.exact = pass == 1 ? exactColours : exactBlended;
        vkCmdBindPipeline(slot->cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
            pipes[room ? PIPE_ROOM + (blend + 1) * 2 + (b->depth != 0) : (blend + 1) * 3 + stencilUse]);
        vkCmdPushConstants(slot->cb, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
        vkCmdDraw(slot->cb, (uint32_t)count, 1, 0, 0);
    }
    if (b->blend == 4) {
        mark(PC_TIME_BLUR);
    }
}

static int make_buffer(size_t size, VkBufferUsageFlags usage, VkMemoryPropertyFlags want, VkBuffer* buffer,
    VkDeviceMemory* memory, uint8_t** map)
{
    VkBufferCreateInfo c = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryRequirements need;
    c.size = size;
    c.usage = usage;
    if (!TRY(vkCreateBuffer(device, &c, NULL, buffer))) {
        return 0;
    }
    vkGetBufferMemoryRequirements(device, *buffer, &need);
    return allocate(need, want | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, memory)
        && TRY(vkBindBufferMemory(device, *buffer, *memory, 0))
        && TRY(vkMapMemory(device, *memory, 0, VK_WHOLE_SIZE, 0, (void**)map));
}

/* Everything recorded is submitted and done. */
static int finish(void)
{
    submit();
    return !failed && TRY(vkDeviceWaitIdle(device));
}

static int vk_read(int x, int y, int w, int h, uint8_t* rgba)
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint8_t* map = NULL;
    VkBufferImageCopy c = { 0 };
    int five = colourFormat == VK_FORMAT_A1R5G5B5_UNORM_PACK16, done = 0;
    size_t size = (size_t)w * h * (five ? 2 : 4);
    if (record(0) && make_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &buffer, &memory, &map)) {
        from_target(&tmp, cut(x, y, w, h));
        use_from(&tmp);
        c.imageSubresource = (VkImageSubresourceLayers) { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        c.imageOffset = (VkOffset3D) { x, y, 0 };
        c.imageExtent = (VkExtent3D) { (uint32_t)w, (uint32_t)h, 1 };
        vkCmdCopyImageToBuffer(slot->cb, tmp.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &c);
        done = finish();
    }
    for (size_t i = 0; done && five && i < (size_t)w * h; ++i) {
        uint16_t p = ((const uint16_t*)(const void*)map)[i];
        for (int k = 0; k < 3; ++k) { /* as GL gives them: 31 is 255 */
            rgba[i * 4 + k] = (uint8_t)((((p >> (10 - 5 * k)) & 31) * 255 + 15) / 31);
        }
        rgba[i * 4 + 3] = p >> 15 ? 255 : 0;
    }
    if (done && !five) {
        memcpy(rgba, map, size);
    }
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, memory, NULL);
    return done;
}

/* A texture pack's image, with its mipmaps when it is filtered. */
static unsigned vk_texture(const void* rgba, int pitch, int w, int h, int sharp)
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint8_t* map = NULL;
    VkBufferImageCopy c = { 0 };
    int levels = 1, done;
    Image* i = &packs[packCount].image;
    if (packCount == PACK_MAX || failed) {
        return 0;
    }
    while (!sharp && (w >> levels || h >> levels)) {
        ++levels;
    }
    if (!make_image(i, VK_FORMAT_R8G8B8A8_UNORM, w, h, levels, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT)
        || !make_buffer((size_t)w * h * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0, &buffer, &memory, &map)
        || !record(0)) {
        return 0;
    }
    for (int y = 0; y < h; ++y) {
        memcpy(map + (size_t)y * w * 4, (const uint8_t*)rgba + (size_t)y * pitch, (size_t)w * 4);
    }
    end_pass();
    c.imageSubresource = (VkImageSubresourceLayers) { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    c.imageExtent = (VkExtent3D) { (uint32_t)w, (uint32_t)h, 1 };
    use_to(i);
    vkCmdCopyBufferToImage(slot->cb, buffer, i->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    for (int l = 1; l < levels; ++l) { /* each level from the one before, in the general layout */
        VkImageBlit b = { 0 };
        VkMemoryBarrier m = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
        if (l == 1) {
            use(i, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        }
        b.srcSubresource = (VkImageSubresourceLayers) { VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)l - 1, 0, 1 };
        b.dstSubresource = (VkImageSubresourceLayers) { VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)l, 0, 1 };
        b.srcOffsets[1] = (VkOffset3D) { SDL_max(w >> (l - 1), 1), SDL_max(h >> (l - 1), 1), 1 };
        b.dstOffsets[1] = (VkOffset3D) { SDL_max(w >> l, 1), SDL_max(h >> l, 1), 1 };
        vkCmdBlitImage(slot->cb, i->image, VK_IMAGE_LAYOUT_GENERAL, i->image, VK_IMAGE_LAYOUT_GENERAL, 1, &b,
            VK_FILTER_LINEAR);
        vkCmdPipelineBarrier(slot->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &m, 0, NULL,
            0, NULL);
    }
    use_read(i);
    done = finish();
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, memory, NULL);
    packs[packCount].sharp = sharp;
    return done ? (unsigned)++packCount : 0;
}

/* second: the stencil (cleared before each use, never kept), the depth (kept), or none. */
static int make_pass(VkRenderPass* out, VkFormat format, VkFormat second)
{
    VkAttachmentDescription a[2] = { { 0 }, { 0 } };
    VkAttachmentReference colour = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference st = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkSubpassDescription s = { 0 };
    VkRenderPassCreateInfo c = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    a[0].format = format;
    a[0].samples = second ? samples : VK_SAMPLE_COUNT_1_BIT;
    a[0].loadOp = second ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[0].initialLayout = a[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    a[1] = a[0];
    a[1].format = second;
    a[1].loadOp = second == DEPTH_FORMAT ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a[1].storeOp = second == DEPTH_FORMAT ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[1].initialLayout = a[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    s.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    s.colorAttachmentCount = 1;
    s.pColorAttachments = &colour;
    s.pDepthStencilAttachment = second ? &st : NULL;
    c.attachmentCount = second ? 2 : 1;
    c.pAttachments = a;
    c.subpassCount = 1;
    c.pSubpasses = &s;
    return TRY(vkCreateRenderPass(device, &c, NULL, out));
}

static int make_framebuffer(VkFramebuffer* out, VkRenderPass pass, const Image* a, const Image* b)
{
    VkImageView views[2] = { a->view, b ? b->view : VK_NULL_HANDLE };
    VkFramebufferCreateInfo c = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    c.renderPass = pass;
    c.attachmentCount = b ? 2 : 1;
    c.pAttachments = views;
    c.width = (uint32_t)(b ? b->w : a->w);
    c.height = (uint32_t)(b ? b->h : a->h);
    c.layers = 1;
    return TRY(vkCreateFramebuffer(device, &c, NULL, out));
}

static int make_module(const uint32_t* code, size_t size, VkShaderModule* out)
{
    VkShaderModuleCreateInfo c = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code };
    return TRY(vkCreateShaderModule(device, &c, NULL, out));
}

static int make_pipeline(int which, VkShaderModule vert, VkShaderModule frag)
{
    static const VkVertexInputBindingDescription binding = { 0, sizeof(PcGpuVert), VK_VERTEX_INPUT_RATE_VERTEX };
    static const VkVertexInputAttributeDescription attributes[] = {
        { 0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(PcGpuVert, x) },
        { 1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(PcGpuVert, u) },
        { 2, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(PcGpuVert, r) },
        { 3, 0, VK_FORMAT_R16G16B16A16_UINT, offsetof(PcGpuVert, page) },
        { 4, 0, VK_FORMAT_R16G16B16A16_UINT, offsetof(PcGpuVert, info) },
        { 5, 0, VK_FORMAT_R16G16B16A16_UINT, offsetof(PcGpuVert, rep) },
        { 6, 0, VK_FORMAT_R32_SFLOAT, offsetof(PcGpuVert, q) },
    };
    static const VkDynamicState dynamic[]
        = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS };
    int room = which >= PIPE_ROOM, triangles = which < PIPE_MASK || room;
    int mode = which < PIPE_MASK ? which / 3 - 1 : room && which < PIPE_DEPTH ? (which - PIPE_ROOM) / 2 - 1 : -1;
    int use = which < PIPE_MASK ? which % 3 : 0;
    VkPipelineShaderStageCreateInfo stages[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vert, "main", NULL },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, frag, "main", NULL },
    };
    VkPipelineVertexInputStateCreateInfo in = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState at = { 0 };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 3, dynamic };
    VkGraphicsPipelineCreateInfo c = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    if (triangles) {
        in.vertexBindingDescriptionCount = 1;
        in.pVertexBindingDescriptions = &binding;
        in.vertexAttributeDescriptionCount = SDL_arraysize(attributes);
        in.pVertexAttributeDescriptions = attributes;
    }
    ia.topology = triangles ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    vp.viewportCount = vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1;
    ms.rasterizationSamples = which == PIPE_PICTURE ? VK_SAMPLE_COUNT_1_BIT : samples;
    if (use != 0 || which == PIPE_MASK) {
        ds.stencilTestEnable = VK_TRUE;
        ds.front.failOp = ds.front.depthFailOp = VK_STENCIL_OP_KEEP;
        ds.front.passOp = which == PIPE_MASK ? VK_STENCIL_OP_REPLACE
            : use == 2                       ? VK_STENCIL_OP_INCREMENT_AND_CLAMP
                                             : VK_STENCIL_OP_KEEP;
        ds.front.compareOp = which == PIPE_MASK ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_EQUAL;
        ds.front.compareMask = ds.front.writeMask = 0xFF;
        ds.front.reference = which == PIPE_MASK ? 1 : 0;
        ds.back = ds.front;
    }
    if (room) {
        ds.depthTestEnable = which == PIPE_DEPTH || (which - PIPE_ROOM) % 2 == 1;
        ds.depthWriteEnable = which == PIPE_DEPTH;
        ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    }
    at.colorWriteMask = which == PIPE_MASK || which == PIPE_DEPTH ? 0 : 15;
    if (mode >= 0) { /* the mask bit (alpha) is the new pixel's */
        int constant = mode == 0 || mode == 3;
        at.blendEnable = VK_TRUE;
        at.srcColorBlendFactor = constant ? VK_BLEND_FACTOR_CONSTANT_COLOR : VK_BLEND_FACTOR_ONE;
        at.dstColorBlendFactor = mode == 0 ? VK_BLEND_FACTOR_CONSTANT_COLOR : VK_BLEND_FACTOR_ONE;
        at.colorBlendOp = mode == 2 ? VK_BLEND_OP_REVERSE_SUBTRACT : VK_BLEND_OP_ADD;
        at.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        at.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        at.alphaBlendOp = VK_BLEND_OP_ADD;
        if (mode == 4) { /* the screen blur, as the GL end's */
            at.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            at.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            at.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        }
    }
    cb.attachmentCount = 1;
    cb.pAttachments = &at;
    c.stageCount = 2;
    c.pStages = stages;
    c.pVertexInputState = &in;
    c.pInputAssemblyState = &ia;
    c.pViewportState = &vp;
    c.pRasterizationState = &rs;
    c.pMultisampleState = &ms;
    c.pDepthStencilState = &ds;
    c.pColorBlendState = &cb;
    c.pDynamicState = &dy;
    c.layout = layout;
    c.renderPass = room ? roomPass : which == PIPE_PICTURE ? picPass : targetPass;
    return TRY(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &c, NULL, &pipes[which]));
}

static int make_pipelines(void)
{
    VkShaderModule m[8] = { 0 };
    int done = make_module(vk_draw_vert, sizeof vk_draw_vert, &m[0]) && make_module(vk_draw_frag, sizeof vk_draw_frag, &m[1])
        && make_module(vk_full_vert, sizeof vk_full_vert, &m[2]) && make_module(vk_mask_frag, sizeof vk_mask_frag, &m[3])
        && make_module(vk_copy_vert, sizeof vk_copy_vert, &m[4]) && make_module(vk_copy_frag, sizeof vk_copy_frag, &m[5])
        && make_module(vk_move_frag, sizeof vk_move_frag, &m[6])
        && make_module(vk_picture_frag, sizeof vk_picture_frag, &m[7]);
    for (int i = 0; done && i < PIPE_MASK; ++i) {
        done = make_pipeline(i, m[0], m[1]);
    }
    done = done && make_pipeline(PIPE_MASK, m[2], m[3]) && make_pipeline(PIPE_COPY, m[4], m[5])
        && make_pipeline(PIPE_MOVE, m[4], m[6]) && make_pipeline(PIPE_PICTURE, m[2], m[7]);
    for (int i = PIPE_ROOM; done && pc_steady_shown && i <= PIPE_DEPTH; ++i) {
        done = make_pipeline(i, m[0], m[1]);
    }
    for (int i = 0; i < 8; ++i) {
        vkDestroyShaderModule(device, m[i], NULL);
    }
    return done;
}

static int make_sampler(VkSampler* out, int linear)
{
    VkSamplerCreateInfo c = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    c.magFilter = c.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    c.mipmapMode = linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    c.addressModeU = c.addressModeV = c.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    c.maxLod = linear ? VK_LOD_CLAMP_NONE : 0;
    return TRY(vkCreateSampler(device, &c, NULL, out));
}

static int make_set_pool(VkDescriptorPool* out, uint32_t count)
{
    VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, count * 4 };
    VkDescriptorPoolCreateInfo c = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, count, 1, &size };
    return TRY(vkCreateDescriptorPool(device, &c, NULL, out));
}

static int make_slot(Slot* s)
{
    VkCommandPoolCreateInfo p = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, family };
    VkCommandBufferAllocateInfo a = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    VkFenceCreateInfo f = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkQueryPoolCreateInfo q = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
    q.queryType = VK_QUERY_TYPE_TIMESTAMP;
    q.queryCount = MARKS;
    if (!TRY(vkCreateCommandPool(device, &p, NULL, &s->pool))
        || (pc_times_on && ((s->part = malloc(MARKS)) == NULL || !TRY(vkCreateQueryPool(device, &q, NULL, &s->times))))) {
        return 0;
    }
    a.commandPool = s->pool;
    a.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    a.commandBufferCount = 1;
    return TRY(vkAllocateCommandBuffers(device, &a, &s->cb)) && TRY(vkCreateFence(device, &f, NULL, &s->fence))
        && make_buffer(SLOT_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, 0, &s->buffer,
            &s->memory, &s->map)
        && make_set_pool(&s->sets, SETS_MAX + 1);
}

void pc_gpu_vk_limits(int* most, int* size, char* name, int nameSize)
{
    VkPhysicalDeviceProperties p;
    VkSampleCountFlags can;
    vkGetPhysicalDeviceProperties(physical, &p);
    can = p.limits.framebufferColorSampleCounts & p.limits.framebufferDepthSampleCounts & p.limits.framebufferStencilSampleCounts;
    *most = can & VK_SAMPLE_COUNT_8_BIT ? 8 : can & VK_SAMPLE_COUNT_4_BIT ? 4 : can & VK_SAMPLE_COUNT_2_BIT ? 2 : 0;
    *size = (int)p.limits.maxImageDimension2D;
    SDL_strlcpy(name, p.deviceName, (size_t)nameSize);
}

/* The first format usable as the stencil, and the sample count. */
static void choose_formats(void)
{
    /* only a stencil if possible: a quarter of the memory, 72 MB instead of 288 at 6x with 4 samples */
    static const VkFormat st[] = { VK_FORMAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT };
    VkPhysicalDeviceProperties p;
    VkSampleCountFlags can;
    vkGetPhysicalDeviceProperties(physical, &p);
    for (size_t i = 0; i < SDL_arraysize(st); ++i) { /* one of the last two always is */
        VkFormatProperties f;
        vkGetPhysicalDeviceFormatProperties(physical, st[i], &f);
        if (f.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            stencilFormat = st[i];
            break;
        }
    }
    colourFormat = exactColours ? VK_FORMAT_A1R5G5B5_UNORM_PACK16 : VK_FORMAT_R8G8B8A8_UNORM;
    can = p.limits.framebufferColorSampleCounts & p.limits.framebufferDepthSampleCounts & p.limits.framebufferStencilSampleCounts;
    samples = VK_SAMPLE_COUNT_1_BIT;
    for (int n = pc_gpu_gl_samples; n > 1; n /= 2) {
        if (can & (VkSampleCountFlags)n) {
            samples = (VkSampleCountFlagBits)n;
            break;
        }
    }
    pc_log("vulkan: %s, %u.%u.%u", p.deviceName, VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion),
        VK_VERSION_PATCH(p.apiVersion));
    if (samples > 1) {
        pc_log("vulkan renderer: anti-aliasing, %d samples", (int)samples);
    }
}

static int vk_init(int s, int exact)
{
    const VkImageUsageFlags copied = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkImageAspectFlags colour = VK_IMAGE_ASPECT_COLOR_BIT;
    VkDescriptorSetLayoutBinding b[4];
    VkDescriptorSetLayoutCreateInfo l = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 4, b };
    VkPushConstantRange push = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(DrawPush) };
    VkPipelineLayoutCreateInfo pl = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &setLayout, 1, &push };
    VkDescriptorSet sets[3];
    VkDescriptorSetLayout layouts[3];
    VkDescriptorSetAllocateInfo a = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, 3, layouts };
    int w = PC_VRAM_W * s, h = PC_VRAM_H * s;
    scale = s;
    exactColours = exact;
    packs = calloc(PACK_MAX, sizeof *packs);
    if (packs == NULL) {
        return 0;
    }
    choose_formats();
    for (uint32_t i = 0; i < 4; ++i) {
        b[i] = (VkDescriptorSetLayoutBinding) { i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    }
    if (pc_steady_shown
        && (!make_image(&depth, DEPTH_FORMAT, ROOM_W * s, ROOM_H * s, 1, samples, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                VK_IMAGE_ASPECT_DEPTH_BIT)
            || !make_pass(&roomPass, colourFormat, DEPTH_FORMAT))) {
        return 0;
    }
    if (!make_image(&vram, VK_FORMAT_R16_UINT, PC_VRAM_W, PC_VRAM_H, 1, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, colour)
        || !make_image(&target, colourFormat, w, h, 1, samples,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | copied, colour)
        || !make_image(&stencil, stencilFormat, w, h, 1, samples, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
            stencilFormat == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT
                                               : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
        || !make_image(&tmp, colourFormat, w, h, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_SAMPLED_BIT | copied, colour)
        || !make_image(&kept, colourFormat, w, h, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_SAMPLED_BIT | copied, colour)
        || !make_image(&none, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, colour)
        || !make_pass(&targetPass, colourFormat, stencilFormat)
        || !make_pass(&picPass, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_UNDEFINED)
        || !make_framebuffer(&targetFb, targetPass, &target, &stencil)
        || (pc_steady_shown && !make_framebuffer(&roomFb, roomPass, &target, &depth)) || !make_sampler(&nearest, 0)
        || !make_sampler(&smooth, 1)
        || !TRY(vkCreateDescriptorSetLayout(device, &l, NULL, &setLayout))
        || !TRY(vkCreatePipelineLayout(device, &pl, NULL, &layout)) || !make_pipelines() || !make_set_pool(&ownSets, 3)) {
        return 0;
    }
    a.descriptorPool = ownSets;
    layouts[0] = layouts[1] = layouts[2] = setLayout;
    if (!TRY(vkAllocateDescriptorSets(device, &a, sets))) {
        return 0;
    }
    keptSet = sets[0];
    tmpSet = sets[1];
    targetSet = sets[2];
    write_set(keptSet, &kept, &none, nearest, &none);
    write_set(tmpSet, &tmp, &none, nearest, &none);
    write_set(targetSet, samples == VK_SAMPLE_COUNT_1_BIT ? &target : &tmp, &none, nearest, &none);
    for (int i = 0; i < SLOTS; ++i) {
        if (!make_slot(&slots[i])) {
            return 0;
        }
    }
    if (!record(0)) {
        return 0;
    }
    use_read(&none);
    vk_fill(0, 0, PC_VRAM_W, PC_VRAM_H, 0, 0, 0);
    return !failed;
}

int pc_gpu_vk_device(SDL_Renderer* renderer)
{
    SDL_PropertiesID p = SDL_GetRendererProperties(renderer);
    VkInstance instance = SDL_GetPointerProperty(p, SDL_PROP_RENDERER_VULKAN_INSTANCE_POINTER, NULL);
    PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
    physical = SDL_GetPointerProperty(p, SDL_PROP_RENDERER_VULKAN_PHYSICAL_DEVICE_POINTER, NULL);
    device = SDL_GetPointerProperty(p, SDL_PROP_RENDERER_VULKAN_DEVICE_POINTER, NULL);
    family = (uint32_t)SDL_GetNumberProperty(p, SDL_PROP_RENDERER_VULKAN_GRAPHICS_QUEUE_FAMILY_INDEX_NUMBER, 0);
    if (instance == NULL || physical == NULL || device == NULL || get == NULL) {
        return 0;
    }
#define LOAD(n)                                                                                                       \
    vk##n = (PFN_vk##n)get(instance, "vk" #n);                                                                        \
    if (vk##n == NULL) {                                                                                              \
        return 0;                                                                                                     \
    }
    INSTANCE_FUNCTIONS(LOAD)
#undef LOAD
#define LOAD(n)                                                                                                       \
    vk##n = (PFN_vk##n)vkGetDeviceProcAddr(device, "vk" #n);                                                          \
    if (vk##n == NULL) {                                                                                              \
        return 0;                                                                                                     \
    }
    DEVICE_FUNCTIONS(LOAD)
#undef LOAD
    vkGetDeviceQueue(device, family, 0, &queue);
    sdl = renderer;
    return 1;
}

/* A picture and its SDL texture, w x h. */
static int make_picture(int which, int w, int h)
{
    SDL_PropertiesID p;
    if (picTextures[which] != NULL && pics[which].w == w && pics[which].h == h) {
        return 1;
    }
    if (!finish()) {
        return 0;
    }
    SDL_DestroyTexture(picTextures[which]); /* waits for its last use */
    vkDestroyFramebuffer(device, picFbs[which], NULL);
    destroy_image(&pics[which]);
    picFbs[which] = VK_NULL_HANDLE;
    picTextures[which] = NULL;
    if (!make_image(&pics[which], VK_FORMAT_B8G8R8A8_UNORM, w, h, 1, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
        || !make_framebuffer(&picFbs[which], picPass, &pics[which], NULL)) {
        return 0;
    }
    p = SDL_CreateProperties();
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_BGRA32);
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STATIC);
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, w);
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, h);
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_VULKAN_TEXTURE_NUMBER, (Sint64)pics[which].image);
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_VULKAN_LAYOUT_NUMBER, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    picTextures[which] = SDL_CreateTextureWithProperties(sdl, p);
    SDL_DestroyProperties(p);
    if (picTextures[which] == NULL) {
        pc_log("vulkan: no texture for the picture: %s", SDL_GetError());
        failed = 1;
        return 0;
    }
    SDL_SetTextureBlendMode(picTextures[which], SDL_BLENDMODE_NONE);
    return 1;
}

SDL_Texture* pc_gpu_vk_picture(int x, int y, int w, int h, int outW, int outH, int which)
{
    int k = 1;
    VkRenderPassBeginInfo b = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    /* Whole averaged blocks, at least as many as the window's pixels. */
    while (k < scale && scale % (k * 2) == 0 && w / (k * 2) >= outW && h / (k * 2) >= outH) {
        k *= 2;
    }
    if (make_picture(which, w / k, h / k) && record(0)) {
        CopyPush p = { { 0, 0, 0, 0 }, { x, y }, k, 0 };
        VkViewport v = { 0, 0, (float)pics[which].w, (float)pics[which].h, 0, 1 };
        VkRect2D all = { { 0, 0 }, { (uint32_t)pics[which].w, (uint32_t)pics[which].h } };
        end_pass();
        if (samples != VK_SAMPLE_COUNT_1_BIT) {
            from_target(&tmp, cut(x, y, w, h));
            use_read(&tmp);
        } else {
            use_read(&target);
        }
        use(&pics[which], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        b.renderPass = picPass;
        b.framebuffer = picFbs[which];
        b.renderArea = all;
        vkCmdBeginRenderPass(slot->cb, &b, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdSetViewport(slot->cb, 0, 1, &v);
        vkCmdSetScissor(slot->cb, 0, 1, &all);
        vkCmdBindPipeline(slot->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[PIPE_PICTURE]);
        vkCmdBindDescriptorSets(slot->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &targetSet, 0, NULL);
        vkCmdPushConstants(slot->cb, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
        vkCmdDraw(slot->cb, 4, 1, 0, 0);
        vkCmdEndRenderPass(slot->cb);
        mark(PC_TIME_PICTURE);
        use_read(&pics[which]);
        submit();
    }
    if (failed) {
        pc_gpu_gl_on = 0;
        return NULL;
    }
    return picTextures[which];
}

void pc_gpu_vk_close(void)
{
    if (sdl == NULL) {
        return;
    }
    submit();
    vkDeviceWaitIdle(device);
    for (int i = 0; i < 2; ++i) {
        SDL_DestroyTexture(picTextures[i]);
        picTextures[i] = NULL;
    }
    pc_gpu_gl_on = 0;
    for (int i = 0; i < SLOTS; ++i) {
        vkDestroyQueryPool(device, slots[i].times, NULL);
        free(slots[i].part);
        vkDestroyCommandPool(device, slots[i].pool, NULL);
        vkDestroyFence(device, slots[i].fence, NULL);
        vkDestroyBuffer(device, slots[i].buffer, NULL);
        vkFreeMemory(device, slots[i].memory, NULL);
        vkDestroyDescriptorPool(device, slots[i].sets, NULL);
    }
    for (int i = 0; i < packCount; ++i) {
        destroy_image(&packs[i].image);
    }
    free(packs);
    packs = NULL;
    packCount = 0;
    for (int i = 0; i < PIPES; ++i) {
        vkDestroyPipeline(device, pipes[i], NULL);
    }
    vkDestroyDescriptorPool(device, ownSets, NULL);
    vkDestroyPipelineLayout(device, layout, NULL);
    vkDestroyDescriptorSetLayout(device, setLayout, NULL);
    vkDestroySampler(device, nearest, NULL);
    vkDestroySampler(device, smooth, NULL);
    vkDestroyFramebuffer(device, targetFb, NULL);
    vkDestroyFramebuffer(device, picFbs[0], NULL);
    vkDestroyFramebuffer(device, picFbs[1], NULL);
    vkDestroyRenderPass(device, targetPass, NULL);
    vkDestroyRenderPass(device, picPass, NULL);
    destroy_image(&vram);
    destroy_image(&target);
    destroy_image(&stencil);
    destroy_image(&depth);
    vkDestroyFramebuffer(device, roomFb, NULL);
    vkDestroyRenderPass(device, roomPass, NULL);
    roomFb = VK_NULL_HANDLE;
    roomPass = VK_NULL_HANDLE;
    destroy_image(&tmp);
    destroy_image(&kept);
    destroy_image(&pics[0]);
    destroy_image(&pics[1]);
    destroy_image(&stash);
    destroy_image(&none);
    sdl = NULL;
}

const PcGpuBackend pc_gpu_backend_vk = { "vulkan", vk_init, vk_upload, vk_copy, vk_draw, vk_fill, vk_keep, vk_move,
    vk_texture, vk_stash, vk_read };

#else /* built without the Vulkan headers */

int pc_gpu_vk_device(SDL_Renderer* renderer)
{
    (void)renderer;
    pc_log("vulkan: this build has no Vulkan renderer");
    return 0;
}
SDL_Texture* pc_gpu_vk_picture(int x, int y, int w, int h, int outW, int outH, int which)
{
    (void)x, (void)y, (void)w, (void)h, (void)outW, (void)outH;
    return NULL;
}
void pc_gpu_vk_close(void) { }
const PcGpuBackend pc_gpu_backend_vk = { .name = "vulkan" };
#endif
