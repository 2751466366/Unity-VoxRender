// ============================================================================
//  VoxVkPost.cpp — RT_EVENT_POST：Vulkan Bloom 后处理
//
//  调用位置：CameraRender 在同一条 CommandBuffer 里、DLSS evaluate 之后（无 DLSS
//  时在 RENDER 之后）追加 RT_EVENT_POST。输入 colorRT 是最终颜色图（dlssOutputRT
//  或 pathTracingRT，RGBA32F / RGBA16F HDR linear），bloom 结果原地写回：
//      mode 0：阈值 + 13-tap 下采样   base → chain mip0
//      mode 1：13-tap 下采样          mip[i-1] → mip[i]
//      mode 2：9-tap tent 上采样合并  mip[i] = mip[i] + tent(mip[i+1])
//      mode 3：原地合成               base = base + intensity * bilinear(mip0)
//
//  复用关系：
//    - Unity 侧不新增任何 RenderTexture；最终颜色图通过 AccessTexture 进来原地读写；
//    - bloom mip 链（5 级，1/2 … 1/32，RGBA16F）是插件私有的 1 张 VkImage，
//      分辨率变化时重建，随 SHUTDOWN / 设备事件释放。
//
//  提交顺序：与 RENDER 相同 —— 自有 primary CB + VoxVkCmd_EndAndSubmitOwn()
//  （AccessQueue flush=true）。DLSS 开启时 flush 会先把同 CB 前面由 evaluate 录进
//  Unity CB 的 NGX 命令提交，再提交本命令缓冲，队列顺序 = PT → DLSS → Bloom。
// ============================================================================

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif

#include "VoxVkShared.h"

#include <cstdio>
#include <cstring>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// ---------------------------------------------------------------------------
//  常量
// ---------------------------------------------------------------------------
static const uint32_t kChainMips     = 5;    // 1/2, 1/4, 1/8, 1/16, 1/32
static const uint32_t kMaxDescSets   = 128;  // 4 槽在飞 × ~10 pass + 余量
static const VkFormat kChainFormat   = VK_FORMAT_R16G16B16A16_SFLOAT;

// 与 shaders/voxel_post.hlsl 的 PostPC 逐字段一致（24B）
struct PostPC
{
    int   mode;
    float threshold;
    float softKnee;
    float intensity;
    float dstW;
    float dstH;
};
static_assert(sizeof(PostPC) == 24, "PostPC 必须是 24 字节");

// ---------------------------------------------------------------------------
//  状态
// ---------------------------------------------------------------------------
static bool                  s_Tried    = false;  // 只尝试初始化一次（SPV 缺失不每帧重试）
static bool                  s_Ready    = false;
static VkShaderModule        s_Module   = VK_NULL_HANDLE;
static VkDescriptorSetLayout s_SetLayout = VK_NULL_HANDLE;
static VkPipelineLayout      s_PipeLayout = VK_NULL_HANDLE;
static VkPipeline            s_Pipeline = VK_NULL_HANDLE;
static VkDescriptorPool      s_Pool     = VK_NULL_HANDLE;
static VkDescriptorSet       s_Sets[kMaxDescSets] = {};
static uint32_t              s_SetCursor = 0;

static VkImage               s_Chain     = VK_NULL_HANDLE;
static VkDeviceMemory        s_ChainMem  = VK_NULL_HANDLE;
static VkImageView           s_MipViews[kChainMips] = {};
static uint32_t              s_ChainBaseW = 0;
static uint32_t              s_ChainBaseH = 0;
static bool                  s_FmtWarned  = false;

// ---------------------------------------------------------------------------
//  SPIR-V 定位：与 DLL 同目录的 voxel_post.spv
// ---------------------------------------------------------------------------
static bool LoadSpirv(const wchar_t* path, std::vector<uint8_t>& out)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || !f) return false;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || (n % 4) != 0) { fclose(f); return false; }
    out.resize((size_t)n);
    const size_t got = fread(out.data(), 1, (size_t)n, f);
    fclose(f);
    return got == (size_t)n;
}

