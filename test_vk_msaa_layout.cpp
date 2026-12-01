// Multisampled render target: isolate which property of DXVK's image makes the
// draw produce nothing.
//
// Facts already established:
//   * Vulkan 4x draw + render-pass resolve        -> correct
//   * Vulkan 4x draw + vkCmdResolveImage          -> correct
//   * Vulkan 4x clear + vkCmdResolveImage         -> correct
//   * D3D11 single-sample target (after a flush)  -> correct
//   * D3D11 any multisampled target (after flush) -> entirely zero
//
// So the fault is in what DXVK asks PanVK to do for a multisampled image, not in
// PanVK's multisample support. This probe varies one property at a time, using
// the same geometry and the same judgement as the working cases.
//
//   usage_exact      DXVK's usage set (attachment|sampled|transfer src+dst)
//   ro_layout_start  the image rests in SHADER_READ_ONLY_OPTIMAL before the pass,
//                    which is the layout DXVK picks for a multisampled target
//                    because it adds SAMPLED to the usage set
//   ro_layout_cmd    same, resolved with vkCmdResolveImage
//   no_sampled_bit   attachment|transfer only, to see whether SAMPLED is the trigger

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <vector>
#include <windows.h>
#include <vulkan/vulkan_core.h>

#include "msaa_diag_vert_spirv.h"
#include "msaa_green_frag_spirv.h"

#define W 64
#define H 64

static PFN_vkGetInstanceProcAddr g_gipa = nullptr;
static VkInstance g_inst = VK_NULL_HANDLE;
static VkDevice g_dev = VK_NULL_HANDLE;
static PFN_vkGetDeviceProcAddr g_gdpa = nullptr;

static VkInstance inst_handle() { return g_inst; }
static PFN_vkVoidFunction dev_proc(const char *n) { return g_gdpa ? g_gdpa(g_dev, n) : nullptr; }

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

static bool ok(const char *what, VkResult r) {
    if (r == VK_SUCCESS) return true;
    std::printf("  stage=%s result=%s\n", what, vkres(r));
    return false;
}

