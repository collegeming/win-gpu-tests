// Compare render-pass and dynamic rendering with the same BGRA8 triangle,
// image barriers and explicit 4x resolve. Run with the absolute path of an ICD library.
// Exit codes are 0 for all cases passing, 2 for a pixel mismatch, 3 for a probe
// or Vulkan error, and 4 for unsupported cases with no failures.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <vector>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include "msaa_rendering_vert_spirv.h"
#include "msaa_rendering_frag_spirv.h"

static constexpr uint32_t W = 64, H = 64;
static constexpr VkDeviceSize readback_size = W * H * 4;
static constexpr VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
static constexpr VkImageUsageFlags color_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
static constexpr VkImageUsageFlags resolve_usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
static constexpr VkImageSubresourceRange color_range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
static constexpr VkImageSubresourceLayers color_layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
static constexpr VkExtent3D extent{W, H, 1};
static constexpr VkRect2D render_area{{0, 0}, {W, H}};

struct Context {
#ifdef _WIN32
    HMODULE module = nullptr;
#else
    void *module = nullptr;
#endif
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    PFN_vkDestroyInstance destroy_instance = nullptr;
    PFN_vkDestroyDevice destroy_device = nullptr;
    PFN_vkDestroyCommandPool destroy_pool = nullptr;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    PFN_vkCmdBeginRendering begin_rendering = nullptr;
    PFN_vkCmdEndRendering end_rendering = nullptr;
    bool pending = false;

    ~Context() {
        // A bounded fence wait can fail while commands still reference the objects.
        // In that case leave the ICD and objects to process teardown.
        if (pending || (dev && !destroy_device) || (instance && !destroy_instance)) return;
        if (pool) destroy_pool(dev, pool, nullptr);
        if (dev) destroy_device(dev, nullptr);
        if (instance) destroy_instance(instance, nullptr);
        if (module) {
#ifdef _WIN32
            FreeLibrary(module);
#else
            dlclose(module);
#endif
        }
    }
};

struct Case {
    const char *label;
    bool dynamic;
    VkSampleCountFlagBits samples;
    bool draw;
};

enum class Result { pass, fail, skip, error, stop };

static const char *result_name(Result result) {
    switch (result) {
    case Result::pass: return "PASS";
    case Result::fail: return "FAIL";
    case Result::skip: return "SKIP";
    default: return "ERROR";
    }
}

static Result report(const Case &c, Result result, const char *reason) {
    std::printf("MODE=vk-msaa-rendering ITEM=%s rendering=%s samples=%u draw=%d resolve=%s "
                "RESULT=%s reason=%s\n", c.label, c.dynamic ? "dynamic" : "renderpass",
                (unsigned)c.samples, c.draw ? 1 : 0,
                c.samples == VK_SAMPLE_COUNT_4_BIT ? "cmd" : "none", result_name(result), reason);
    return result;
}

static int setup_result(Result result, const char *reason) {
    std::printf("MODE=vk-msaa-rendering stage=setup RESULT=%s reason=%s\n",
                result_name(result), reason);
    return result == Result::skip ? 4 : 3;
}

static bool ok(const char *stage, VkResult result) {
    if (result == VK_SUCCESS) return true;
    const char *name = "VK_RESULT_OTHER";
    switch (result) {
    case VK_TIMEOUT: name = "VK_TIMEOUT"; break;
    case VK_INCOMPLETE: name = "VK_INCOMPLETE"; break;
    case VK_ERROR_OUT_OF_HOST_MEMORY: name = "VK_ERROR_OUT_OF_HOST_MEMORY"; break;
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: name = "VK_ERROR_OUT_OF_DEVICE_MEMORY"; break;
    case VK_ERROR_INITIALIZATION_FAILED: name = "VK_ERROR_INITIALIZATION_FAILED"; break;
    case VK_ERROR_DEVICE_LOST: name = "VK_ERROR_DEVICE_LOST"; break;
    case VK_ERROR_EXTENSION_NOT_PRESENT: name = "VK_ERROR_EXTENSION_NOT_PRESENT"; break;
    case VK_ERROR_FEATURE_NOT_PRESENT: name = "VK_ERROR_FEATURE_NOT_PRESENT"; break;
    case VK_ERROR_INCOMPATIBLE_DRIVER: name = "VK_ERROR_INCOMPATIBLE_DRIVER"; break;
    default: break;
    }
    std::printf("  stage=%s vk_result=%d (%s)\n", stage, (int)result, name);
    return false;
}

