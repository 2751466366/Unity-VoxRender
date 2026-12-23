// ============================================================================
//  VoxVkContext.cpp — Vulkan 资源助手
//
//  职责：
//    1. descriptor set layout / pool / pipeline layout / 采样器（一次性）
//    2. staging 环形缓冲（编辑与构建共用，容量不足时 vkDeviceWaitIdle 后扩容）
//    3. 图像视图缓存（Unity 的纹理句柄按 VkImage 缓存 view）
//    4. 1×1×6 黑 cubemap 兜底
//    5. 常用 barrier 封装
//
//  ⚠ 全部 Vulkan 调用走 VoxVk_Device() 里的函数指针，不静态链接。
// ============================================================================

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif

#include "VoxVkShared.h"
#include "VoxVkProbe.h"

#include <cstdio>
#include <cstring>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// 诊断开关：环境变量非空且不以 '0' 开头即算开。只在排查时用，不进正常渲染路径。
bool VoxVk_EnvFlag(const char* name)
{
    char buf[16] = {};
    const DWORD n = GetEnvironmentVariableA(name, buf, (DWORD)sizeof(buf));
    return n > 0 && buf[0] != '0';
}

// ============================================================================
//  内部状态
// ============================================================================

static VkDescriptorSetLayout s_SetLayout      = VK_NULL_HANDLE;
static VkDescriptorPool      s_DescPool       = VK_NULL_HANDLE;
static VkPipelineLayout      s_PipelineLayout = VK_NULL_HANDLE;
static VkSampler             s_SkySampler     = VK_NULL_HANDLE;
static VkDescriptorSet       s_DescSets[8]    = {};
static bool                  s_Ready          = false;

static VkBufferObj   s_Staging;
static VkDeviceSize  s_StagingCursor = 0;
static bool          s_StagingBatch  = false;   // true = 正在录一批引用 staging 的命令，禁止回绕/销毁

static struct ViewEntry
{
    VkImageView view = VK_NULL_HANDLE;
    VkFormat    format = VK_FORMAT_UNDEFINED;
    int         layers = 1;
} s_DummyViewEntry__unused;

static std::unordered_map<uint64_t, ViewEntry> s_Views;

static VkImage      s_SkyImage   = VK_NULL_HANDLE;
static VkDeviceMemory s_SkyMemory = VK_NULL_HANDLE;
static VkImageView  s_SkyView    = VK_NULL_HANDLE;

// ============================================================================
//  兜底天空 cubemap
//  ⚠ 内容初始化必须录进 **Unity 当前的命令缓冲**，不能自己 vkQueueSubmit：
//    插件事件是在 Unity 录制帧的过程中回调的，往同一个 queue 插一脚额外提交
//    会打乱 Unity 的帧围栏记账（实测过一次此类尝试后 GPU 后续写入全部落空）。
// ============================================================================
static bool s_SkyPendingInit = false;


// ============================================================================
//  Barrier 封装
// ============================================================================
static void VoxVkCmd_MemoryBarrierImpl(VkCommandBuffer cmd,
                            VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                            VkPipelineStageFlags dstStage, VkAccessFlags dstAccess)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready || !cmd) return;

    VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = srcAccess;
    mb.dstAccessMask = dstAccess;

    // 不依赖 synchronization2：统一用命令缓冲 v1.0 的 vkCmdPipelineBarrier
    c->vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

void VoxVkCmd_MemoryBarrier(VkCommandBuffer cmd,
                            VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                            VkPipelineStageFlags dstStage, VkAccessFlags dstAccess)
{
    VoxVkCmd_MemoryBarrierImpl(cmd, srcStage, srcAccess, dstStage, dstAccess);
}

void VoxVkCmd_BufferBarrier(VkCommandBuffer cmd, VkBuffer buffer,
                            VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                            VkPipelineStageFlags dstStage, VkAccessFlags dstAccess)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready || !cmd || buffer == VK_NULL_HANDLE) return;

    VkBufferMemoryBarrier bb{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
    bb.srcAccessMask       = srcAccess;
    bb.dstAccessMask       = dstAccess;
    bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer              = buffer;
    bb.offset              = 0;
    bb.size                = VK_WHOLE_SIZE;

    c->vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 1, nullptr, 1, &bb, 0, nullptr);
}

void VoxVkCmd_ImageBarrier(VkCommandBuffer cmd, VkImage image,
                           VkImageLayout oldLayout, VkImageLayout newLayout,
                           VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                           VkPipelineStageFlags dstStage, VkAccessFlags dstAccess,
                           VkImageAspectFlags aspect)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready || !cmd || image == VK_NULL_HANDLE) return;

    VkImageMemoryBarrier ib{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    ib.srcAccessMask       = srcAccess;
    ib.dstAccessMask       = dstAccess;
    ib.oldLayout           = oldLayout;
    ib.newLayout           = newLayout;
    ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image               = image;
    ib.subresourceRange.aspectMask     = aspect;
    ib.subresourceRange.baseMipLevel   = 0;
    ib.subresourceRange.levelCount     = VK_REMAINING_MIP_LEVELS;
    ib.subresourceRange.baseArrayLayer = 0;
    ib.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;

    c->vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &ib);
}