static bool ResolvePostSpvPath(wchar_t* out, size_t cch)
{
    HMODULE hSelf = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&ResolvePostSpvPath), &hSelf) || !hSelf)
        return false;

    wchar_t dllPath[MAX_PATH] = {};
    if (GetModuleFileNameW(hSelf, dllPath, MAX_PATH) == 0) return false;
    wchar_t* slash = wcsrchr(dllPath, L'\\');
    if (!slash) return false;
    *(slash + 1) = L'\0';
    return swprintf_s(out, cch, L"%svoxel_post.spv", dllPath) > 0;
}

// ---------------------------------------------------------------------------
//  资源释放
// ---------------------------------------------------------------------------
static void DestroyChain()
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (c->ready)
    {
        for (uint32_t i = 0; i < kChainMips; ++i)
        {
            if (s_MipViews[i]) { c->vkDestroyImageView(c->device, s_MipViews[i], nullptr); s_MipViews[i] = VK_NULL_HANDLE; }
        }
        if (s_Chain)    { c->vkDestroyImage(c->device, s_Chain, nullptr);       s_Chain = VK_NULL_HANDLE; }
        if (s_ChainMem) { c->vkFreeMemory(c->device, s_ChainMem, nullptr);      s_ChainMem = VK_NULL_HANDLE; }
    }
    else
    {
        for (uint32_t i = 0; i < kChainMips; ++i) s_MipViews[i] = VK_NULL_HANDLE;
        s_Chain = VK_NULL_HANDLE;
        s_ChainMem = VK_NULL_HANDLE;
    }
    s_ChainBaseW = s_ChainBaseH = 0;
}

void VoxVkPost_Shutdown()
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (c->ready)
    {
        DestroyChain();
        if (s_Pipeline)   { c->vkDestroyPipeline(c->device, s_Pipeline, nullptr);            s_Pipeline = VK_NULL_HANDLE; }
        if (s_PipeLayout) { c->vkDestroyPipelineLayout(c->device, s_PipeLayout, nullptr);    s_PipeLayout = VK_NULL_HANDLE; }
        if (s_Pool)       { c->vkDestroyDescriptorPool(c->device, s_Pool, nullptr);          s_Pool = VK_NULL_HANDLE; }
        if (s_SetLayout)  { c->vkDestroyDescriptorSetLayout(c->device, s_SetLayout, nullptr); s_SetLayout = VK_NULL_HANDLE; }
        if (s_Module)     { c->vkDestroyShaderModule(c->device, s_Module, nullptr);          s_Module = VK_NULL_HANDLE; }
    }
    else
    {
        for (uint32_t i = 0; i < kChainMips; ++i) s_MipViews[i] = VK_NULL_HANDLE;
        s_Chain = VK_NULL_HANDLE;
        s_ChainMem = VK_NULL_HANDLE;
        s_Pipeline = VK_NULL_HANDLE;
        s_PipeLayout = VK_NULL_HANDLE;
        s_Pool = VK_NULL_HANDLE;
        s_SetLayout = VK_NULL_HANDLE;
        s_Module = VK_NULL_HANDLE;
    }
    for (uint32_t i = 0; i < kMaxDescSets; ++i) s_Sets[i] = VK_NULL_HANDLE;
    s_SetCursor = 0;
    s_ChainBaseW = s_ChainBaseH = 0;
    s_Ready = false;
    s_Tried = false;
}

