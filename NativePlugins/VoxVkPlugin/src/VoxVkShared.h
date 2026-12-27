// ============================================================================
//  VoxVkShared.h — Vulkan 后端的模块边界与共享状态
//
//  模块划分（与计划 P2 表格一致）：
//    VoxVkHook.cpp     设备拦截（找 VkDevice + 开 RT 扩展 + 收全入口指针）
//    VoxVkContext.cpp  资源助手（buffer / staging ring / descriptor / image view）
//    VoxVkScene.cpp    BUILD_SCENE / UPDATE_VOXELS（BLAS + TLAS）
//    VoxVkPipeline.cpp RTPSO + SBT
//    VoxVkRender.cpp   RENDER（纹理解析 + 描述符写入 + vkCmdTraceRaysKHR）
//    VoxNgx.cpp        NGX Vulkan DLSS-SR / DLSS-RR
//    VoxVkPlugin.cpp   Unity 生命周期 + 事件分发 + C 导出
//
//  ⚠ 只有 VoxVkPlugin.cpp 能改 s_State；其余模块通过 VkSetMessage 报错、
//    通过返回值表达成功失败。
// ============================================================================

#pragma once

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif

#include "VoxVkHook.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "VoxRTPluginAPI.h"
#include "DLSSPluginAPI.h"
#include "VoxSceneBricker.h"

// ============================================================================
//  全局状态（唯一定义在 VoxVkPlugin.cpp）
// ============================================================================
struct VoxVkGlobal
{
    std::atomic<int>        state{ RT_STATE_NOT_INITIALIZED };
    std::mutex              msgLock;
    char                    msg[1024] = {};
    RTStats                 stats{};

    IUnityGraphicsVulkanV2* vk = nullptr;

    float    voxelScale    = 1.0f;
    int      emissiveCount = 0;
    double   emissivePower = 0.0;
    int32_t  rootMin[3]    = { 0, 0, 0 };

    bool     hookOk        = false;   // InterceptInitialization 成功
    bool     ngxReady      = false;

    int      diagLevel     = 0;       // vox_vk.cfg: level=
    uint32_t diagMaxDim    = 0;       // vox_vk.cfg: dim=
};

VoxVkGlobal* VoxVk_Globals();
void         VkSetMessage(const char* fmt, ...);
const char*  VkGetMessage();

// 派发追踪（仅排查）：VOXVK_TRACE=1 时把到达插件的事件写进 %TEMP%\voxvk_events.log
void         VkTraceEvent(const char* tag, int code);

// 诊断配置：<DLL 目录>\vox_vk.cfg    level=<0..15>  dim=<整数>
int      VoxVk_DiagLevel();
uint32_t VoxVk_DiagMaxDim();

// ============================================================================
//  Buffer 助手
// ============================================================================
struct VkBufferObj
{
    VkBuffer       buffer  = VK_NULL_HANDLE;
    VkDeviceMemory memory  = VK_NULL_HANDLE;
    VkDeviceSize   size    = 0;
    void*          mapped  = nullptr;
    VkDeviceAddress address = 0;
};

// ============================================================================
//  Context：资源助手
// ============================================================================

// 一次性初始化（建 descriptor set layout / pool / sampler / pipeline layout / staging）
bool VoxVkCtx_Init(IUnityGraphicsVulkanV2* vk);
void VoxVkCtx_Shutdown();

VkBufferObj VoxVkBuf_Create(VkDeviceSize size, VkBufferUsageFlags usage,
                            VkMemoryPropertyFlags memProps, bool wantDeviceAddress);
void        VoxVkBuf_Destroy(VkBufferObj& b);

// staging 环形缓冲：返回可写映射指针 + 绑定区间；容量不足时内部 vkDeviceWaitIdle 后扩容
struct VkStagingSlice
{
    VkBuffer     buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    void*        mapped = nullptr;
    bool         valid  = false;
};
VkStagingSlice VoxVkStaging_Alloc(VkDeviceSize size, VkDeviceSize align = 16);