// ============================================================================
//  Buffer 创建 / 销毁
// ============================================================================
VkBufferObj VoxVkBuf_Create(VkDeviceSize size, VkBufferUsageFlags usage,
                            VkMemoryPropertyFlags memProps, bool wantDeviceAddress)
{
    VkBufferObj out{};
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready || size == 0)
    {
        // 以前这里静默返回空对象，调用方只能看到“地址为 0”，把真正原因
        // （设备上下文未就绪 / 尺寸为 0）埋掉了。
        VkSetMessage("VoxVkBuf_Create：上下文未就绪(ready=%d) 或 size=0 (%llu)",
                     (int)c->ready, (unsigned long long)size);
        return out;
    }

    VkBufferCreateInfo bci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size        = size;
    bci.usage       = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (wantDeviceAddress) bci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    if (c->vkCreateBuffer(c->device, &bci, nullptr, &out.buffer) != VK_SUCCESS)
    {
        VkSetMessage("vkCreateBuffer 失败 (size=%llu)", (unsigned long long)size);
        return VkBufferObj{};
    }

    VkMemoryRequirements req{};
    c->vkGetBufferMemoryRequirements(c->device, out.buffer, &req);

    uint32_t typeIndex = (memProps & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        ? c->hostVisibleMemoryType : c->deviceLocalMemoryType;
    if (typeIndex == UINT32_MAX) typeIndex = 0;

    VkMemoryAllocateFlagsInfo flagsInfo{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO };
    flagsInfo.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;

    VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize  = req.size;
    mai.memoryTypeIndex = typeIndex;
    if (wantDeviceAddress) mai.pNext = &flagsInfo;

    if (c->vkAllocateMemory(c->device, &mai, nullptr, &out.memory) != VK_SUCCESS)
    {
        VkSetMessage("vkAllocateMemory 失败 (size=%llu type=%u)",
                     (unsigned long long)req.size, typeIndex);
        c->vkDestroyBuffer(c->device, out.buffer, nullptr);
        return VkBufferObj{};
    }

    if (c->vkBindBufferMemory(c->device, out.buffer, out.memory, 0) != VK_SUCCESS)
    {
        VkSetMessage("vkBindBufferMemory 失败");
        c->vkFreeMemory(c->device, out.memory, nullptr);
        c->vkDestroyBuffer(c->device, out.buffer, nullptr);
        return VkBufferObj{};
    }

    out.size = size;
    if (memProps & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        c->vkMapMemory(c->device, out.memory, 0, VK_WHOLE_SIZE, 0, &out.mapped);

    if (wantDeviceAddress)
    {
        // vkGetBufferDeviceAddressKHR 是设备扩展入口。**必须在设备创建后立刻取好**：
        // 运行期再经 loader 的 vkGetDeviceProcAddr 查，在某些 loader/驱动组合下会返回
        // NULL（设备用的是 1.1 时该入口属于扩展），于是 AS 输入缓冲拿到地址 0，
        // BUILD_SCENE 直接失败 —— 实测报的就是“AS 输入缓冲设备地址为 0”。
        PFN_vkGetBufferDeviceAddressKHR getAddr = c->vkGetBufferDeviceAddressKHR;
        if (!getAddr)
            getAddr = (PFN_vkGetBufferDeviceAddressKHR)c->gdpa(c->device, "vkGetBufferDeviceAddressKHR");
        if (getAddr)
        {
            VkBufferDeviceAddressInfo info{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
            info.buffer = out.buffer;
            out.address = getAddr(c->device, &info);
        }
        if (out.address == 0)
            VkSetMessage("VoxVkBuf_Create：设备地址为 0（入口=%s，size=%llu）",
                         getAddr ? "有" : "空", (unsigned long long)size);
    }
    return out;
}

void VoxVkBuf_Destroy(VkBufferObj& b)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) { b = VkBufferObj{}; return; }
    if (b.mapped && b.memory) c->vkUnmapMemory(c->device, b.memory);
    if (b.buffer) c->vkDestroyBuffer(c->device, b.buffer, nullptr);
    if (b.memory) c->vkFreeMemory(c->device, b.memory, nullptr);
    b = VkBufferObj{};
}