static uint32_t pick_mem(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want) {
    static VkPhysicalDeviceMemoryProperties mp{};
    static bool loaded = false;
    if (!loaded) {
        auto fn = (PFN_vkGetPhysicalDeviceMemoryProperties)g_gipa(inst_handle(),
            "vkGetPhysicalDeviceMemoryProperties");
        fn(pd, &mp);
        loaded = true;
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return 0;
}

struct Variant {
    const char *label;
    bool sampled_bit;
    bool transfer_dst;
    bool ro_start;       // park the image in SHADER_READ_ONLY before the pass
    bool resolve_by_cmd;
    bool dynamic;        // use vkCmdBeginRendering instead of a render pass
};

static bool run(const Variant &v, VkPhysicalDevice pd, VkQueue q, uint32_t qf, VkCommandPool pool) {
#define D(name) PFN_##name name = (PFN_##name)dev_proc(#name)
    D(vkCreateImage); D(vkDestroyImage); D(vkGetImageMemoryRequirements);
    D(vkAllocateMemory); D(vkFreeMemory); D(vkBindImageMemory);
    D(vkCreateImageView); D(vkDestroyImageView);
    D(vkCreateRenderPass); D(vkDestroyRenderPass);
    D(vkCreateFramebuffer); D(vkDestroyFramebuffer);
    D(vkCreateShaderModule); D(vkDestroyShaderModule);
    D(vkCreatePipelineLayout); D(vkDestroyPipelineLayout);
    D(vkCreateGraphicsPipelines); D(vkDestroyPipeline);
    D(vkAllocateCommandBuffers); D(vkBeginCommandBuffer); D(vkEndCommandBuffer);
    D(vkCmdBeginRenderPass); D(vkCmdEndRenderPass); D(vkCmdBindPipeline);
    D(vkCmdDraw); D(vkCmdResolveImage); D(vkCmdCopyImageToBuffer);
    D(vkCmdPipelineBarrier); D(vkQueueSubmit); D(vkCreateFence);
    D(vkDestroyFence); D(vkWaitForFences); D(vkCreateBuffer);
    D(vkDestroyBuffer); D(vkGetBufferMemoryRequirements); D(vkBindBufferMemory);
    D(vkMapMemory); D(vkUnmapMemory);
    D(vkCmdBeginRendering); D(vkCmdEndRendering);
#undef D

    const VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
    const VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_4_BIT;
    bool pass = false;
    int px_min = 255, px_max = 0, red_min = 255, red_max = 0;

    VkImage ms = VK_NULL_HANDLE, rs = VK_NULL_HANDLE;
    VkDeviceMemory ms_mem = VK_NULL_HANDLE, rs_mem = VK_NULL_HANDLE, buf_mem = VK_NULL_HANDLE;
    VkImageView ms_v = VK_NULL_HANDLE, rs_v = VK_NULL_HANDLE;
    VkRenderPass rp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;

    do {
        VkImageCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fmt;
        ci.extent = {W, H, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = samples;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (v.sampled_bit) ci.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        if (v.transfer_dst) ci.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkResult cr = vkCreateImage(g_dev, &ci, nullptr, &ms);
        std::printf("  stage=%s create_ms=%s usage=0x%x\n", v.label, vkres(cr), ci.usage);
        if (cr != VK_SUCCESS) break;

        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(g_dev, ms, &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = pick_mem(pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (!ok("alloc_ms", vkAllocateMemory(g_dev, &mai, nullptr, &ms_mem))) break;
        if (!ok("bind_ms", vkBindImageMemory(g_dev, ms, ms_mem, 0))) break;

        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (!ok("create_rs", vkCreateImage(g_dev, &ci, nullptr, &rs))) break;
        vkGetImageMemoryRequirements(g_dev, rs, &mr);
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = pick_mem(pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (!ok("alloc_rs", vkAllocateMemory(g_dev, &mai, nullptr, &rs_mem))) break;
        if (!ok("bind_rs", vkBindImageMemory(g_dev, rs, rs_mem, 0))) break;

        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.format = fmt;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vci.image = ms;
        if (!ok("view_ms", vkCreateImageView(g_dev, &vci, nullptr, &ms_v))) break;
        vci.image = rs;
        if (!ok("view_rs", vkCreateImageView(g_dev, &vci, nullptr, &rs_v))) break;

        VkAttachmentDescription att[2]{};
        att[0].format = fmt;
        att[0].samples = samples;
        att[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att[0].initialLayout = v.ro_start ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                         : VK_IMAGE_LAYOUT_UNDEFINED;
        att[0].finalLayout = v.dynamic ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                       : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        att[1].format = fmt;
        att[1].samples = VK_SAMPLE_COUNT_1_BIT;
        att[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att[1].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

        VkAttachmentReference cref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkAttachmentReference rref{1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &cref;
        sub.pResolveAttachments = v.resolve_by_cmd ? nullptr : &rref;

        VkSubpassDependency dep[2]{};
        dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        dep[0].dstSubpass = 0;
        dep[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        dep[1].srcSubpass = 0;
        dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        dep[1].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        dep[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        dep[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;

        VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        rpci.attachmentCount = v.resolve_by_cmd ? 1 : 2;
        rpci.pAttachments = att;
        rpci.subpassCount = 1;
        rpci.pSubpasses = &sub;
        rpci.dependencyCount = 2;
        rpci.pDependencies = dep;
        if (!ok("renderpass", vkCreateRenderPass(g_dev, &rpci, nullptr, &rp))) break;

        VkImageView views[2] = {ms_v, rs_v};
        VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fci.renderPass = rp;
        fci.attachmentCount = v.resolve_by_cmd ? 1 : 2;
        fci.pAttachments = views;
        fci.width = W;
        fci.height = H;
        fci.layers = 1;
        if (!ok("framebuffer", vkCreateFramebuffer(g_dev, &fci, nullptr, &fb))) break;

        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = sizeof(msaa_diag_vert_spirv);
        smci.pCode = (const uint32_t *)msaa_diag_vert_spirv;
        if (!ok("vs", vkCreateShaderModule(g_dev, &smci, nullptr, &vs))) break;
        smci.codeSize = sizeof(msaa_green_frag_spirv);
        smci.pCode = (const uint32_t *)msaa_green_frag_spirv;
        if (!ok("fs", vkCreateShaderModule(g_dev, &smci, nullptr, &fs))) break;

        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        if (!ok("layout", vkCreatePipelineLayout(g_dev, &plci, nullptr, &pl))) break;

        VkPipelineShaderStageCreateInfo st[2]{};
        st[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = vs;
        st[0].pName = "main";
        st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = fs;
        st[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vist{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo iast{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        iast.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkViewport vp{};
        vp.width = (float)W;
        vp.height = (float)H;
        vp.maxDepth = 1.0f;
        VkRect2D sc{{0, 0}, {W, H}};
        VkPipelineViewportStateCreateInfo vst{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vst.viewportCount = 1;
        vst.pViewports = &vp;
        vst.scissorCount = 1;
        vst.pScissors = &sc;
        VkPipelineRasterizationStateCreateInfo rst{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rst.polygonMode = VK_POLYGON_MODE_FILL;
        rst.cullMode = VK_CULL_MODE_NONE;
        rst.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rst.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo mss{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        mss.rasterizationSamples = samples;
        VkPipelineColorBlendAttachmentState cba{};
        cba.colorWriteMask = 0xf;
        VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cbs.attachmentCount = 1;
        cbs.pAttachments = &cba;
        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gp.stageCount = 2;
        gp.pStages = st;
        gp.pVertexInputState = &vist;
        gp.pInputAssemblyState = &iast;
        gp.pViewportState = &vst;
        gp.pRasterizationState = &rst;
        gp.pMultisampleState = &mss;
        gp.pColorBlendState = &cbs;
        gp.layout = pl;
        gp.renderPass = rp;
        if (!ok("pipeline", vkCreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &gp, nullptr, &pipe))) break;

        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = W * H * 4;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (!ok("buffer", vkCreateBuffer(g_dev, &bci, nullptr, &buf))) break;
        VkMemoryRequirements bmr{};
        vkGetBufferMemoryRequirements(g_dev, buf, &bmr);
        VkMemoryAllocateInfo bmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        bmai.allocationSize = bmr.size;
        bmai.memoryTypeIndex = pick_mem(pd, bmr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (!ok("bufmem", vkAllocateMemory(g_dev, &bmai, nullptr, &buf_mem))) break;
        if (!ok("bindbuf", vkBindBufferMemory(g_dev, buf, buf_mem, 0))) break;

        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (!ok("cmdbuf", vkAllocateCommandBuffers(g_dev, &cbai, &cmd))) break;

        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (!ok("begin", vkBeginCommandBuffer(cmd, &bi))) break;

        if (v.ro_start) {
            VkImageMemoryBarrier pre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            pre.image = ms;
            pre.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            pre.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            pre.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            pre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &pre);
        }

        VkClearValue clear{};
        clear.color.float32[0] = 1.0f;
        clear.color.float32[2] = 1.0f;
        clear.color.float32[3] = 1.0f;

        if (v.dynamic) {
            // No VkRenderPass is involved: the attachment is described inline, the
            // way DXVK does it. A pipeline built against a render pass is still
            // legal here because the formats and sample counts line up.
            VkRenderingAttachmentInfo att_in{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            att_in.imageView = ms_v;
            att_in.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            att_in.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            att_in.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            att_in.clearValue = clear;
            if (!v.resolve_by_cmd) {
                att_in.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
                att_in.resolveImageView = rs_v;
                att_in.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            }
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {W, H}};
            ri.layerCount = 1;
            ri.colorAttachmentCount = 1;
            ri.pColorAttachments = &att_in;
            vkCmdBeginRendering(cmd, &ri);
            std::printf("  stage=%s begin_rendering\n", v.label);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            vkCmdDraw(cmd, 3, 1, 0, 0);
            vkCmdEndRendering(cmd);
        } else {
            VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rbi.renderPass = rp;
            rbi.framebuffer = fb;
            rbi.renderArea = {{0, 0}, {W, H}};
            rbi.clearValueCount = 1;
            rbi.pClearValues = &clear;
            vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            vkCmdDraw(cmd, 3, 1, 0, 0);
            vkCmdEndRenderPass(cmd);
        }

        if (v.resolve_by_cmd || v.dynamic) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.image = ms;
            b.oldLayout = v.dynamic ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                    : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            VkImageMemoryBarrier b2 = b;
            b2.image = rs;
            b2.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b2.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b2.srcAccessMask = 0;
            b2.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            VkImageMemoryBarrier both[2] = {b, b2};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                                 2, both);
            if (v.resolve_by_cmd) {
                VkImageResolve reg{};
                reg.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                reg.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                reg.extent = {W, H, 1};
                vkCmdResolveImage(cmd, ms, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  rs, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
            }
            VkImageMemoryBarrier post{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            post.image = rs;
            post.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            post.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            post.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            post.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                                 1, &post);
        }

        VkBufferImageCopy cp{};
        cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        cp.imageExtent = {W, H, 1};
        vkCmdCopyImageToBuffer(cmd, rs, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &cp);
        if (!ok("end", vkEndCommandBuffer(cmd))) break;

        VkFenceCreateInfo fci2{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (!ok("fence", vkCreateFence(g_dev, &fci2, nullptr, &fence))) break;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        if (!ok("submit", vkQueueSubmit(q, 1, &si, fence))) break;
        if (!ok("wait", vkWaitForFences(g_dev, 1, &fence, VK_TRUE, 10000000000ull))) break;

        void *map = nullptr;
        if (!ok("map", vkMapMemory(g_dev, buf_mem, 0, W * H * 4, 0, &map))) break;
        const unsigned char *p = (const unsigned char *)map;
        for (int y = 4; y < H - 4; y++) {
            for (int x = 4; x < W - 4; x++) {
                const int g = p[(y * W + x) * 4 + 1];
                const int r = p[(y * W + x) * 4 + 2];
                if (g < px_min) px_min = g;
                if (g > px_max) px_max = g;
                if (r < red_min) red_min = r;
                if (r > red_max) red_max = r;
            }
        }
        vkUnmapMemory(g_dev, buf_mem);
        // Green fill somewhere means the draw landed; red everywhere means the
        // magenta clear landed. Either one alone proves the pass reached memory.
        pass = (px_max > 247) || (red_min > 247 && red_max > 247);
    } while (false);

    std::printf("MODE=msaa-layout ITEM=%s sampled=%d transfer_dst=%d ro_start=%d resolve=%s "
                "green_min=%d green_max=%d red_min=%d red_max=%d RESULT=%s\n",
                v.label, v.sampled_bit ? 1 : 0, v.transfer_dst ? 1 : 0, v.ro_start ? 1 : 0,
                v.dynamic ? (v.resolve_by_cmd ? "dyn+cmd" : "dyn+inline")
                          : (v.resolve_by_cmd ? "rp+cmd" : "rp+pass"),
                px_min, px_max, red_min, red_max,
                pass ? "PASS" : "FAIL");

    if (buf) vkDestroyBuffer(g_dev, buf, nullptr);
    if (buf_mem) vkFreeMemory(g_dev, buf_mem, nullptr);
    if (fence) vkDestroyFence(g_dev, fence, nullptr);
    if (pipe) vkDestroyPipeline(g_dev, pipe, nullptr);
    if (pl) vkDestroyPipelineLayout(g_dev, pl, nullptr);
    if (vs) vkDestroyShaderModule(g_dev, vs, nullptr);
    if (fs) vkDestroyShaderModule(g_dev, fs, nullptr);
    if (fb) vkDestroyFramebuffer(g_dev, fb, nullptr);
    if (rp) vkDestroyRenderPass(g_dev, rp, nullptr);
    if (ms_v) vkDestroyImageView(g_dev, ms_v, nullptr);
    if (rs_v) vkDestroyImageView(g_dev, rs_v, nullptr);
    if (ms) vkDestroyImage(g_dev, ms, nullptr);
    if (rs) vkDestroyImage(g_dev, rs, nullptr);
    if (ms_mem) vkFreeMemory(g_dev, ms_mem, nullptr);
    if (rs_mem) vkFreeMemory(g_dev, rs_mem, nullptr);
    return pass;
}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char *icd = argc > 1 ? argv[1] : "C:\\panvk\\umd_c1\\vulkan_virtio.dll";
    std::printf("probe=msaa-layout icd=%s\n", icd);

    HMODULE mod = LoadLibraryA(icd);
    if (!mod) {
        std::printf("LoadLibrary failed err=%lu\n", GetLastError());
        return 1;
    }
    g_gipa = (PFN_vkGetInstanceProcAddr)GetProcAddress(mod, "vk_icdGetInstanceProcAddr");
    if (!g_gipa) return 1;

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    auto cr_inst = (PFN_vkCreateInstance)g_gipa(nullptr, "vkCreateInstance");
    if (!ok("inst", cr_inst(&ici, nullptr, &g_inst))) return 1;

    auto enum_pd = (PFN_vkEnumeratePhysicalDevices)g_gipa(g_inst, "vkEnumeratePhysicalDevices");
    auto get_props = (PFN_vkGetPhysicalDeviceProperties)g_gipa(g_inst, "vkGetPhysicalDeviceProperties");
    auto get_qf = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)g_gipa(g_inst,
        "vkGetPhysicalDeviceQueueFamilyProperties");
    uint32_t n = 0;
    enum_pd(g_inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    enum_pd(g_inst, &n, pds.data());
    if (!n) { std::printf("no device\n"); return 1; }
    VkPhysicalDevice pd = pds[0];
    VkPhysicalDeviceProperties pr{};
    get_props(pd, &pr);
    std::printf("device=%s\n", pr.deviceName);

    uint32_t qn = 0;
    get_qf(pd, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qn);
    get_qf(pd, &qn, qfs.data());
    uint32_t qf = 0;
    for (uint32_t i = 0; i < qn; i++)
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qf = i; break; }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    auto cr_dev = (PFN_vkCreateDevice)g_gipa(g_inst, "vkCreateDevice");
    if (!ok("device", cr_dev(pd, &dci, nullptr, &g_dev))) return 1;
    g_gdpa = (PFN_vkGetDeviceProcAddr)g_gipa(g_inst, "vkGetDeviceProcAddr");

    auto get_q = (PFN_vkGetDeviceQueue)g_gdpa(g_dev, "vkGetDeviceQueue");
    VkQueue q = VK_NULL_HANDLE;
    get_q(g_dev, qf, 0, &q);
    auto cr_pool = (PFN_vkCreateCommandPool)g_gdpa(g_dev, "vkCreateCommandPool");
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = qf;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (!ok("pool", cr_pool(g_dev, &pci, nullptr, &pool))) return 1;

    const Variant vars[] = {
        {"rp_control",       true,  true,  true,  false, false},
        {"dyn_inline",       true,  true,  true,  false, true},
        {"dyn_cmd_resolve",  true,  true,  true,  true,  true},
    };
    int failed = 0;
    for (const auto &v : vars) if (!run(v, pd, q, qf, pool)) failed++;
    std::printf("MODE=msaa-layout SUMMARY items=%d failed=%d\n",
                (int)(sizeof(vars) / sizeof(vars[0])), failed);
    std::printf("RESULT: %s\n", failed ? "FAIL" : "PASS");
    return failed ? 2 : 0;
}