// 上传批次：一次事件里会连续录多条 vkCmdCopyBuffer（都引用 staging），
// 整批命令提交并在 GPU 上执行完之前，staging 区域不能被销毁或复写。
// BeginBatch 先按整批总字节数一次性保证容量并重置游标；批内分配超出预留容量时
// 直接失败（不再静默回绕/销毁正在被引用的区域）。
void VoxVkStaging_BeginBatch(VkDeviceSize totalBytes);
void VoxVkStaging_EndBatch();

// 把一个 buffer 的内容整段上传（内部走 staging + vkCmdCopyBuffer）
bool VoxVkBuf_Upload(VkCommandBuffer cmd, VkBufferObj& dst, const void* data, VkDeviceSize size);

// 通用内存屏障
void VoxVkCmd_MemoryBarrier(VkCommandBuffer cmd,
                            VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                            VkPipelineStageFlags dstStage, VkAccessFlags dstAccess);

// 缓冲区使用屏障（BUILD → SHADER_READ 等）
void VoxVkCmd_BufferBarrier(VkCommandBuffer cmd, VkBuffer buffer,
                            VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                            VkPipelineStageFlags dstStage, VkAccessFlags dstAccess);

// 图像布局转换
void VoxVkCmd_ImageBarrier(VkCommandBuffer cmd, VkImage image,
                           VkImageLayout oldLayout, VkImageLayout newLayout,
                           VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                           VkPipelineStageFlags dstStage, VkAccessFlags dstAccess,
                           VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT);

// 描述符
VkDescriptorSetLayout VoxVkCtx_SetLayout();
VkPipelineLayout      VoxVkCtx_PipelineLayout();
VkSampler             VoxVkCtx_SkySampler();
VkDescriptorSet       VoxVkCtx_DescriptorSet(uint64_t frameNumber);

// 诊断开关：环境变量非空且不以 '0' 开头即算开。
// 现有开关：VOXVK_TRACE（日志）、VOXVK_SKIP_AS（跳过加速结构构建，只测提交链路）。
bool VoxVk_EnvFlag(const char* name);

// 图像视图缓存（按 VkImage 句柄 + cube 标记）
VkImageView VoxVkCtx_ImageView(const UnityVulkanImage& img, bool cube);
void        VoxVkCtx_PurgeImageViews();

// 1×1×6 黑 cubemap 兜底（保证 hasSkyCube==0 时描述符仍然合法）
VkImageView VoxVkCtx_SkyFallbackView();

// 兜底天空 cube 的内容延迟到第一次 RENDER 才录进命令缓冲。
// 返回 false 时调用方跳过本帧。
bool VoxVkCtx_EnsureSkyFallback(VkCommandBuffer cmd);

// ============================================================================
//  插件自有命令缓冲 + 自行提交（所有 RT / DLSS 录制都必须走这里）
//
//  为什么不能用 Unity 的：实测证据链见 docs/issueRecord/DebugNote_UnityVulkan
//  命令缓冲不执行.md —— Unity 2022.3 的 Vulkan 后端在 DontCare 事件里交出的是
//  **secondary** 命令缓冲（commandBufferLevel == 1），而它从不 vkCmdExecuteCommands
//  这条缓冲；插件录进去的命令（哪怕只有一条 vkCmdFillBuffer）永远不上 GPU。
//
//  用法：
//    VkCommandBuffer cmd = VoxVkCmd_BeginOwn();
//    ... 录制 ...
//    VoxVkCmd_EndAndSubmitOwn();      // 结束 + 交由 AccessQueue 回调提交
//    VoxVkCmd_WaitOwn();              // 需要“命令真的执行完”时再等（回读 / 建加速结构）
//
//  提交必须走 IUnityGraphicsVulkanV2::AccessQueue：直接 vkQueueSubmit 会和
//  Unity 自己的提交抢队列，驱动直接回 VK_ERROR_DEVICE_LOST(-4)。
//
//  失败路径务必调 VoxVkCmd_AbortOwn()，否则缓冲停在 recording 状态，下一帧
//  vkBeginCommandBuffer 会一直失败。
// ============================================================================
VkCommandBuffer VoxVkCmd_BeginOwn();
bool            VoxVkCmd_EndOwn();
bool            VoxVkCmd_SubmitOwn();
bool            VoxVkCmd_EndAndSubmitOwn();
bool            VoxVkCmd_WaitOwn();
void            VoxVkCmd_AbortOwn();
int             VoxVkCmd_SubmitCount();
int             VoxVkCmd_QueueAccessCount();
const char*     VoxVkCmd_LastFail();