// ============================================================================
//  staging 环形缓冲
// ============================================================================
static bool StagingReserve(VkDeviceSize need)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) return false;

    VkDeviceSize cap = (need > (64ull << 20)) ? need + (16ull << 20) : (64ull << 20);
    if (s_Staging.buffer != VK_NULL_HANDLE && s_Staging.size >= need) return true;

    // 扩容前必须确保旧 staging 不再被在飞帧引用
    c->vkDeviceWaitIdle(c->device);
    VoxVkBuf_Destroy(s_Staging);
    s_StagingCursor = 0;

    s_Staging = VoxVkBuf_Create(cap,
                                VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                false);
    if (s_Staging.buffer == VK_NULL_HANDLE || !s_Staging.mapped)
    {
        VkSetMessage("staging 缓冲创建失败 (%llu 字节)", (unsigned long long)cap);
        return false;
    }
    return true;
}

void VoxVkStaging_BeginBatch(VkDeviceSize totalBytes)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) return;

    // 上一批录制的命令缓冲已提交过：先等 GPU 空闲，保证重置游标/重建 staging
    // 不会踩到尚在执行中的旧命令（正常路径调用方已 WaitOwn，这里是兜底）。
    c->vkDeviceWaitIdle(c->device);

    if (totalBytes > 0 && (s_Staging.buffer == VK_NULL_HANDLE || s_Staging.size < totalBytes))
        StagingReserve(totalBytes);
    s_StagingCursor = 0;
    s_StagingBatch  = true;
}

void VoxVkStaging_EndBatch()
{
    s_StagingBatch = false;
}

VkStagingSlice VoxVkStaging_Alloc(VkDeviceSize size, VkDeviceSize align)
{
    VkStagingSlice s{};
    if (size == 0) return s;
    if (align == 0) align = 16;

    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) return s;

    if (s_Staging.buffer == VK_NULL_HANDLE)
    {
        if (!StagingReserve(size)) return s;
    }

    VkDeviceSize off = VoxVkAlignUp(s_StagingCursor, align);
    if (off + size > s_Staging.size)
    {
        if (s_StagingBatch)
        {
            // 批次内溢出：此时已有 vkCmdCopyBuffer 引用了这块 staging（尚未提交），
            // 既不能复用开头区域也不能销毁重建 → 明确失败，交给调用方上报。
            VkSetMessage("staging 批次容量不足：本次 %llu 字节，已用 %llu / 共 %llu 字节",
                         (unsigned long long)size, (unsigned long long)off,
                         (unsigned long long)s_Staging.size);
            return s;
        }
        // 非批次（兜底）：等设备空闲保证旧录制已消费完，再整块复用
        c->vkDeviceWaitIdle(c->device);
        off = 0;
        if (size > s_Staging.size)
        {
            if (!StagingReserve(size)) return s;
        }
    }

    s_StagingCursor = off + size;
    s.mapped = (uint8_t*)s_Staging.mapped + off;
    s.offset = off;
    s.buffer = s_Staging.buffer;
    s.valid  = true;
    return s;
}