// ---------------------------------------------------------------------------
//  一次性初始化：SPV 模块 / 描述符布局 / 池 / pipeline layout / compute pipeline
// ---------------------------------------------------------------------------
static bool EnsureInit()
{
    if (s_Ready) return true;
    if (s_Tried) return false;
    s_Tried = true;

    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) return false;
    if (!c->vkCreateComputePipelines || !c->vkCmdDispatch)
    {
        VkSetMessage("POST：设备入口缺少 vkCreateComputePipelines / vkCmdDispatch（需重新构建插件）");
        return false;
    }

    wchar_t spvPath[MAX_PATH] = {};
    if (!ResolvePostSpvPath(spvPath, MAX_PATH))
    {
        VkSetMessage("POST：找不到 voxel_post.spv（与 DLL 同目录）");
        return false;
    }
    std::vector<uint8_t> code;
    if (!LoadSpirv(spvPath, code))
    {
        VkSetMessage("POST：voxel_post.spv 读取失败");
        return false;
    }

    VkShaderModuleCreateInfo smci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smci.codeSize = code.size();
    smci.pCode    = reinterpret_cast<const uint32_t*>(code.data());
    if (c->vkCreateShaderModule(c->device, &smci, nullptr, &s_Module) != VK_SUCCESS)
    {
        VkSetMessage("POST：vkCreateShaderModule 失败");
        VoxVkPost_Shutdown();
        return false;
    }

    // 描述符布局：3 个 storage image（u0/u1/u2 → binding 0/1/2）
    VkDescriptorSetLayoutBinding binds[3]{};
    for (uint32_t i = 0; i < 3; ++i)
    {
        binds[i].binding         = i;
        binds[i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        binds[i].descriptorCount = 1;
        binds[i].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    lci.bindingCount = 3;
    lci.pBindings    = binds;
    if (c->vkCreateDescriptorSetLayout(c->device, &lci, nullptr, &s_SetLayout) != VK_SUCCESS)
    {
        VkSetMessage("POST：vkCreateDescriptorSetLayout 失败");
        VoxVkPost_Shutdown();
        return false;
    }

    VkDescriptorPoolSize poolSizes[1] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 * kMaxDescSets },
    };
    VkDescriptorPoolCreateInfo pci{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    pci.maxSets       = kMaxDescSets;
    pci.poolSizeCount = 1;
    pci.pPoolSizes    = poolSizes;
    if (c->vkCreateDescriptorPool(c->device, &pci, nullptr, &s_Pool) != VK_SUCCESS)
    {
        VkSetMessage("POST：vkCreateDescriptorPool 失败");
        VoxVkPost_Shutdown();
        return false;
    }

    VkDescriptorSetLayout layouts[kMaxDescSets];
    for (uint32_t i = 0; i < kMaxDescSets; ++i) layouts[i] = s_SetLayout;
    VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool     = s_Pool;
    ai.descriptorSetCount = kMaxDescSets;
    ai.pSetLayouts        = layouts;
    if (c->vkAllocateDescriptorSets(c->device, &ai, s_Sets) != VK_SUCCESS)
    {
        VkSetMessage("POST：vkAllocateDescriptorSets 失败");
        VoxVkPost_Shutdown();
        return false;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset     = 0;
    pcr.size       = sizeof(PostPC);

    VkPipelineLayoutCreateInfo plci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    plci.setLayoutCount         = 1;
    plci.pSetLayouts            = &s_SetLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges    = &pcr;
    if (c->vkCreatePipelineLayout(c->device, &plci, nullptr, &s_PipeLayout) != VK_SUCCESS)
    {
        VkSetMessage("POST：vkCreatePipelineLayout 失败");
        VoxVkPost_Shutdown();
        return false;
    }

    VkComputePipelineCreateInfo ci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    ci.stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = s_Module;
    ci.stage.pName  = "CSMain";
    ci.layout       = s_PipeLayout;
    const VkResult pr = c->vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, nullptr, &s_Pipeline);
    if (pr != VK_SUCCESS)
    {
        VkSetMessage("POST：vkCreateComputePipelines 失败 (VkResult=%d)", (int)pr);
        VoxVkPost_Shutdown();
        return false;
    }

    s_Ready = true;
    return true;
}

