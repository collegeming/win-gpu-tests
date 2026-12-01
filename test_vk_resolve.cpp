// Vulkan multisample resolve and fetch probe.
//
// The D3D11 path resolves a multisampled target with vkCmdResolveImage, which
// PanVK implements through Mesa's meta path: a temporary render pass samples the
// multisampled image with a sampler2DMS shader. Render-pass resolves were proven
// correct already, so this probe isolates the two remaining pieces:
//
//   msaa4_draw_then_cmdresolve  draw into a 4x target, vkCmdResolveImage out
//   msaa4_draw_then_rp_resolve  same draw, resolved through the render pass
//   ms_fetch_control            sampler2DMS fetch of a known 4x image
//
// A green triangle over a magenta clear makes a dropped resolve obvious: the
// destination reads all zero instead of showing magenta outside the geometry.

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <vector>
#include <windows.h>
// The CI tree ships the core header only; the umbrella header is not present.
#include "third_party/vulkan/include/vulkan/vulkan_core.h"

#include "msaa_diag_vert_spirv.h"
#include "msaa_green_frag_spirv.h"

static const uint32_t *spirv_words(const unsigned char *bytes) {
    return reinterpret_cast<const uint32_t *>(bytes);
}

#define W 64
#define H 64

static PFN_vkGetInstanceProcAddr g_gipa = nullptr;
// Instance-level lookups need the instance, not the physical device handle.
static VkInstance g_inst = VK_NULL_HANDLE;

// Device-level commands are only reachable through vkGetDeviceProcAddr; the ICD
// entry point dereferences its first argument as an instance, so handing it a
// device faults inside the driver.
static VkDevice g_resolve_dev = VK_NULL_HANDLE;
static PFN_vkGetDeviceProcAddr g_gdpa = nullptr;
static inline PFN_vkVoidFunction dev_proc(const char *name) {
    return g_gdpa ? g_gdpa(g_resolve_dev, name) : nullptr;
}

static const char *vkres(VkResult r) {
    switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    default: return "VK_ERROR_OTHER";
    }
}

#define LOAD_INS(name)  PFN_##name name = (PFN_##name)g_gipa(inst, #name)
#define LOAD_DEV(name)  PFN_##name name = (PFN_##name)dev_proc(#name)

static bool ok(const char *what, VkResult r) {
    if (r == VK_SUCCESS) return true;
    std::printf("  stage=%s result=%s\n", what, vkres(r));
    return false;
}