bool VoxVkBuf_Upload(VkCommandBuffer cmd, VkBufferObj& dst, const void* data, VkDeviceSize size)
{
    if (!cmd || dst.buffer == VK_NULL_HANDLE || !data || size == 0) return false;
    if (size > dst.size) size = dst.size;

    VkStagingSlice s = VoxVkStaging_Alloc(size, 16);
    if (!s.valid) return false;

    memcpy(s.mapped, data, (size_t)size);

    VoxVkDeviceCtx* c = VoxVk_Device();
    if (c->vkFlushMappedMemoryRanges)
    {
        VkMappedMemoryRange r{ VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
        r.memory = s_Staging.memory;
        r.offset = 0;
        r.size   = VK_WHOLE_SIZE;
        c->vkFlushMappedMemoryRanges(c->device, 1, &r);
    }

    VkBufferCopy region{};
    region.srcOffset = s.offset;
    region.dstOffset = 0;
    region.size      = size;
    c->vkCmdCopyBuffer(cmd, s.buffer, dst.buffer, 1, &region);
    return true;
}

// ============================================================================
//  描述符布局 / 采样器 / pipeline layout
// ============================================================================

// binding 与 SPIR-V 实测一一对应（见计划 F2）：
//   t0..t7 → 0..7   u0..u5 → 8..13   s0 → 14   b0 → 15（全在 set 0）
static void FillSetLayoutBindings(VkDescriptorSetLayoutBinding b[16])
{
    auto storageBuf = [](uint32_t bind) {
        VkDescriptorSetLayoutBinding x{};
        x.binding = bind; x.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        x.descriptorCount = 1; x.stageFlags = VK_SHADER_STAGE_ALL;
        return x;
    };
    auto storageImg = [](uint32_t bind) {
        VkDescriptorSetLayoutBinding x{};
        x.binding = bind; x.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        x.descriptorCount = 1; x.stageFlags = VK_SHADER_STAGE_ALL;
        return x;
    };

    b[0]  = storageBuf(0);   // g_Bricks
    b[1]  = storageBuf(1);   // g_VoxelCells
    b[2]  = storageBuf(2);   // g_Materials
    b[3]  = storageBuf(3);   // g_EmissiveLights
    b[4]  = storageBuf(4);   // g_EmissiveAlias
    b[6]  = storageBuf(6);   // g_ChunkTable

    b[5] = VkDescriptorSetLayoutBinding{};
    b[5].binding = 5; b[5].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    b[5].descriptorCount = 1; b[5].stageFlags = VK_SHADER_STAGE_ALL;

    b[7] = VkDescriptorSetLayoutBinding{};
    b[7].binding = 7; b[7].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    b[7].descriptorCount = 1; b[7].stageFlags = VK_SHADER_STAGE_ALL;

    b[8]  = storageImg(8);   // g_Color
    b[9]  = storageImg(9);   // g_MotionVector
    b[10] = storageImg(10);  // g_Depth
    b[11] = storageImg(11);  // g_DiffuseAlbedo
    b[12] = storageImg(12);  // g_SpecularAlbedo
    b[13] = storageImg(13);  // g_NormalRoughness

    b[14] = VkDescriptorSetLayoutBinding{};
    b[14].binding = 14; b[14].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    b[14].descriptorCount = 1; b[14].stageFlags = VK_SHADER_STAGE_ALL;

    b[15] = VkDescriptorSetLayoutBinding{};
    b[15].binding = 15; b[15].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    b[15].descriptorCount = 1; b[15].stageFlags = VK_SHADER_STAGE_ALL;
}

// 1×1×6 黑 cubemap 兜底：只建资源，内容等 RENDER 第一次录进 Unity 的 cmd
static void RecordSkyFallback(VkCommandBuffer cmd, VkImage img)
{
    VoxVkCmd_ImageBarrier(cmd, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

    VkClearColorValue black{};
    VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 6 };
    VoxVk_Device()->vkCmdClearColorImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        &black, 1, &range);

    VoxVkCmd_ImageBarrier(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT);
}

static bool CreateSkyFallback()
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) return false;

    VkImageCreateInfo ici{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ici.flags         = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ici.imageType     = VK_IMAGE_TYPE_2D;
    ici.format        = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent        = { 1, 1, 1 };
    ici.mipLevels     = 1;
    ici.arrayLayers   = 6;
    ici.samples       = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling        = VK_IMAGE_TILING_OPTIMAL;
    ici.usage         = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (c->vkCreateImage(c->device, &ici, nullptr, &s_SkyImage) != VK_SUCCESS)
    {
        VkSetMessage("兜底 sky cubemap 创建失败");
        return false;
    }

    VkMemoryRequirements req{};
    c->vkGetImageMemoryRequirements(c->device, s_SkyImage, &req);
    VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize  = req.size;
    mai.memoryTypeIndex = (c->deviceLocalMemoryType == UINT32_MAX) ? 0 : c->deviceLocalMemoryType;
    if (c->vkAllocateMemory(c->device, &mai, nullptr, &s_SkyMemory) != VK_SUCCESS ||
        c->vkBindImageMemory(c->device, s_SkyImage, s_SkyMemory, 0) != VK_SUCCESS)
    {
        VkSetMessage("兜底 sky cubemap 内存分配失败");
        return false;
    }

    VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vci.image            = s_SkyImage;
    vci.viewType         = VK_IMAGE_VIEW_TYPE_CUBE;
    vci.format           = VK_FORMAT_R8G8B8A8_UNORM;
    vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 6 };
    if (VoxVk_Device()->vkCreateImageView(VoxVk_Device()->device, &vci, nullptr, &s_SkyView) != VK_SUCCESS)
    {
        VkSetMessage("兜底 sky cubemap 视图创建失败");
        return false;
    }

    s_SkyPendingInit = true;   // 内容在第一次 RENDER 时录进 Unity 的命令缓冲
    return true;
}

bool VoxVkCtx_EnsureSkyFallback(VkCommandBuffer cmd)
{
    if (!s_SkyPendingInit) return true;
    if (cmd == VK_NULL_HANDLE || s_SkyImage == VK_NULL_HANDLE) return false;
    RecordSkyFallback(cmd, s_SkyImage);
    s_SkyPendingInit = false;
    return true;
}