// ---------------------------------------------------------------------------
//  bloom mip 链（插件私有，1 张带 5 级 mip 的 RGBA16F 图像）
// ---------------------------------------------------------------------------
static bool EnsureChain(uint32_t width, uint32_t height)
{
    const uint32_t baseW = (width  > 1u) ? (width  >> 1) : 1u;
    const uint32_t baseH = (height > 1u) ? (height >> 1) : 1u;
    if (s_Chain != VK_NULL_HANDLE && s_ChainBaseW == baseW && s_ChainBaseH == baseH && s_MipViews[0] != VK_NULL_HANDLE)
        return true;

    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) return false;

    if (s_Chain != VK_NULL_HANDLE)
    {
        // 旧链可能仍被在飞帧引用：等 GPU 空闲再重建（只在分辨率变化时发生）
        c->vkDeviceWaitIdle(c->device);
        DestroyChain();
    }

    VkImageCreateInfo ici{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ici.imageType     = VK_IMAGE_TYPE_2D;
    ici.format        = kChainFormat;
    ici.extent        = { baseW, baseH, 1u };
    ici.mipLevels     = kChainMips;
    ici.arrayLayers   = 1u;
    ici.samples       = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling        = VK_IMAGE_TILING_OPTIMAL;
    ici.usage         = VK_IMAGE_USAGE_STORAGE_BIT;
    ici.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (c->vkCreateImage(c->device, &ici, nullptr, &s_Chain) != VK_SUCCESS)
    {
        VkSetMessage("POST：bloom 链图像创建失败 (%ux%u x%u)", baseW, baseH, kChainMips);
        DestroyChain();
        return false;
    }

    VkMemoryRequirements req{};
    c->vkGetImageMemoryRequirements(c->device, s_Chain, &req);
    VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize  = req.size;
    mai.memoryTypeIndex = (c->deviceLocalMemoryType == UINT32_MAX) ? 0u : c->deviceLocalMemoryType;
    if (c->vkAllocateMemory(c->device, &mai, nullptr, &s_ChainMem) != VK_SUCCESS ||
        c->vkBindImageMemory(c->device, s_Chain, s_ChainMem, 0) != VK_SUCCESS)
    {
        VkSetMessage("POST：bloom 链显存分配失败");
        DestroyChain();
        return false;
    }

    for (uint32_t i = 0; i < kChainMips; ++i)
    {
        VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vci.image    = s_Chain;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format   = kChainFormat;
        vci.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.baseMipLevel   = i;
        vci.subresourceRange.levelCount     = 1;
        vci.subresourceRange.baseArrayLayer = 0;
        vci.subresourceRange.layerCount     = 1;
        if (c->vkCreateImageView(c->device, &vci, nullptr, &s_MipViews[i]) != VK_SUCCESS)
        {
            VkSetMessage("POST：bloom 链 mip%u 视图创建失败", i);
            DestroyChain();
            return false;
        }
    }

    s_ChainBaseW = baseW;
    s_ChainBaseH = baseH;
    return true;
}