template <typename T, typename Query>
static bool enumerate(const char *stage, std::vector<T> &items, Query query) {
    uint32_t count = 0;
    if (!ok(stage, query(&count, nullptr))) return false;
    if (count == 0) return true;
    items.resize(count);
    if (!ok(stage, query(&count, items.data()))) return false;
    items.resize(count);
    return true;
}

static bool has_extension(const std::vector<VkExtensionProperties> &extensions, const char *name) {
    for (const auto &ext : extensions)
        if (std::strcmp(ext.extensionName, name) == 0) return true;
    return false;
}

static bool sample_counts(PFN_vkGetPhysicalDeviceImageFormatProperties query, VkPhysicalDevice pd,
                          VkImageUsageFlags usage, VkSampleCountFlags &samples) {
    VkImageFormatProperties props{};
    const VkResult result = query(pd, format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                                  usage, 0, &props);
    if (result == VK_ERROR_FORMAT_NOT_SUPPORTED) return true;
    if (!ok("vkGetPhysicalDeviceImageFormatProperties", result)) return false;
    if (props.maxExtent.width >= W && props.maxExtent.height >= H)
        samples = props.sampleCounts;
    return true;
}

static uint32_t memory_type(const VkPhysicalDeviceMemoryProperties &props, uint32_t bits,
                            VkMemoryPropertyFlags flags) {
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags)
            return i;
    return UINT32_MAX;
}

static void image_barrier(PFN_vkCmdPipelineBarrier barrier, VkCommandBuffer cmd, VkImage image,
                          VkImageLayout old_layout, VkImageLayout new_layout,
                          VkPipelineStageFlags src_stage, VkAccessFlags src_access,
                          VkPipelineStageFlags dst_stage, VkAccessFlags dst_access) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = old_layout;
    b.newLayout = new_layout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = color_range;
    barrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

static bool check_pixels(const unsigned char *pixels, bool draw) {
    constexpr unsigned char magenta[] = {255, 0, 255, 255};
    constexpr unsigned char green[] = {0, 255, 0, 255};
    unsigned checked[2]{}, bad[2]{};
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            // msaa_diag.vert covers x+y < 64. Exclude the diagonal strip where
            // per-sample coverage can vary. Clear-only checks the entire image.
            if (draw && x + y >= W - 2 && x + y <= W + 1) continue;
            const bool inside = draw && x + y < W - 2;
            const auto *expected = inside ? green : magenta;
            const auto *actual = pixels + (y * W + x) * 4;
            ++checked[inside];
            if (std::memcmp(actual, expected, 4) != 0) {
                if (bad[inside]++ == 0)
                    std::printf("  pixel=(%u,%u) expected=%s bgra=%u,%u,%u,%u\n",
                                x, y, inside ? "green" : "magenta", (unsigned)actual[0],
                                (unsigned)actual[1], (unsigned)actual[2], (unsigned)actual[3]);
            }
        }
    }
    std::printf("  background_bad=%u/%u interior_bad=%u/%u\n",
                bad[0], checked[0], bad[1], checked[1]);
    return bad[0] == 0 && bad[1] == 0;
}