bool VoxVkCtx_Init(IUnityGraphicsVulkanV2* vk)
{
    (void)vk;
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) { VkSetMessage("VoxVkCtx_Init：设备上下文未就绪"); return false; }
    if (s_Ready) return true;

    VkDescriptorSetLayoutBinding binds[16];
    FillSetLayoutBindings(binds);

    VkDescriptorSetLayoutCreateInfo lci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    lci.bindingCount = 16;
    lci.pBindings    = binds;
    if (c->vkCreateDescriptorSetLayout(c->device, &lci, nullptr, &s_SetLayout) != VK_SUCCESS)
    {
        VkSetMessage("vkCreateDescriptorSetLayout 失败");
        return false;
    }

    VkDescriptorPoolSize sizes[4] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,           6 * 8 },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,            6 * 8 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,            1 * 8 },
        { VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1 * 8 },
    };
    VkDescriptorPoolSize extra[2] = {
        { VK_DESCRIPTOR_TYPE_SAMPLER,                 1 * 8 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,  1 * 8 },
    };

    VkDescriptorPoolCreateInfo pci{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    pci.flags         = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pci.maxSets       = 8;
    pci.poolSizeCount = 4;
    pci.pPoolSizes    = sizes;

    // 有些驱动不认把 acceleration structure 算进 poolSize —— 分开建第二个 pool 更保险，
    // 这里直接把 6 种类型都塞进同一个 pool 并给足数量。
    VkDescriptorPoolSize all[6] = { sizes[0], sizes[1], sizes[2], sizes[3], extra[0], extra[1] };
    pci.poolSizeCount = 6;
    pci.pPoolSizes    = all;

    if (c->vkCreateDescriptorPool(c->device, &pci, nullptr, &s_DescPool) != VK_SUCCESS)
    {
        VkSetMessage("vkCreateDescriptorPool 失败");
        return false;
    }

    VkDescriptorSetLayout layouts[8];
    for (int i = 0; i < 8; ++i) layouts[i] = s_SetLayout;
    VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool     = s_DescPool;
    ai.descriptorSetCount = 8;
    ai.pSetLayouts        = layouts;
    if (c->vkAllocateDescriptorSets(c->device, &ai, s_DescSets) != VK_SUCCESS)
    {
        VkSetMessage("vkAllocateDescriptorSets 失败");
        return false;
    }

    VkPipelineLayoutCreateInfo plci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    plci.setLayoutCount = 1;
    plci.pSetLayouts    = &s_SetLayout;
    if (c->vkCreatePipelineLayout(c->device, &plci, nullptr, &s_PipelineLayout) != VK_SUCCESS)
    {
        VkSetMessage("vkCreatePipelineLayout 失败");
        return false;
    }

    VkSamplerCreateInfo sci{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter    = VK_FILTER_LINEAR;
    sci.minFilter    = VK_FILTER_LINEAR;
    sci.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod       = VK_LOD_CLAMP_NONE;
    if (c->vkCreateSampler(c->device, &sci, nullptr, &s_SkySampler) != VK_SUCCESS)
    {
        VkSetMessage("vkCreateSampler 失败");
        return false;
    }

    if (!CreateSkyFallback())
        VkSetMessage("兜底天空不可用：无 cubemap 时采样将退化为贴图缺失");

    s_Ready = true;
    return true;
}

void VoxVkCtx_Shutdown()
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready)
    {
        s_Ready = false;
        return;
    }

    VoxVkCtx_PurgeImageViews();

    if (s_SkyView)   { c->vkDestroyImageView(c->device, s_SkyView, nullptr);   s_SkyView = VK_NULL_HANDLE; }
    if (s_SkyImage)  { c->vkDestroyImage(c->device, s_SkyImage, nullptr);      s_SkyImage = VK_NULL_HANDLE; }
    if (s_SkyMemory) { c->vkFreeMemory(c->device, s_SkyMemory, nullptr);       s_SkyMemory = VK_NULL_HANDLE; }
    s_SkyPendingInit = false;

    VoxVkBuf_Destroy(s_Staging);
    s_StagingCursor = 0;

    if (s_SkySampler)     { c->vkDestroySampler(c->device, s_SkySampler, nullptr);            s_SkySampler = VK_NULL_HANDLE; }
    if (s_PipelineLayout) { c->vkDestroyPipelineLayout(c->device, s_PipelineLayout, nullptr); s_PipelineLayout = VK_NULL_HANDLE; }
    if (s_DescPool)       { c->vkDestroyDescriptorPool(c->device, s_DescPool, nullptr);       s_DescPool = VK_NULL_HANDLE; }
    if (s_SetLayout)      { c->vkDestroyDescriptorSetLayout(c->device, s_SetLayout, nullptr); s_SetLayout = VK_NULL_HANDLE; }
    for (int i = 0; i < 8; ++i) s_DescSets[i] = VK_NULL_HANDLE;

    s_Ready = false;
}

VkDescriptorSetLayout VoxVkCtx_SetLayout()      { return s_SetLayout; }
VkPipelineLayout      VoxVkCtx_PipelineLayout() { return s_PipelineLayout; }
VkSampler             VoxVkCtx_SkySampler()     { return s_SkySampler; }