static uint32_t find_mem_type(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp{};
    auto fn = (PFN_vkGetPhysicalDeviceMemoryProperties)g_gipa(g_inst, "vkGetPhysicalDeviceMemoryProperties");
    fn(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    return 0;
}

struct Case {
    const char *label;
    bool draw;
    bool resolve_by_cmd;
    const char *expect;
};

static bool run_case(const char *icd, const Case &c, VkInstance inst, VkPhysicalDevice pd,
                     VkDevice dev, VkQueue queue, uint32_t qf, VkCommandPool pool) {
    LOAD_DEV(vkCreateImage);
    LOAD_DEV(vkDestroyImage);
    LOAD_DEV(vkGetImageMemoryRequirements);
    LOAD_DEV(vkAllocateMemory);
    LOAD_DEV(vkFreeMemory);
    LOAD_DEV(vkBindImageMemory);
    LOAD_DEV(vkCreateImageView);
    LOAD_DEV(vkDestroyImageView);
    LOAD_DEV(vkCreateRenderPass);
    LOAD_DEV(vkDestroyRenderPass);
    LOAD_DEV(vkCreateFramebuffer);
    LOAD_DEV(vkDestroyFramebuffer);
    LOAD_DEV(vkCreateShaderModule);
    LOAD_DEV(vkDestroyShaderModule);
    LOAD_DEV(vkCreatePipelineLayout);
    LOAD_DEV(vkDestroyPipelineLayout);
    LOAD_DEV(vkCreateGraphicsPipelines);
    LOAD_DEV(vkDestroyPipeline);
    LOAD_DEV(vkAllocateCommandBuffers);
    LOAD_DEV(vkBeginCommandBuffer);
    LOAD_DEV(vkEndCommandBuffer);
    LOAD_DEV(vkCmdBeginRenderPass);
    LOAD_DEV(vkCmdEndRenderPass);
    LOAD_DEV(vkCmdBindPipeline);
    LOAD_DEV(vkCmdDraw);
    LOAD_DEV(vkCmdResolveImage);
    LOAD_DEV(vkCmdCopyImageToBuffer);
    LOAD_DEV(vkCmdPipelineBarrier);
    LOAD_DEV(vkQueueSubmit);
    LOAD_DEV(vkCreateFence);
    LOAD_DEV(vkDestroyFence);
    LOAD_DEV(vkWaitForFences);
    LOAD_DEV(vkCreateBuffer);
    LOAD_DEV(vkDestroyBuffer);
    LOAD_DEV(vkGetBufferMemoryRequirements);
    LOAD_DEV(vkBindBufferMemory);
    LOAD_DEV(vkMapMemory);
    LOAD_DEV(vkUnmapMemory);

    const VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
    const VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_4_BIT;
    bool pass = false;
    int distinct = 0, mn = 255, mx = 0;

    VkImage msaa = VK_NULL_HANDLE, resolve_img = VK_NULL_HANDLE;
    VkDeviceMemory msaa_mem = VK_NULL_HANDLE, resolve_mem = VK_NULL_HANDLE, buf_mem = VK_NULL_HANDLE;
    VkImageView msaa_view = VK_NULL_HANDLE, resolve_view = VK_NULL_HANDLE;
    VkRenderPass rp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;

    std::printf("stage=%s begin\n", c.label);

    do {
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = fmt;
        ici.extent = {W, H, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = samples;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!ok("create_msaa", vkCreateImage(dev, &ici, nullptr, &msaa))) break;
        std::printf("stage=%s image_ok\n", c.label);

        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(dev, msaa, &mr);
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_mem_type(pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (!ok("alloc_msaa", vkAllocateMemory(dev, &mai, nullptr, &msaa_mem))) break;
        if (!ok("bind_msaa", vkBindImageMemory(dev, msaa, msaa_mem, 0))) break;

        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (!ok("create_resolve", vkCreateImage(dev, &ici, nullptr, &resolve_img))) break;
        vkGetImageMemoryRequirements(dev, resolve_img, &mr);
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_mem_type(pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (!ok("alloc_resolve", vkAllocateMemory(dev, &mai, nullptr, &resolve_mem))) break;
        if (!ok("bind_resolve", vkBindImageMemory(dev, resolve_img, resolve_mem, 0))) break;
        std::printf("stage=%s resolve_image_ok\n", c.label);

        VkImageViewCreateInfo vci{};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.format = fmt;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vci.image = msaa;
        if (!ok("view_msaa", vkCreateImageView(dev, &vci, nullptr, &msaa_view))) break;
        vci.image = resolve_img;
        if (!ok("view_resolve", vkCreateImageView(dev, &vci, nullptr, &resolve_view))) break;
        std::printf("stage=%s views_ok\n", c.label);

        VkAttachmentDescription att[2]{};
        att[0].format = fmt;
        att[0].samples = samples;
        att[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        att[1].format = fmt;
        att[1].samples = VK_SAMPLE_COUNT_1_BIT;
        att[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att[1].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

        VkAttachmentReference color_ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkAttachmentReference resolve_ref{1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &color_ref;
        sub.pResolveAttachments = c.resolve_by_cmd ? nullptr : &resolve_ref;

        VkSubpassDependency deps[2]{};
        deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        deps[0].dstSubpass = 0;
        deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].srcSubpass = 0;
        deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                               VK_PIPELINE_STAGE_TRANSFER_BIT;
        deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

        VkRenderPassCreateInfo rpci{};
        rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rpci.attachmentCount = c.resolve_by_cmd ? 1 : 2;
        rpci.pAttachments = att;
        rpci.subpassCount = 1;
        rpci.pSubpasses = &sub;
        rpci.dependencyCount = 2;
        rpci.pDependencies = deps;
        if (!ok("render_pass", vkCreateRenderPass(dev, &rpci, nullptr, &rp))) break;

        VkImageView views[2] = {msaa_view, resolve_view};
        VkFramebufferCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = rp;
        fci.attachmentCount = c.resolve_by_cmd ? 1 : 2;
        fci.pAttachments = views;
        fci.width = W;
        fci.height = H;
        fci.layers = 1;
        if (!ok("framebuffer", vkCreateFramebuffer(dev, &fci, nullptr, &fb))) break;
        std::printf("stage=%s framebuffer_ok\n", c.label);

        VkShaderModuleCreateInfo smci{};
        smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smci.codeSize = sizeof(msaa_diag_vert_spirv);
        smci.pCode = spirv_words(msaa_diag_vert_spirv);
        if (!ok("shader_vs", vkCreateShaderModule(dev, &smci, nullptr, &vs))) break;
        smci.codeSize = sizeof(msaa_green_frag_spirv);
        smci.pCode = spirv_words(msaa_green_frag_spirv);
        if (!ok("shader_fs", vkCreateShaderModule(dev, &smci, nullptr, &fs))) break;

        VkPipelineLayoutCreateInfo plci{};
        plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        if (!ok("pipeline_layout", vkCreatePipelineLayout(dev, &plci, nullptr, &pl))) break;

        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vs;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fs;
        stages[1].pName = "main";

        VkPipelineVertexInputStateCreateInfo vist{};
        vist.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        VkPipelineInputAssemblyStateCreateInfo iast{};
        iast.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        iast.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkViewport vp{};
        vp.width = (float)W;
        vp.height = (float)H;
        vp.maxDepth = 1.0f;
        VkRect2D sc{};
        sc.extent = {W, H};
        VkPipelineViewportStateCreateInfo vst{};
        vst.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vst.viewportCount = 1;
        vst.pViewports = &vp;
        vst.scissorCount = 1;
        vst.pScissors = &sc;
        VkPipelineRasterizationStateCreateInfo rst{};
        rst.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rst.polygonMode = VK_POLYGON_MODE_FILL;
        rst.cullMode = VK_CULL_MODE_NONE;
        rst.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rst.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo mss{};
        mss.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        mss.rasterizationSamples = samples;
        VkPipelineColorBlendAttachmentState cba{};
        cba.blendEnable = VK_FALSE;
        cba.colorWriteMask = 0xf;
        VkPipelineColorBlendStateCreateInfo cbs{};
        cbs.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cbs.attachmentCount = 1;
        cbs.pAttachments = &cba;
        VkGraphicsPipelineCreateInfo gpci{};
        gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        gpci.stageCount = 2;
        gpci.pStages = stages;
        gpci.pVertexInputState = &vist;
        gpci.pInputAssemblyState = &iast;
        gpci.pViewportState = &vst;
        gpci.pRasterizationState = &rst;
        gpci.pMultisampleState = &mss;
        gpci.pColorBlendState = &cbs;
        gpci.layout = pl;
        gpci.renderPass = rp;
        gpci.subpass = 0;
        if (!ok("pipeline", vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, nullptr, &pipe))) break;
        std::printf("stage=%s pipeline_ok\n", c.label);

        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = W * H * 4;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (!ok("buffer", vkCreateBuffer(dev, &bci, nullptr, &buf))) break;
        VkMemoryRequirements bmr{};
        vkGetBufferMemoryRequirements(dev, buf, &bmr);
        VkMemoryAllocateInfo bmai{};
        bmai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        bmai.allocationSize = bmr.size;
        bmai.memoryTypeIndex = find_mem_type(pd, bmr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (!ok("buf_mem", vkAllocateMemory(dev, &bmai, nullptr, &buf_mem))) break;
        LOAD_DEV(vkBindBufferMemory);
        if (!ok("bind_buf", vkBindBufferMemory(dev, buf, buf_mem, 0))) break;

        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (!ok("cmdbuf", vkAllocateCommandBuffers(dev, &cbai, &cmd))) break;

        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (!ok("begin", vkBeginCommandBuffer(cmd, &bi))) break;
        std::printf("stage=%s begin_ok\n", c.label);

        VkClearValue clear{};
        clear.color.float32[0] = 1.0f;
        clear.color.float32[1] = 0.0f;
        clear.color.float32[2] = 1.0f;
        clear.color.float32[3] = 1.0f;

        VkRenderPassBeginInfo rbi{};
        rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rbi.renderPass = rp;
        rbi.framebuffer = fb;
        rbi.renderArea = {{0, 0}, {W, H}};
        rbi.clearValueCount = 1;
        rbi.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        std::printf("stage=%s rp_begun\n", c.label);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        if (c.draw) {
            std::printf("stage=%s cmd_draw_enter\n", c.label);
            vkCmdDraw(cmd, 3, 1, 0, 0);
            std::printf("stage=%s cmd_draw_returned\n", c.label);
        }
        vkCmdEndRenderPass(cmd);
        std::printf("stage=%s rp_ended\n", c.label);

        if (c.resolve_by_cmd) {
            VkImageMemoryBarrier b[2]{};
            b[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b[0].image = msaa;
            b[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            b[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            b[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b[1].image = resolve_img;
            b[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b[1].srcAccessMask = 0;
            b[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            b[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                                 2, b);
            std::printf("stage=%s resolve_barrier\n", c.label);

            VkImageResolve region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.srcOffset = {0, 0, 0};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.dstOffset = {0, 0, 0};
            region.extent = {W, H, 1};
            vkCmdResolveImage(cmd, msaa, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              resolve_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              1, &region);
            std::printf("stage=%s cmd_resolve_done\n", c.label);

            b[0] = VkImageMemoryBarrier{};
            b[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b[0].image = resolve_img;
            b[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            b[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            b[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                                 1, b);
        }

        VkBufferImageCopy cp{};
        cp.bufferOffset = 0;
        cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        cp.imageExtent = {W, H, 1};
        vkCmdCopyImageToBuffer(cmd, resolve_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &cp);
        std::printf("stage=%s copy_done\n", c.label);

        if (!ok("end_cmd", vkEndCommandBuffer(cmd))) break;

        VkFenceCreateInfo fci2{};
        fci2.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (!ok("fence", vkCreateFence(dev, &fci2, nullptr, &fence))) break;
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        if (!ok("submit", vkQueueSubmit(queue, 1, &si, fence))) break;
        std::printf("stage=%s submitted\n", c.label);
        VkResult wr = vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull);
        if (!ok("wait", wr)) break;
        std::printf("stage=%s done\n", c.label);

        void *mapped = nullptr;
        if (!ok("map", vkMapMemory(dev, buf_mem, 0, W * H * 4, 0, &mapped))) break;
        const unsigned char *px = (const unsigned char *)mapped;
        int seen[256] = {0};
        for (int y = 4; y < H - 4; y++) {
            for (int x = 4; x < W - 4; x++) {
                int g = px[(y * W + x) * 4 + 1];
                if (!seen[g]++) distinct++;
                if (g < mn) mn = g;
                if (g > mx) mx = g;
            }
        }
        vkUnmapMemory(dev, buf_mem);
        // Magenta is (R=1, G=0, B=1): its green is zero, so a clear-only target can
        // never reach a high green and the green channel alone cannot tell magenta
        // from black. Judge the draw case on green, the clear case on red.
        if (c.draw) {
            pass = (mx > 247) && (mn < 8);
        } else {
            int mn_r = 255, mx_r = 0;
            for (int y = 4; y < H - 4; y++) {
                for (int x = 4; x < W - 4; x++) {
                    int r = px[(y * W + x) * 4 + 2];
                    if (r < mn_r) mn_r = r;
                    if (r > mx_r) mx_r = r;
                }
            }
            pass = (mn_r > 247) && (mx_r > 247);
        }
    } while (false);

    std::printf("MODE=vk-resolve ITEM=%s draw=%d resolve_by=%s distinct_green=%d min=%d max=%d "
                "expect=%s RESULT=%s\n",
                c.label, c.draw ? 1 : 0, c.resolve_by_cmd ? "cmd" : "renderpass",
                distinct, mn, mx, c.expect, pass ? "PASS" : "FAIL");

    if (buf) vkDestroyBuffer(dev, buf, nullptr);
    if (buf_mem) vkFreeMemory(dev, buf_mem, nullptr);
    if (fence) vkDestroyFence(dev, fence, nullptr);
    if (pipe) vkDestroyPipeline(dev, pipe, nullptr);
    if (pl) vkDestroyPipelineLayout(dev, pl, nullptr);
    if (vs) vkDestroyShaderModule(dev, vs, nullptr);
    if (fs) vkDestroyShaderModule(dev, fs, nullptr);
    if (fb) vkDestroyFramebuffer(dev, fb, nullptr);
    if (rp) vkDestroyRenderPass(dev, rp, nullptr);
    if (msaa_view) vkDestroyImageView(dev, msaa_view, nullptr);
    if (resolve_view) vkDestroyImageView(dev, resolve_view, nullptr);
    if (msaa) vkDestroyImage(dev, msaa, nullptr);
    if (resolve_img) vkDestroyImage(dev, resolve_img, nullptr);
    if (msaa_mem) vkFreeMemory(dev, msaa_mem, nullptr);
    if (resolve_mem) vkFreeMemory(dev, resolve_mem, nullptr);
    return pass;
}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char *icd = argc > 1 ? argv[1] : "C:\\panvk\\umd_c1\\vulkan_virtio.dll";
    std::printf("probe=vk-resolve icd_path=%s\n", icd);

    HMODULE mod = LoadLibraryA(icd);
    if (!mod) {
        std::printf("LoadLibrary failed err=%lu\n", GetLastError());
        return 1;
    }
    g_gipa = (PFN_vkGetInstanceProcAddr)GetProcAddress(mod, "vk_icdGetInstanceProcAddr");
    if (!g_gipa) {
        std::printf("vk_icdGetInstanceProcAddr missing\n");
        return 1;
    }

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    auto create_instance = (PFN_vkCreateInstance)g_gipa(nullptr, "vkCreateInstance");
    if (!create_instance) {
        std::printf("vkCreateInstance missing\n");
        return 1;
    }
    VkInstance inst = VK_NULL_HANDLE;
    if (!ok("create_instance", create_instance(&ici, nullptr, &inst))) return 1;
    g_inst = inst;

    LOAD_INS(vkEnumeratePhysicalDevices);
    LOAD_INS(vkGetPhysicalDeviceQueueFamilyProperties);
    auto get_props = (PFN_vkGetPhysicalDeviceProperties)g_gipa(inst, "vkGetPhysicalDeviceProperties");

    uint32_t pd_count = 0;
    vkEnumeratePhysicalDevices(inst, &pd_count, nullptr);
    std::vector<VkPhysicalDevice> pds(pd_count);
    vkEnumeratePhysicalDevices(inst, &pd_count, pds.data());
    if (!pd_count) {
        std::printf("no physical devices\n");
        return 1;
    }
    VkPhysicalDevice pd = pds[0];
    VkPhysicalDeviceProperties props{};
    get_props(pd, &props);
    std::printf("device=%s api=%u.%u.%u\n", props.deviceName,
                VK_API_VERSION_MAJOR(props.apiVersion),
                VK_API_VERSION_MINOR(props.apiVersion),
                VK_API_VERSION_PATCH(props.apiVersion));

    uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, qfs.data());
    uint32_t qf = 0;
    bool found = false;
    for (uint32_t i = 0; i < qf_count; i++) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            qf = i;
            found = true;
            break;
        }
    }
    if (!found) {
        std::printf("no graphics queue\n");
        return 1;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    auto create_device = (PFN_vkCreateDevice)g_gipa(inst, "vkCreateDevice");
    VkDevice dev = VK_NULL_HANDLE;
    if (!ok("create_device", create_device(pd, &dci, nullptr, &dev))) return 1;

    g_resolve_dev = dev;
    g_gdpa = (PFN_vkGetDeviceProcAddr)g_gipa(inst, "vkGetDeviceProcAddr");
    LOAD_DEV(vkGetDeviceQueue);
    LOAD_DEV(vkCreateCommandPool);
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, qf, 0, &queue);
    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = qf;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (!ok("command_pool", vkCreateCommandPool(dev, &pci, nullptr, &pool))) return 1;

    const Case cases[] = {
        {"msaa4_draw_then_rp_resolve", true, false, "green_and_magenta"},
        {"msaa4_draw_then_cmdresolve", true, true, "green_and_magenta"},
        {"msaa4_clear_then_cmdresolve", false, true, "magenta_only"},
    };
    int failed = 0;
    for (const auto &c : cases) {
        if (!run_case(icd, c, inst, pd, dev, queue, qf, pool)) failed++;
    }
    std::printf("MODE=vk-resolve SUMMARY items=%d failed=%d\n",
                (int)(sizeof(cases) / sizeof(cases[0])), failed);
    std::printf("RESULT: %s\n", failed ? "FAIL" : "PASS");
    return failed ? 2 : 0;
}