// ============================================================================
//  Scene：BUILD_SCENE / UPDATE_VOXELS
// ============================================================================

// chunkTable 项（64B，与 shader InstanceEntry 逐字节一致）：
//   静态 chunk：brickBase/brickCount 指向静态砖区，row* = identity
//   动态岛槽（索引 chunkCount + slot）：row* = 当前岛在 grid 空间的 3×4 变换
struct VoxVkInstanceEntryGpu
{
    uint32_t brickBase;
    uint32_t brickCount;
    uint32_t pad0;
    uint32_t pad1;
    float    row[3][4];
};
static_assert(sizeof(VoxVkInstanceEntryGpu) == 64, "InstanceEntry must be 64B");

struct VoxVkSceneGpu
{
    VkBufferObj bricks;       // BrickRecord[96B]（静态砖 + 动态区预留）
    VkBufferObj cells;        // uint
    VkBufferObj materials;    // float4 × 3 / 材质（48B）
    VkBufferObj emissive;     // float4
    VkBufferObj alias;        // float2
    VkBufferObj chunkTable;   // VoxVkInstanceEntryGpu[64B]（静态 chunk + 动态槽）
    VkBufferObj aabbs;        // 6 float / 砖（BLAS 输入；静态砖 + 动态区预留）
    VkBufferObj instances;    // VkAccelerationStructureInstanceKHR[]（静态 + 动态槽）
    VkBufferObj scratch;      // AS scratch（建完保留到下一次构建）

    VkBufferObj tlasBuffer;
    VkAccelerationStructureKHR tlas = VK_NULL_HANDLE;

    std::vector<VkBufferObj>                    blasBuffers;
    std::vector<VkAccelerationStructureKHR>     blas;

    uint32_t chunkCount = 0;
    uint32_t brickCount = 0;
    int      emissiveCount = 0;
    double   emissivePower = 0.0;
    uint32_t emissiveCapacity = 0;   // BUILD_SCENE 分配的 GPU 光源表容量（默认至少 1 项）
    float    voxelScale = 1.0f;
    int32_t  rootMin[3] = { 0, 0, 0 };
    bool     ready = false;

    // ---- 动态岛区（DETACH_ISLAND / UPDATE_DYNAMIC）----
    uint32_t staticInstCount = 0;    // 静态 TLAS instance 数（<= chunkCount，空 chunk 不入 TLAS）
    uint32_t tlasCapacity = 0;      // TLAS 固定容量 = staticInstCount + dynInstCap
    uint32_t dynInstCap = 0;        // 动态实例槽数
    uint32_t dynBrickCap = 0;       // 动态砖区容量
    uint32_t dynBrickCursor = 0;    // 动态砖区已用游标

    std::vector<VkBufferObj>                 dynBlasBuffers;  // 每岛 BLAS 存储缓冲
    std::vector<VkAccelerationStructureKHR>  dynBlas;         // 每岛 BLAS
    std::vector<uint8_t>                     dynSlotUsed;     // 槽占用标记
    VkBufferObj                              dynScratch;      // 岛 BLAS 构建 scratch（复用）
    std::vector<VkAccelerationStructureInstanceKHR> instanceCpu; // TLAS instance CPU 镜像
    std::vector<VoxVkInstanceEntryGpu>       chunkEntryCpu;   // chunkTable CPU 镜像