// ---------------------------------------------------------------------------
//  RT_EVENT_POST 入口
// ---------------------------------------------------------------------------
bool VoxVkPost_Submit(const RTPostDesc* d)
{
    if (!d || !d->colorRT || d->width <= 0 || d->height <= 0 || !d->enabled) return true;

    VoxVkGlobal* g = VoxVk_Globals();
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready || !g->vk) return false;
    if (!EnsureInit()) return false;
    if (!EnsureChain((uint32_t)d->width, (uint32_t)d->height)) return false;

    UnityVulkanImage img{};
    if (!g->vk->AccessTexture(d->colorRT, UnityVulkanWholeImage, VK_IMAGE_LAYOUT_GENERAL,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                              kUnityVulkanResourceAccess_PipelineBarrier, &img) ||
        img.image == VK_NULL_HANDLE)
    {
        VkSetMessage("POST：colorRT 访问失败");
        return false;
    }

    if (img.format != VK_FORMAT_R32G32B32A32_SFLOAT && img.format != VK_FORMAT_R16G16B16A16_SFLOAT)
    {
        if (!s_FmtWarned)
        {
            s_FmtWarned = true;
            VkSetMessage("POST：colorRT 格式 %d 非 RGBA float，跳过 bloom", (int)img.format);
        }
        return false;
    }

    VkImageView baseView = VoxVkCtx_ImageView(img, false);
    if (baseView == VK_NULL_HANDLE)
    {
        VkSetMessage("POST：colorRT 视图创建失败");
        return false;
    }

    if (g->vk->EnsureOutsideRenderPass) g->vk->EnsureOutsideRenderPass();
    VkCommandBuffer cmd = VoxVkCmd_BeginOwn();
    if (cmd == VK_NULL_HANDLE)
    {
        VkSetMessage("POST：自有命令缓冲不可用（%s）", VoxVkCmd_LastFail());
        return false;
    }

    // 最终颜色图：GENERAL → GENERAL（必须保留 DLSS/PT 已写好的内容，不能像 RENDER 那样用 UNDEFINED）；
    // srcStage=ALL_COMMANDS 覆盖前序提交（NGX 写）的可见性。
    VoxVkCmd_ImageBarrier(cmd, img.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    // bloom 链每帧全部重写：UNDEFINED → GENERAL（整图 + 全部 mip）
    VoxVkCmd_ImageBarrier(cmd, s_Chain, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    c->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_Pipeline);

    uint32_t mw[kChainMips], mh[kChainMips];
    mw[0] = s_ChainBaseW;
    mh[0] = s_ChainBaseH;
    for (uint32_t i = 1; i < kChainMips; ++i)
    {
        mw[i] = (mw[i - 1] > 1u) ? (mw[i - 1] >> 1) : 1u;
        mh[i] = (mh[i - 1] > 1u) ? (mh[i - 1] >> 1) : 1u;
    }

    auto Dispatch = [&](uint32_t dw, uint32_t dh, VkImageView a, VkImageView b, VkImageView out,
                        int mode, float thr, float knee, float inten) -> bool
    {
        VkDescriptorSet ds = s_Sets[s_SetCursor++ % kMaxDescSets];

        VkDescriptorImageInfo info[3]{};
        info[0].sampler     = VK_NULL_HANDLE;
        info[0].imageView   = a;
        info[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        info[1].sampler     = VK_NULL_HANDLE;
        info[1].imageView   = b;
        info[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        info[2].sampler     = VK_NULL_HANDLE;
        info[2].imageView   = out;
        info[2].imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        VkWriteDescriptorSet writes[3]{};
        for (uint32_t k = 0; k < 3; ++k)
        {
            writes[k].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[k].dstSet          = ds;
            writes[k].dstBinding      = k;
            writes[k].descriptorCount = 1;
            writes[k].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[k].pImageInfo      = &info[k];
        }
        c->vkUpdateDescriptorSets(c->device, 3, writes, 0, nullptr);

        c->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_PipeLayout, 0, 1, &ds, 0, nullptr);

        PostPC pc{};
        pc.mode      = mode;
        pc.threshold = thr;
        pc.softKnee  = knee;
        pc.intensity = inten;
        pc.dstW      = (float)dw;
        pc.dstH      = (float)dh;
        c->vkCmdPushConstants(cmd, s_PipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);

        c->vkCmdDispatch(cmd, (dw + 7u) / 8u, (dh + 7u) / 8u, 1u);

        // 同一张图上的相邻 pass：compute 写 → compute 读/写
        VoxVkCmd_MemoryBarrier(cmd,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        return true;
    };

    bool ok = true;

    // 1) 阈值 + 下采样到 mip0
    ok = ok && Dispatch(mw[0], mh[0], baseView, s_MipViews[0], s_MipViews[0],
                        0, d->threshold, d->softKnee, 0.0f);

    // 2) mip 链下采样
    for (uint32_t i = 1; i < kChainMips && ok; ++i)
        ok = ok && Dispatch(mw[i], mh[i], s_MipViews[i - 1], s_MipViews[i], s_MipViews[i],
                            1, 0.0f, 0.0f, 0.0f);

    // 3) mip 链上采样合并（从最小一级往 mip0 累加）
    for (int i = (int)kChainMips - 2; i >= 0 && ok; --i)
        ok = ok && Dispatch(mw[i], mh[i], s_MipViews[i + 1], s_MipViews[i], s_MipViews[i],
                            2, 0.0f, 0.0f, 0.0f);

    // 4) 原地合成到最终颜色图
    ok = ok && Dispatch((uint32_t)d->width, (uint32_t)d->height, baseView, s_MipViews[0], baseView,
                        3, 0.0f, 0.0f, d->intensity);

    if (!ok)
    {
        VoxVkCmd_AbortOwn();
        return false;
    }
    if (!VoxVkCmd_EndAndSubmitOwn())
    {
        VkSetMessage("POST：提交失败（%s）", VoxVkCmd_LastFail());
        return false;
    }
    return true;
}