static Result run_case(Context &ctx, const Case &c, VkQueue queue,
                       const VkPhysicalDeviceMemoryProperties &memory) {
    const VkDevice dev = ctx.dev;
#define D(name) const auto name = reinterpret_cast<PFN_##name>(ctx.gdpa(dev, #name)); \
    if (!name) { std::printf("  missing_entrypoint=%s\n", #name); \
                 return report(c, Result::error, "device_entrypoint_missing"); }
    D(vkCreateImage); D(vkDestroyImage); D(vkGetImageMemoryRequirements);
    D(vkAllocateMemory); D(vkFreeMemory); D(vkBindImageMemory);
    D(vkCreateImageView); D(vkDestroyImageView);
    D(vkCreateRenderPass); D(vkDestroyRenderPass); D(vkCreateFramebuffer); D(vkDestroyFramebuffer);
    D(vkCreateShaderModule); D(vkDestroyShaderModule); D(vkCreatePipelineLayout); D(vkDestroyPipelineLayout);
    D(vkCreateGraphicsPipelines); D(vkDestroyPipeline);
    D(vkAllocateCommandBuffers); D(vkFreeCommandBuffers); D(vkBeginCommandBuffer); D(vkEndCommandBuffer);
    D(vkCmdBeginRenderPass); D(vkCmdEndRenderPass); D(vkCmdBindPipeline); D(vkCmdDraw);
    D(vkCmdResolveImage); D(vkCmdCopyImageToBuffer); D(vkCmdPipelineBarrier);
    D(vkQueueSubmit); D(vkCreateFence); D(vkDestroyFence); D(vkWaitForFences);
    D(vkCreateBuffer); D(vkDestroyBuffer); D(vkGetBufferMemoryRequirements); D(vkBindBufferMemory);
    D(vkMapMemory); D(vkFlushMappedMemoryRanges); D(vkInvalidateMappedMemoryRanges); D(vkUnmapMemory);
#undef D

    const bool msaa = c.samples == VK_SAMPLE_COUNT_4_BIT;
    VkImage color = VK_NULL_HANDLE, resolve = VK_NULL_HANDLE;
    VkDeviceMemory color_mem = VK_NULL_HANDLE, resolve_mem = VK_NULL_HANDLE, buf_mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkRenderPass rp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    void *mapped = nullptr;
    Result result = Result::error;
    const char *reason = "vulkan_error";
    auto check = [&](const char *stage, VkResult vkr) {
        if (vkr == VK_ERROR_DEVICE_LOST) {
            result = Result::stop;
            reason = "device_lost";
        }
        return ok(stage, vkr);
    };

    auto make_image = [&](const char *label, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
                          VkImage &image, VkDeviceMemory &mem) {
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = format;
        ci.extent = extent;
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = samples;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = usage;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!check(label, vkCreateImage(dev, &ci, nullptr, &image))) return false;
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(dev, image, &req);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = memory_type(memory, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (alloc.memoryTypeIndex == UINT32_MAX)
            alloc.memoryTypeIndex = memory_type(memory, req.memoryTypeBits, 0);
        if (alloc.memoryTypeIndex == UINT32_MAX) {
            reason = "image_memory_type_missing";
            return false;
        }
        return check("vkAllocateMemory(image)", vkAllocateMemory(dev, &alloc, nullptr, &mem)) &&
               check("vkBindImageMemory", vkBindImageMemory(dev, image, mem, 0));
    };

    std::printf("  case=%s stage=begin\n", c.label);
    do {
        if (!make_image("create_color_image", c.samples, color_usage, color, color_mem)) break;
        if (msaa && !make_image("create_resolve_image", VK_SAMPLE_COUNT_1_BIT, resolve_usage,
                                resolve, resolve_mem)) break;
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = color;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = format;
        vci.subresourceRange = color_range;
        if (!check("vkCreateImageView", vkCreateImageView(dev, &vci, nullptr, &view))) break;

        if (!c.dynamic) {
            // Explicit barriers outside the pass perform both layout transitions.
            VkAttachmentDescription att{};
            att.format = format;
            att.samples = c.samples;
            att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            VkAttachmentReference color_ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            VkSubpassDescription sub{};
            sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            sub.colorAttachmentCount = 1;
            sub.pColorAttachments = &color_ref;
            VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
            rpci.attachmentCount = 1;
            rpci.pAttachments = &att;
            rpci.subpassCount = 1;
            rpci.pSubpasses = &sub;
            if (!check("vkCreateRenderPass", vkCreateRenderPass(dev, &rpci, nullptr, &rp))) break;
            VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            fci.renderPass = rp;
            fci.attachmentCount = 1;
            fci.pAttachments = &view;
            fci.width = W;
            fci.height = H;
            fci.layers = 1;
            if (!check("vkCreateFramebuffer", vkCreateFramebuffer(dev, &fci, nullptr, &fb))) break;
        }

        if (c.draw) {
            VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smci.codeSize = sizeof(msaa_rendering_vert_spirv);
            smci.pCode = msaa_rendering_vert_spirv;
            if (!check("create_vertex_shader", vkCreateShaderModule(dev, &smci, nullptr, &vs))) break;
            smci.codeSize = sizeof(msaa_rendering_frag_spirv);
            smci.pCode = msaa_rendering_frag_spirv;
            if (!check("create_fragment_shader", vkCreateShaderModule(dev, &smci, nullptr, &fs))) break;
            VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            if (!check("vkCreatePipelineLayout", vkCreatePipelineLayout(dev, &plci, nullptr, &layout))) break;

            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vs;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = fs;
            stages[0].pName = stages[1].pName = "main";
            VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkViewport viewport{0.0f, 0.0f, (float)W, (float)H, 0.0f, 1.0f};
            VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            vp.viewportCount = vp.scissorCount = 1;
            vp.pViewports = &viewport;
            vp.pScissors = &render_area;
            VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.cullMode = VK_CULL_MODE_NONE;
            rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            rs.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = c.samples;
            VkPipelineColorBlendAttachmentState color_blend{};
            color_blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            blend.attachmentCount = 1;
            blend.pAttachments = &color_blend;

            VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
            rendering.colorAttachmentCount = 1;
            rendering.pColorAttachmentFormats = &format;
            VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            gp.pNext = c.dynamic ? &rendering : nullptr;
            gp.stageCount = 2;
            gp.pStages = stages;
            gp.pVertexInputState = &vi;
            gp.pInputAssemblyState = &ia;
            gp.pViewportState = &vp;
            gp.pRasterizationState = &rs;
            gp.pMultisampleState = &ms;
            gp.pColorBlendState = &blend;
            gp.layout = layout;
            gp.renderPass = c.dynamic ? VK_NULL_HANDLE : rp;
            if (!check("vkCreateGraphicsPipelines", vkCreateGraphicsPipelines(
                       dev, VK_NULL_HANDLE, 1, &gp, nullptr, &pipeline))) break;
        }

        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = readback_size;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (!check("vkCreateBuffer", vkCreateBuffer(dev, &bci, nullptr, &buf))) break;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(dev, buf, &req);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = memory_type(memory, req.memoryTypeBits,
                                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        const bool coherent = alloc.memoryTypeIndex != UINT32_MAX;
        if (!coherent)
            alloc.memoryTypeIndex = memory_type(memory, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        if (alloc.memoryTypeIndex == UINT32_MAX) {
            reason = "readback_memory_type_missing";
            break;
        }
        if (!check("vkAllocateMemory(buffer)", vkAllocateMemory(dev, &alloc, nullptr, &buf_mem))) break;
        if (!check("vkBindBufferMemory", vkBindBufferMemory(dev, buf, buf_mem, 0))) break;
        if (!check("vkMapMemory", vkMapMemory(dev, buf_mem, 0, VK_WHOLE_SIZE, 0, &mapped))) {
            mapped = nullptr;
            break;
        }
        // Initialize the readback so skipped copies cannot pass using stale pixels.
        std::memset(mapped, 0xcd, readback_size);
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = buf_mem;
        range.size = VK_WHOLE_SIZE;
        if (!coherent && !check("vkFlushMappedMemoryRanges", vkFlushMappedMemoryRanges(dev, 1, &range))) break;

        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = ctx.pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (!check("vkAllocateCommandBuffers", vkAllocateCommandBuffers(dev, &cbai, &cmd))) break;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (!check("vkBeginCommandBuffer", vkBeginCommandBuffer(cmd, &bi))) break;

        image_barrier(vkCmdPipelineBarrier, cmd, color, VK_IMAGE_LAYOUT_UNDEFINED,
                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        VkClearValue clear{};
        clear.color.float32[0] = clear.color.float32[2] = clear.color.float32[3] = 1.0f;
        if (c.dynamic) {
            VkRenderingAttachmentInfo att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            att.imageView = view;
            att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            att.resolveMode = VK_RESOLVE_MODE_NONE;
            att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            att.clearValue = clear;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = render_area;
            ri.layerCount = 1;
            ri.colorAttachmentCount = 1;
            ri.pColorAttachments = &att;
            ctx.begin_rendering(cmd, &ri);
        } else {
            VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rbi.renderPass = rp;
            rbi.framebuffer = fb;
            rbi.renderArea = render_area;
            rbi.clearValueCount = 1;
            rbi.pClearValues = &clear;
            vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        }
        if (c.draw) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            vkCmdDraw(cmd, 3, 1, 0, 0);
        }
        if (c.dynamic) ctx.end_rendering(cmd);
        else vkCmdEndRenderPass(cmd);

        image_barrier(vkCmdPipelineBarrier, cmd, color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        if (msaa) {
            image_barrier(vkCmdPipelineBarrier, cmd, resolve, VK_IMAGE_LAYOUT_UNDEFINED,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkImageResolve region{};
            region.srcSubresource = region.dstSubresource = color_layers;
            region.extent = extent;
            vkCmdResolveImage(cmd, color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              resolve, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            image_barrier(vkCmdPipelineBarrier, cmd, resolve, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        }
        VkBufferImageCopy copy{};
        copy.imageSubresource = color_layers;
        copy.imageExtent = extent;
        vkCmdCopyImageToBuffer(cmd, msaa ? resolve : color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);
        VkMemoryBarrier readback{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        readback.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        readback.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &readback, 0, nullptr, 0, nullptr);
        if (!check("vkEndCommandBuffer", vkEndCommandBuffer(cmd))) break;

        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (!check("vkCreateFence", vkCreateFence(dev, &fci, nullptr, &fence))) break;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        const VkResult submitted = vkQueueSubmit(queue, 1, &si, fence);
        check("vkQueueSubmit", submitted);
        if (submitted != VK_SUCCESS && submitted != VK_ERROR_DEVICE_LOST) break;
        // DEVICE_LOST from submit can also leave the command buffer pending.
        ctx.pending = true;
        const VkResult waited = vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull);
        ctx.pending = waited != VK_SUCCESS && waited != VK_ERROR_DEVICE_LOST;
        check("vkWaitForFences", waited);
        if (ctx.pending) {
            result = Result::stop;
            reason = "submission_completion_unconfirmed";
        }
        if (submitted != VK_SUCCESS || waited != VK_SUCCESS) break;

        if (!coherent && !check("vkInvalidateMappedMemoryRanges", vkInvalidateMappedMemoryRanges(dev, 1, &range)))
            break;
        const bool pixels_ok = check_pixels(static_cast<const unsigned char *>(mapped), c.draw);
        result = pixels_ok ? Result::pass : Result::fail;
        reason = pixels_ok ? "pixels_match" : "pixel_mismatch";
    } while (false);

    if (!ctx.pending) {
        if (mapped) vkUnmapMemory(dev, buf_mem);
        if (cmd) vkFreeCommandBuffers(dev, ctx.pool, 1, &cmd);
        if (fence) vkDestroyFence(dev, fence, nullptr);
        if (buf) vkDestroyBuffer(dev, buf, nullptr);
        if (buf_mem) vkFreeMemory(dev, buf_mem, nullptr);
        if (pipeline) vkDestroyPipeline(dev, pipeline, nullptr);
        if (layout) vkDestroyPipelineLayout(dev, layout, nullptr);
        if (vs) vkDestroyShaderModule(dev, vs, nullptr);
        if (fs) vkDestroyShaderModule(dev, fs, nullptr);
        if (fb) vkDestroyFramebuffer(dev, fb, nullptr);
        if (rp) vkDestroyRenderPass(dev, rp, nullptr);
        if (view) vkDestroyImageView(dev, view, nullptr);
        if (color) vkDestroyImage(dev, color, nullptr);
        if (resolve) vkDestroyImage(dev, resolve, nullptr);
        if (color_mem) vkFreeMemory(dev, color_mem, nullptr);
        if (resolve_mem) vkFreeMemory(dev, resolve_mem, nullptr);
    }
    return report(c, result, reason);
}

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
#else
int main(int argc, char **argv) {
#endif
    setvbuf(stdout, nullptr, _IONBF, 0);
    Context ctx;
#ifdef _WIN32
    if (argc != 2 || std::wcslen(argv[1]) < 3 ||
        !((argv[1][1] == L':' && (argv[1][2] == L'\\' || argv[1][2] == L'/')) ||
          (argv[1][0] == L'\\' && argv[1][1] == L'\\'))) {
        std::fputs("Usage: vk_msaa_rendering_arm64.exe <absolute ICD DLL path>\n", stderr);
        return setup_result(Result::error, "explicit_icd_path_required");
    }

    ctx.module = LoadLibraryExW(argv[1], nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ctx.module) {
        std::printf("  stage=LoadLibraryExW win32_error=%lu\n", GetLastError());
        return setup_result(Result::error, "icd_load_failed");
    }
    std::printf("probe=vk-msaa-rendering icd_path=%ls\n", argv[1]);
#else
    if (argc != 2 || argv[1][0] != '/') {
        std::fputs("Usage: vk_msaa_rendering <absolute ICD .so path>\n", stderr);
        return setup_result(Result::error, "explicit_icd_path_required");
    }

    ctx.module = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!ctx.module) {
        const char *error = dlerror();
        std::printf("  stage=dlopen dlerror=%s\n", error ? error : "unknown");
        return setup_result(Result::error, "icd_load_failed");
    }
    std::printf("probe=vk-msaa-rendering icd_path=%s\n", argv[1]);
#endif

    const auto icd_symbol = [&ctx](const char *name) {
#ifdef _WIN32
        return GetProcAddress(ctx.module, name);
#else
        return dlsym(ctx.module, name);
#endif
    };
    const auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(icd_symbol("vk_icdGetInstanceProcAddr"));
    if (!gipa) return setup_result(Result::error, "vk_icdGetInstanceProcAddr_missing");

    using Negotiate = VkResult (VKAPI_PTR *)(uint32_t *);
    constexpr char negotiate_name[] = "vk_icdNegotiateLoaderICDInterfaceVersion";
    auto negotiate = reinterpret_cast<Negotiate>(icd_symbol(negotiate_name));
    if (!negotiate) negotiate = reinterpret_cast<Negotiate>(gipa(VK_NULL_HANDLE, negotiate_name));
    uint32_t icd_interface = 7;
    if (!negotiate) icd_interface = 1;
    else if (!ok(negotiate_name, negotiate(&icd_interface)))
        return setup_result(Result::error, "icd_negotiation_failed");

#define I(name) const auto name = reinterpret_cast<PFN_##name>(gipa(ctx.instance, #name)); \
    if (!name) { std::printf("  missing_entrypoint=%s\n", #name); \
                 return setup_result(Result::error, "instance_entrypoint_missing"); }
    I(vkCreateInstance); I(vkEnumerateInstanceExtensionProperties);
    const auto enum_version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
    uint32_t instance_api = VK_API_VERSION_1_0;
    if (icd_interface >= 5 && enum_version && !ok("vkEnumerateInstanceVersion", enum_version(&instance_api)))
        return setup_result(Result::error, "instance_version_query_failed");
    if (instance_api > VK_API_VERSION_1_3) instance_api = VK_API_VERSION_1_3;

    std::vector<VkExtensionProperties> instance_exts;
    if (!enumerate("vkEnumerateInstanceExtensionProperties", instance_exts,
                   [&](uint32_t *count, VkExtensionProperties *out) {
                       return vkEnumerateInstanceExtensionProperties(nullptr, count, out);
                   })) return setup_result(Result::error, "instance_extensions_query_failed");
    const char *properties2 = VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
    const bool use_properties2_ext = has_extension(instance_exts, properties2);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "vk-msaa-rendering";
    app.apiVersion = instance_api;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    if (use_properties2_ext) {
        ici.enabledExtensionCount = 1;
        ici.ppEnabledExtensionNames = &properties2;
    }
    if (!ok("vkCreateInstance", vkCreateInstance(&ici, nullptr, &ctx.instance)))
        return setup_result(Result::error, "instance_creation_failed");
    ctx.destroy_instance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(ctx.instance, "vkDestroyInstance"));
    if (!ctx.destroy_instance) return setup_result(Result::error, "vkDestroyInstance_missing");
    I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties);
    I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkGetPhysicalDeviceMemoryProperties);
    I(vkGetPhysicalDeviceImageFormatProperties); I(vkEnumerateDeviceExtensionProperties);
    I(vkCreateDevice); I(vkGetDeviceProcAddr);
#undef I
    ctx.gdpa = vkGetDeviceProcAddr;

    std::vector<VkPhysicalDevice> physical_devices;
    if (!enumerate("vkEnumeratePhysicalDevices", physical_devices, [&](uint32_t *count, VkPhysicalDevice *out) {
            return vkEnumeratePhysicalDevices(ctx.instance, count, out);
        })) return setup_result(Result::error, "physical_devices_query_failed");
    if (physical_devices.empty()) return setup_result(Result::skip, "no_physical_device");
    const VkPhysicalDevice pd = physical_devices[0];
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(pd, &props);
    const uint32_t api = props.apiVersion < instance_api ? props.apiVersion : instance_api;
    std::printf("device_index=0 device=%s vendor=0x%x device_id=0x%x driver=0x%x "
                "instance_api=%u.%u physical_api=%u.%u.%u icd_interface=%u\n",
                props.deviceName, props.vendorID, props.deviceID, props.driverVersion,
                VK_API_VERSION_MAJOR(instance_api), VK_API_VERSION_MINOR(instance_api),
                VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
                VK_API_VERSION_PATCH(props.apiVersion), icd_interface);

    uint32_t qcount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcount, nullptr);
    std::vector<VkQueueFamilyProperties> families(qcount);
    if (qcount) vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcount, families.data());
    uint32_t qf = 0;
    for (; qf < qcount; ++qf)
        if (families[qf].queueCount && (families[qf].queueFlags & VK_QUEUE_GRAPHICS_BIT)) break;
    if (qf == qcount) return setup_result(Result::skip, "no_graphics_queue");

    VkSampleCountFlags color_samples = 0, resolve_samples = 0;
    if (!sample_counts(vkGetPhysicalDeviceImageFormatProperties, pd, color_usage, color_samples) ||
        !sample_counts(vkGetPhysicalDeviceImageFormatProperties, pd, resolve_usage, resolve_samples))
        return setup_result(Result::error, "image_format_query_failed");
    color_samples &= props.limits.framebufferColorSampleCounts;
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(pd, &memory);

    const bool core = api >= VK_API_VERSION_1_3;
    const char *device_exts[] = {
        VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME, VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME,
        VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME, VK_KHR_MULTIVIEW_EXTENSION_NAME,
        VK_KHR_MAINTENANCE_2_EXTENSION_NAME,
    };
    uint32_t device_ext_count = 0;
    const char *dynamic_reason = nullptr;
    Result dynamic_unavailable = Result::skip;
    if (!core) {
        device_ext_count = 1;
        // Depth/stencil resolve and renderpass2 are promoted in 1.2, their
        // multiview and maintenance2 dependencies in 1.1.
        if (api < VK_API_VERSION_1_2) device_ext_count += 2;
        if (api < VK_API_VERSION_1_1) device_ext_count += 2;
        std::vector<VkExtensionProperties> available;
        if (!enumerate("vkEnumerateDeviceExtensionProperties", available,
                       [&](uint32_t *count, VkExtensionProperties *out) {
                           return vkEnumerateDeviceExtensionProperties(pd, nullptr, count, out);
                       })) return setup_result(Result::error, "device_extensions_query_failed");
        if (api < VK_API_VERSION_1_1 && !use_properties2_ext) dynamic_reason = properties2;
        for (uint32_t i = 0; i < device_ext_count && !dynamic_reason; ++i)
            if (!has_extension(available, device_exts[i])) dynamic_reason = device_exts[i];
    }
    VkPhysicalDeviceDynamicRenderingFeatures features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
    if (!dynamic_reason) {
        const char *entry = api >= VK_API_VERSION_1_1 ? "vkGetPhysicalDeviceFeatures2"
                                                       : "vkGetPhysicalDeviceFeatures2KHR";
        const auto get_features = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(ctx.instance, entry));
        if (!get_features) {
            std::printf("  missing_entrypoint=%s\n", entry);
            dynamic_reason = "features2_entrypoint_missing";
            dynamic_unavailable = Result::error;
        } else {
            VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            supported.pNext = &features;
            get_features(pd, &supported);
            if (!features.dynamicRendering) dynamic_reason = "dynamicRendering_feature_unavailable";
        }
    }

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    if (!dynamic_reason) {
        features.dynamicRendering = VK_TRUE;
        dci.pNext = &features;
        dci.enabledExtensionCount = device_ext_count;
        dci.ppEnabledExtensionNames = device_ext_count ? device_exts : nullptr;
    }
    if (!ok("vkCreateDevice", vkCreateDevice(pd, &dci, nullptr, &ctx.dev)))
        return setup_result(Result::error, "device_creation_failed");
    ctx.destroy_device = reinterpret_cast<PFN_vkDestroyDevice>(ctx.gdpa(ctx.dev, "vkDestroyDevice"));
    if (!ctx.destroy_device) return setup_result(Result::error, "vkDestroyDevice_missing");
    if (!dynamic_reason) {
        const char *begin = core ? "vkCmdBeginRendering" : "vkCmdBeginRenderingKHR";
        const char *end = core ? "vkCmdEndRendering" : "vkCmdEndRenderingKHR";
        ctx.begin_rendering = reinterpret_cast<PFN_vkCmdBeginRendering>(ctx.gdpa(ctx.dev, begin));
        ctx.end_rendering = reinterpret_cast<PFN_vkCmdEndRendering>(ctx.gdpa(ctx.dev, end));
        if (!ctx.begin_rendering || !ctx.end_rendering) {
            if (!ctx.begin_rendering) std::printf("  missing_entrypoint=%s\n", begin);
            if (!ctx.end_rendering) std::printf("  missing_entrypoint=%s\n", end);
            dynamic_reason = "dynamic_rendering_entrypoint_missing";
            dynamic_unavailable = Result::error;
        }
    }
    std::printf("dynamic_path=%s dynamic_reason=%s color_sample_counts=0x%x resolve_sample_counts=0x%x\n",
                dynamic_reason ? "unavailable" : (core ? "core_1_3" : "KHR"),
                dynamic_reason ? dynamic_reason : "enabled", color_samples, resolve_samples);

    const auto get_queue = reinterpret_cast<PFN_vkGetDeviceQueue>(ctx.gdpa(ctx.dev, "vkGetDeviceQueue"));
    const auto create_pool = reinterpret_cast<PFN_vkCreateCommandPool>(ctx.gdpa(ctx.dev, "vkCreateCommandPool"));
    ctx.destroy_pool = reinterpret_cast<PFN_vkDestroyCommandPool>(ctx.gdpa(ctx.dev, "vkDestroyCommandPool"));
    if (!get_queue || !create_pool || !ctx.destroy_pool)
        return setup_result(Result::error, "queue_or_pool_entrypoint_missing");
    VkQueue queue = VK_NULL_HANDLE;
    get_queue(ctx.dev, qf, 0, &queue);
    if (!queue) return setup_result(Result::error, "graphics_queue_missing");
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = qf;
    if (!ok("vkCreateCommandPool", create_pool(ctx.dev, &pci, nullptr, &ctx.pool)))
        return setup_result(Result::error, "command_pool_creation_failed");

    const Case cases[] = {
        {"rp_1x_draw",        false, VK_SAMPLE_COUNT_1_BIT, true},
        {"rp_4x_clear",       false, VK_SAMPLE_COUNT_4_BIT, false},
        {"rp_4x_draw",        false, VK_SAMPLE_COUNT_4_BIT, true},
        {"dynamic_1x_draw",   true,  VK_SAMPLE_COUNT_1_BIT, true},
        {"dynamic_4x_clear",  true,  VK_SAMPLE_COUNT_4_BIT, false},
        {"dynamic_4x_draw",   true,  VK_SAMPLE_COUNT_4_BIT, true},
    };
    unsigned passed = 0, failed = 0, skipped = 0, errors = 0;
    for (const auto &c : cases) {
        Result result;
        if (c.dynamic && dynamic_reason)
            result = report(c, dynamic_unavailable, dynamic_reason);
        else if (!(color_samples & c.samples))
            result = report(c, Result::skip, "color_format_or_sample_count_unsupported");
        else if (c.samples == VK_SAMPLE_COUNT_4_BIT && !(resolve_samples & VK_SAMPLE_COUNT_1_BIT))
            result = report(c, Result::skip, "resolve_destination_unsupported");
        else
            result = run_case(ctx, c, queue, memory);
        if (result == Result::stop) {
            ++errors;
            break;
        }
        if (result == Result::pass) ++passed;
        else if (result == Result::fail) ++failed;
        else if (result == Result::skip) ++skipped;
        else ++errors;
    }
    const unsigned not_run = (unsigned)(sizeof(cases) / sizeof(cases[0])) - passed - failed - skipped - errors;
    const Result result = errors ? Result::error : failed ? Result::fail : skipped ? Result::skip : Result::pass;
    std::printf("MODE=vk-msaa-rendering SUMMARY passed=%u failed=%u skipped=%u errors=%u not_run=%u RESULT=%s\n",
                passed, failed, skipped, errors, not_run, result_name(result));
    return errors ? 3 : failed ? 2 : skipped ? 4 : 0;
}