    VoxSceneCpu cpu;   // 编辑零重建所需的 CPU 镜像
};

VoxVkSceneGpu* VoxVk_Scene();
bool VoxVkScene_Ready();

// desc 为 RTSceneDesc 原样指针。cmd 为 Unity 当前命令缓冲（必须在事件回调里取）。
// 返回 false 时调用方把状态置 SCENE_FAILED。
bool VoxVkScene_Build(const RTSceneDesc* desc, VkCommandBuffer cmd);
void VoxVkScene_Release();
bool VoxVkScene_UpdateVoxels(const RTVoxelDelta* delta, VkCommandBuffer cmd);
bool VoxVkScene_UpdateEmissive(const RTEmissiveUpdate* upd, VkCommandBuffer cmd);
bool VoxVkScene_DetachIsland(const RTDetachIslandDesc* desc, VkCommandBuffer cmd);
bool VoxVkScene_UpdateDynamic(const RTSetDynamicDesc* desc, VkCommandBuffer cmd);

// ============================================================================
//  Pipeline：RTPSO + SBT
// ============================================================================
struct VoxVkStridedRegion
{
    VkDeviceAddress deviceAddress = 0;
    VkDeviceSize    stride        = 0;
    VkDeviceSize    size          = 0;
};

bool VoxVkPipeline_Create(const wchar_t* spvPath);
void VoxVkPipeline_Destroy();
bool VoxVkPipeline_Ready();
VkPipeline VoxVkPipeline_Handle();
const VkBufferObj& VoxVkPipeline_SbtBuffer();
VoxVkStridedRegion VoxVkPipeline_RaygenRegion();
VoxVkStridedRegion VoxVkPipeline_MissRegion();
VoxVkStridedRegion VoxVkPipeline_HitRegion();

// ============================================================================
//  Render
// ============================================================================
bool VoxVkRender_Submit(const RTRenderDesc* desc);

// 像素回读参考信号：插件自己在 Unity 的命令缓冲里把 colorRT 的中心像素
// vkCmdCopyImageToBuffer 到 host 可见内存，不依赖 Unity 侧可回读。
// 返回 false = 还没攒够帧（至少 3 帧）或缓冲未建。out 为 RGBA float。
bool VoxVkRender_LastPixel(float out[4], unsigned* atX, unsigned* atY);
void VoxVkRender_Reset();

// ============================================================================
//  Post：Bloom 后处理（RT_EVENT_POST）
// ============================================================================
bool VoxVkPost_Submit(const RTPostDesc* desc);
void VoxVkPost_Shutdown();

// ============================================================================
//  NGX（DLSS-SR / DLSS-RR）
// ============================================================================
bool VoxNgx_Init(const DLSSInitData* data);
void VoxNgx_Shutdown();
// cmd：Unity 当前命令缓冲（NVSDK_NGX_VULKAN_CreateFeature1 必须带一个可录制的 cmd）
bool VoxNgx_CreateFeature(const DLSSCreateData* data, VkCommandBuffer cmd);
bool VoxNgx_Evaluate(const DLSSEvalData* data);
void VoxNgx_ReleaseFeature();
int  VoxNgx_State();
int  VoxNgx_Optimal(int outWidth, int outHeight, int perfQuality, int* outW, int* outH);
int  VoxNgx_RrAvailable();
const char* VoxNgx_Message();

// ============================================================================
//  小工具
// ============================================================================
static inline VkDeviceAddress VoxVkAlignUp(VkDeviceAddress v, VkDeviceAddress a)
{
    return a ? ((v + a - 1) / a) * a : v;
}