VkDescriptorSet VoxVkCtx_DescriptorSet(uint64_t frameNumber)
{
    // 8 槽按帧号轮转：Unity 在飞帧 2–3，8 槽足以保证重写时旧 set 不在飞行中
    return s_DescSets[(uint32_t)(frameNumber % 8u)];
}

VkImageView VoxVkCtx_SkyFallbackView() { return s_SkyView; }

// ============================================================================
//  图像视图缓存
// ============================================================================
VkImageView VoxVkCtx_ImageView(const UnityVulkanImage& img, bool cube)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready || img.image == VK_NULL_HANDLE) return VK_NULL_HANDLE;

    const uint64_t key = ((uint64_t)img.image * 1315423911ull) ^ (cube ? 0x9E3779B97F4A7C15ull : 0ull);
    auto it = s_Views.find(key);
    if (it != s_Views.end() && it->second.view != VK_NULL_HANDLE && it->second.format == img.format)
        return it->second.view;

    if (it != s_Views.end() && it->second.view != VK_NULL_HANDLE)
    {
        c->vkDestroyImageView(c->device, it->second.view, nullptr);
        s_Views.erase(it);
    }

    VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vci.image    = img.image;
    vci.viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
    vci.format   = img.format;
    vci.subresourceRange.aspectMask     = img.aspect ? img.aspect : VK_IMAGE_ASPECT_COLOR_BIT;
    vci.subresourceRange.baseMipLevel   = 0;
    vci.subresourceRange.levelCount     = 1;
    vci.subresourceRange.baseArrayLayer = 0;
    vci.subresourceRange.layerCount     = cube ? 6u : 1u;

    ViewEntry e{};
    e.format = img.format;
    e.layers = cube ? 6 : 1;
    if (c->vkCreateImageView(c->device, &vci, nullptr, &e.view) != VK_SUCCESS)
    {
        VkSetMessage("vkCreateImageView 失败 (format=%d cube=%d)", (int)img.format, cube ? 1 : 0);
        return VK_NULL_HANDLE;
    }
    s_Views[key] = e;
    return e.view;
}

void VoxVkCtx_PurgeImageViews()
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) { s_Views.clear(); return; }
    for (auto& kv : s_Views)
        if (kv.second.view) c->vkDestroyImageView(c->device, kv.second.view, nullptr);
    s_Views.clear();
}

// ============================================================================
//  插件自有命令缓冲 + 自行提交
//
//  背景（完整证据链见 docs/issueRecord/DebugNote_UnityVulkan命令缓冲不执行.md）：
//  Unity 2022.3 的 Vulkan 后端在 kUnityVulkanGraphicsQueueAccess_DontCare 的插件
//  事件里通过 CommandRecordingState 交出的是 **secondary** 命令缓冲
//  （commandBufferLevel == 1），而它从不 vkCmdExecuteCommands 这条缓冲 ——
//  插件录进去的命令（哪怕只有一条 vkCmdFillBuffer）永远不会上 GPU。
//  实证：diag=21 完全不碰 Unity 资源、只录一条 fill，host 可见内存里的哨兵
//  0.5 依旧原封不动。
//
//  所以这里自建 primary 命令池 / 缓冲 / 围栏，录完自行 vkQueueSubmit 到 Unity
//  的 graphicsQueue（同一个队列，只是不再依赖它替我们提交），并用
//  vkWaitForFences 等到退役 —— 函数返回时 GPU 侧结果已确定，所有
//  “提交了没 / 屏障对不对” 的猜测都不再需要。
//
//  ⚠ 提交必须走 vk->AccessQueue，不能自己直接 vkQueueSubmit（实测踩出来的）：
//   Unity 自己也向同一条 graphicsQueue 提交，插一次无外部同步的提交会让驱动
//   返回 VK_ERROR_DEVICE_LOST(-4)（现象：BUILD_SCENE 那一次居然能过，之后每帧
//   RENDER 的 vkQueueSubmit 都 -4，像素恒为哨兵值）。AccessQueue 是 Unity 专为
//   “插件需要自己提交” 提供的口子，请求时 flush=true 还会先把 Unity 本帧已录
//   的命令缓冲提交掉，顺序也就对了（布局转换 → 我们的写入 → Unity 合成）。
// ============================================================================
static const int kOwnSlots = 4;

struct VoxVkOwnSlot
{
    VkCommandBuffer cmd      = VK_NULL_HANDLE;
    VkFence         fence    = VK_NULL_HANDLE;
    bool            inFlight = false;   // 已 end 并交给提交点，围栏退役前不得复用
};

static VkCommandPool    s_OwnPool   = VK_NULL_HANDLE;
static VoxVkOwnSlot     s_Own[kOwnSlots];
static int              s_OwnWrite  = 0;    // 下一个开始录制的槽
static int              s_OwnActive = -1;   // 正在录制的槽，−1 = 没有
static std::vector<int> s_OwnPending;       // 等 AccessQueue 回调提交的槽
static int              s_OwnSubmitting = 0;// 已从 pending 换出、还没提交完的槽数
static std::mutex       s_OwnLock;
static std::atomic<int> s_OwnSubmits{ 0 };
static std::atomic<int> s_OwnQueueAccess{ 0 };
static char             s_OwnFail[256] = {};

const char* VoxVkCmd_LastFail() { return s_OwnFail; }
int VoxVkCmd_SubmitCount() { return s_OwnSubmits.load(std::memory_order_relaxed); }
int VoxVkCmd_QueueAccessCount() { return s_OwnQueueAccess.load(std::memory_order_relaxed); }

static void OwnFail(const char* what, VkResult r)
{
    snprintf(s_OwnFail, sizeof(s_OwnFail), "%s (VkResult=%d)", what, (int)r);
    VkSetMessage("自有命令缓冲：%s (VkResult=%d)", what, (int)r);
}

static bool EnsureOwnObjectsUnlocked()
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready)
    {
        OwnFail("VkDevice 尚未就绪", VK_ERROR_INITIALIZATION_FAILED);
        return false;
    }
    if (s_Own[0].cmd != VK_NULL_HANDLE) return true;

    VkCommandPoolCreateInfo pci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pci.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = c->queueFamilyIndex;
    VkResult r = c->vkCreateCommandPool(c->device, &pci, nullptr, &s_OwnPool);
    if (r != VK_SUCCESS) { OwnFail("vkCreateCommandPool 失败", r); return false; }

    for (int i = 0; i < kOwnSlots; ++i)
    {
        VkCommandBufferAllocateInfo ai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ai.commandPool        = s_OwnPool;
        ai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        r = c->vkAllocateCommandBuffers(c->device, &ai, &s_Own[i].cmd);
        if (r != VK_SUCCESS) { OwnFail("vkAllocateCommandBuffers 失败", r); return false; }

        VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        r = c->vkCreateFence(c->device, &fci, nullptr, &s_Own[i].fence);
        if (r != VK_SUCCESS) { OwnFail("vkCreateFence 失败", r); return false; }
    }
    return true;
}

// 槽复用前先等它的围栏退役。等围栏不需要队列外部同步，任何时候都安全。
static bool WaitSlotUnlocked(int i)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    const VkResult r = c->vkWaitForFences(c->device, 1, &s_Own[i].fence, VK_TRUE, 10000000000ull);
    if (r != VK_SUCCESS)
    {
        // 超时也算失败：槽还挂在 GPU 上，绝不能清 inFlight 让别人复用它。
        OwnFail("槽围栏等待失败", r);
        return false;
    }
    s_Own[i].inFlight = false;
    return true;
}

VkCommandBuffer VoxVkCmd_BeginOwn()
{
    std::lock_guard<std::mutex> lock(s_OwnLock);
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!EnsureOwnObjectsUnlocked()) return VK_NULL_HANDLE;

    // 上一次没收尾（失败分支没走 Abort）：直接丢，不复用半成品。
    if (s_OwnActive >= 0)
    {
        s_OwnActive = -1;
        VkSetMessage("自有命令缓冲：上一次录制未收尾，已丢弃");
    }

    // 找一个不在飞行中的槽；都在飞就先等最早的退役。
    int idx = -1;
    for (int i = 0; i < kOwnSlots; ++i)
    {
        const int cand = (s_OwnWrite + i) % kOwnSlots;
        if (!s_Own[cand].inFlight) { idx = cand; break; }
    }
    if (idx < 0)
    {
        idx = s_OwnWrite;
        if (!WaitSlotUnlocked(idx)) return VK_NULL_HANDLE;
    }

    VkResult r = c->vkResetCommandBuffer(s_Own[idx].cmd, 0);
    if (r != VK_SUCCESS) { OwnFail("vkResetCommandBuffer 失败", r); return VK_NULL_HANDLE; }

    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    r = c->vkBeginCommandBuffer(s_Own[idx].cmd, &bi);
    if (r != VK_SUCCESS) { OwnFail("vkBeginCommandBuffer 失败", r); return VK_NULL_HANDLE; }

    s_OwnActive = idx;
    s_OwnWrite  = (idx + 1) % kOwnSlots;
    return s_Own[idx].cmd;
}

// 把某个槽提交到 graphicsQueue。调用方必须已持锁。
static bool SubmitSlotUnlocked(int i)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    VkResult r = c->vkResetFences(c->device, 1, &s_Own[i].fence);
    if (r != VK_SUCCESS) { OwnFail("vkResetFences 失败", r); return false; }

    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers    = &s_Own[i].cmd;
    r = c->vkQueueSubmit(c->graphicsQueue, 1, &si, s_Own[i].fence);
    if (r != VK_SUCCESS) { OwnFail("vkQueueSubmit 失败", r); return false; }

    s_OwnSubmits.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// AccessQueue 回调：Unity 保证这段时间队列只归我们。
// 只提交、不等围栏（等会让 Unity 的提交线程白停）。
static void UNITY_INTERFACE_API OwnQueueAccessCallback(int /*eventId*/, void* /*data*/)
{
    s_OwnQueueAccess.fetch_add(1, std::memory_order_relaxed);

    std::vector<int> todo;
    {
        std::lock_guard<std::mutex> lock(s_OwnLock);
        todo.swap(s_OwnPending);
        // 必须在同一临界区里把“正在提交”计数加上去：否则 VoxVkCmd_WaitOwn 可能
        // 看到 pending 已空、提交还没开始，把“刚要提交”误判成“已经执行完”。
        s_OwnSubmitting += (int)todo.size();
    }
    if (todo.empty()) return;

    std::lock_guard<std::mutex> lock(s_OwnLock);
    for (int idx : todo) SubmitSlotUnlocked(idx);
    s_OwnSubmitting -= (int)todo.size();
}

// 把当前录制的槽收尾并挂进待提交队列（不提交）。
static bool EndOwnUnlocked()
{
    if (s_OwnActive < 0)
    {
        OwnFail("EndOwn 时并没有在录制", VK_ERROR_UNKNOWN);
        return false;
    }
    const int idx = s_OwnActive;
    s_OwnActive = -1;

    VkResult r = VoxVk_Device()->vkEndCommandBuffer(s_Own[idx].cmd);
    if (r != VK_SUCCESS) { OwnFail("vkEndCommandBuffer 失败", r); return false; }

    s_Own[idx].inFlight = true;
    s_OwnPending.push_back(idx);
    return true;
}

bool VoxVkCmd_EndOwn()
{
    std::lock_guard<std::mutex> lock(s_OwnLock);
    return EndOwnUnlocked();
}

// 直接把待提交的槽提交掉（不经过 AccessQueue）。保留给“AccessQueue 不可用”的降级路径。
bool VoxVkCmd_SubmitOwn()
{
    std::lock_guard<std::mutex> lock(s_OwnLock);
    for (int idx : s_OwnPending) SubmitSlotUnlocked(idx);
    s_OwnPending.clear();
    return true;
}

bool VoxVkCmd_EndAndSubmitOwn()
{
    int idx = -1;
    {
        std::lock_guard<std::mutex> lock(s_OwnLock);
        if (!EndOwnUnlocked()) return false;
        idx = s_OwnPending.back();
    }

    // 锁外调 AccessQueue：它有可能同步回调我们，持锁会死锁。
    IUnityGraphicsVulkanV2* vk = VoxVk_Globals()->vk;
    if (vk && vk->AccessQueue)
    {
        vk->AccessQueue(OwnQueueAccessCallback, 0, nullptr, /*flush=*/true);
        return true;
    }

    std::lock_guard<std::mutex> lock(s_OwnLock);
    return SubmitSlotUnlocked(idx);
}

void VoxVkCmd_AbortOwn()
{
    std::lock_guard<std::mutex> lock(s_OwnLock);
    if (s_OwnActive < 0) return;
    const int idx = s_OwnActive;
    s_OwnActive = -1;
    if (VoxVk_Device()->ready && s_Own[idx].cmd != VK_NULL_HANDLE)
        VoxVk_Device()->vkResetCommandBuffer(s_Own[idx].cmd, 0);
}

// 等到“录进去的命令真的被执行完”。像素回读和 BLAS/TLAS 构建都靠这个保证：
// AccessQueue 回调可能异步、甚至排在别的线程上，所以先等 pending 全部提交出去，
// 再逐个等围栏退役。返回 false 就照失败上报，不猜“大概跑完了”。
bool VoxVkCmd_WaitOwn()
{
    const ULONGLONG deadline = GetTickCount64() + 3000;

    for (;;)
    {
        bool busy;
        {
            std::lock_guard<std::mutex> lock(s_OwnLock);
            busy = !s_OwnPending.empty() || s_OwnSubmitting > 0;
        }
        if (!busy) break;
        if (GetTickCount64() > deadline)
        {
            OwnFail("AccessQueue 回调 3s 内没把命令提交上来", VK_TIMEOUT);
            return false;
        }
        Sleep(1);
    }

    std::lock_guard<std::mutex> lock(s_OwnLock);
    bool ok = true;
    for (int i = 0; i < kOwnSlots; ++i)
        if (s_Own[i].inFlight && !WaitSlotUnlocked(i)) ok = false;
    return ok;
}
