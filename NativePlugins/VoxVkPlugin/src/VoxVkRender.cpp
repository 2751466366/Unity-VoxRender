// ============================================================================
//  VoxVkRender.cpp — RT_EVENT_RENDER
//
//  顺序（R5：AccessTexture 会让 CommandRecordingState 失效）：
//    1) 先对全部纹理做 AccessTexture（Unity 会把布局转好并插好屏障）
//    2) 再取 CommandRecordingState → VkCommandBuffer
//    3) 写帧常量（host-visible 环 8 槽 × 512B，动态偏移 256 对齐）
//    4) 写描述符（binding 0..15，全部 set 0）
//    5) vkCmdBindPipeline + vkCmdBindDescriptorSets(动态偏移)
//    6) vkCmdTraceRaysKHR
//
//  帧常量结构必须与 voxel_common.hlsli 的 cbuffer FrameCB 逐字段一致（336B）。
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

// ---------------------------------------------------------------------------
//  与 voxel_common.hlsli 的 cbuffer FrameCB 一一对应（336B）
// ---------------------------------------------------------------------------
struct VoxVkFrameConstants
{
    float invVP[16];
    float curVP[16];
    float prevVP[16];
    float cameraPos[4];   // xyz
    float sunDir[4];      // xyz, w = hasSun
    float sunColor[4];    // rgb
    float skyColor[4];    // rgb, w = hasSkyCube
    float toGrid[4];      // xyz = rootMin, w = 1/scale
    float params0[4];     // jitterX, jitterY, width, height
    float params1[4];     // maxDepth, frameIndex, reset, writeGuides
    float params2[4];     // voxelScale, chunkCount, emissiveCount, emissivePower
    float flags[4];       // x = useRR, y = 诊断档位, z = emissiveScale(自发光亮度增益), w 保留
};
static_assert(sizeof(VoxVkFrameConstants) == 336, "FrameCB 必须是 336 字节");

static const VkDeviceSize kCbStride    = 512;   // > 336 且 256 对齐
static const uint32_t     kCbSlotCount = 8;

static VkBufferObj s_CbRing;
static uint32_t    s_CbSlot = 0;

// 插件自己的帧计数。以前借的是 UnityVulkanRecordingState::currentFrameNumber，
// 现在不再取录制状态（自有命令缓冲），所以自己数。
static uint64_t    s_RenderFrame = 0;

static bool EnsureCbRing()
{
    if (s_CbRing.buffer != VK_NULL_HANDLE && s_CbRing.mapped) return true;
    s_CbRing = VoxVkBuf_Create(kCbStride * kCbSlotCount,
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        false);
    if (s_CbRing.buffer == VK_NULL_HANDLE || !s_CbRing.mapped)
    {
        VkSetMessage("Render：帧常量环创建失败");
        return false;
    }
    memset(s_CbRing.mapped, 0, (size_t)(kCbStride * kCbSlotCount));
    return true;
}

// 只接受 float 家族的存储图像格式（R8 变体会让 shader 读写语义不同）
static bool IsFloatFormat(VkFormat f)
{
    switch (f)
    {
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R32G32B32A32_SFLOAT:
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        return true;
    default:
        return false;
    }
}

// ---------------------------------------------------------------------------
//  像素回读探针（导出 Vlk_LastPixel）
//
//  为什么需要它：Unity 侧的 Edit 模式回读在本机不可信（实测 AsyncGPUReadback
//  对大图只写回前 128 个纹素、且会读到上一次用过的小图，连纯色 Blit 对照都取不到
//  自己刚写的值）。这里改为插件自己把 color 的几个像素用 vkCmdCopyImageToBuffer
//  拷到 host 可见内存：命令录在 Unity 同一条命令缓冲里，完全不依赖 Unity 回读。
//
//  延迟：每帧写到 frame%kPixelSlots 槽，导出函数读“两帧前”的槽
//  （那一帧的 copy 早已在 GPU 上退役，调用方还会再等 200ms）。
// ---------------------------------------------------------------------------
static const uint32_t kPixelSlots  = 8;
static const uint32_t kPixelCount  = 4;                     // 四角左上 + 左下 + 中心
static const uint32_t kPixelStride = kPixelCount * 16;      // RGBA32F

static VkBufferObj s_PixelBuf;
static uint32_t    s_PixelSlot   = 0;   // 最近一帧用的槽
static uint32_t    s_PixelFrames = 0;   // 已录制过 copy 的帧数
static uint32_t    s_PixelAtX    = 0;   // 中心像素坐标（诊断用）
static uint32_t    s_PixelAtY    = 0;
static bool        s_PixelWarned = false;

// 纯 fill 阳性对照区：位于合法 8 个槽之后的一块独立区域，只做 vkCmdFillBuffer
// （不碰任何 image、在录制入口处最早录），用来把「提交链路是否通」和「copy 是否生效」
// 完全分开。读到 0.75 ⇒ 提交链路正常，问题在 copy；仍读到 0.5 ⇒ 整个命令缓冲没上 GPU。
static const uint32_t kFillProbeBits = 0x3F400000u;   // = 0.75f
static uint32_t    s_FillProbeFrames = 0;

// 槽轮转必须由插件自己计数。
// ⚠ 曾经用 UnityVulkanRecordingState::currentFrameNumber 取模，实测 Edit 模式下
// Camera.Render() 并不推进该值（BUILD_SCENE / 首帧 RENDER 耗时都是 0 ms），
// 于是每帧写同一个槽、却按 (slot+6)%8 去读一个从未被写过的槽 —— 恒读 0，
// 连 vkCmdClearColorImage 这种纯 API 阳性对照都“看不见”。
static uint32_t    s_PixelWriteCursor = 0;   // 下一个要写的槽

// 哨兵值：缓冲建好后先把整块内存填成这个值。
// 读到 kPixelSentinel → GPU 侧的 copy 根本没执行（命令缓冲没提交 / 被丢弃）；
// 读到 0            → copy 执行了，画面确实是 0。二者含义完全不同，必须能区分。
static const float kPixelSentinel = 0.5f;

// 运行时诊断档位覆盖（−1 = 用 vox_vk.cfg 的值）。
// 为什么要它：cfg 只在 INIT 读一次，而每改一次 cfg 都要重启 Unity；
// 有了 Vlk_SetDiagLevel 就能在一个进程内把 5 / 3 / 0 全扫一遍。
static std::atomic<int> s_DiagOverride{ -1 };

static int DiagLevelEff()
{
    const int ov = s_DiagOverride.load(std::memory_order_relaxed);
    return (ov >= 0) ? ov : VoxVk_DiagLevel();
}

extern "C" __declspec(dllexport) void Vlk_SetDiagLevel(int level)
{
    s_DiagOverride.store((level < 0) ? -1 : (level > 31 ? 31 : level), std::memory_order_relaxed);
}

// 像素回读探针总开关。**默认关**。
// 为什么必须关：这套回读要每帧录一次 image→buffer 复制，然后在 RENDER 末尾
// vkWaitForFences —— CPU 被钉在 GPU 完成上，帧时间 = CPU 录制 + GPU 执行，
// 两者完全不重叠。场景一大（80662 砖）就整机发卡，而这份回读只有 Editor 探针
// 会去读（Vlk_LastPixel），正常游玩时纯属自残。
// 探针侧只要调一次 Vlk_SetPixelProbe(1) 就能恢复全部旧行为。
static std::atomic<int> s_PixelProbe{ 0 };

extern "C" __declspec(dllexport) void Vlk_SetPixelProbe(int enable)
{
    s_PixelProbe.store(enable ? 1 : 0, std::memory_order_relaxed);
    // 重新开始攒帧：关过一段时间再打开时，不能拿旧的 s_PixelFrames 当“已就绪”。
    if (enable) { s_PixelFrames = 0; s_FillProbeFrames = 0; }
}

static bool PixelProbeOn()
{
    return s_PixelProbe.load(std::memory_order_relaxed) != 0;
}

static bool EnsurePixelBuf()
{
    if (s_PixelBuf.buffer != VK_NULL_HANDLE && s_PixelBuf.mapped) return true;
    // 多留一格给 fill 阳性对照（下标 kPixelSlots）
    s_PixelBuf = VoxVkBuf_Create(kPixelStride * (kPixelSlots + 1),
        VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        false);
    if (s_PixelBuf.buffer == VK_NULL_HANDLE || !s_PixelBuf.mapped)
    {
        VkSetMessage("Render：像素读回缓冲创建失败");
        return false;
    }
    {
        float* f = (float*)s_PixelBuf.mapped;
        const size_t n = (size_t)(kPixelStride * (kPixelSlots + 1)) / sizeof(float);
        for (size_t i = 0; i < n; ++i) f[i] = kPixelSentinel;
    }
    s_PixelFrames      = 0;
    s_FillProbeFrames  = 0;
    s_PixelWriteCursor = 0;
    return true;
}

// C# 侧：读 fill 阳性对照区。返回 1 说明至少录过 3 帧。
extern "C" __declspec(dllexport) int Vlk_FillProbe(float* out4)
{
    if (!out4 || s_PixelBuf.mapped == nullptr) return 0;
    if (s_FillProbeFrames < 3) return 0;
    const uint8_t* base = (const uint8_t*)s_PixelBuf.mapped + (size_t)kPixelSlots * kPixelStride;
    memcpy(out4, base, 16);
    return 1;
}

// C# 侧：把 fill 对照区重置回哨兵值。
// 必要性：多档诊断（20 / 21 / 0）共用同一块区，不重置的话上一档写进去的 0.75
// 会被下一档误认为“执行了”。
extern "C" __declspec(dllexport) void Vlk_ResetFillProbe()
{
    if (s_PixelBuf.mapped == nullptr) return;
    float* f = (float*)((uint8_t*)s_PixelBuf.mapped + (size_t)kPixelSlots * kPixelStride);
    for (int i = 0; i < 4; ++i) f[i] = kPixelSentinel;
    s_FillProbeFrames = 0;
}

// C# 侧调用：取「两帧前」的中心像素（RGBA float）。返回 0 = 还没攒够帧。
bool VoxVkRender_LastPixel(float out[4], unsigned* atX, unsigned* atY)
{
    if (!out) return false;
    if (s_PixelBuf.mapped == nullptr) return false;
    if (s_PixelFrames < 3) return false;

    // 读「两帧前」的槽（那一帧的 copy 早已在 GPU 上退役）；cursor 是插件自己的计数。
    const uint32_t slot = (s_PixelWriteCursor + kPixelSlots - 2) % kPixelSlots;
    const uint8_t* base = (const uint8_t*)s_PixelBuf.mapped + (size_t)slot * kPixelStride;
    memcpy(out, base + (kPixelCount - 1) * 16, 16);   // 最后一个区域 = 中心像素
    if (atX) *atX = s_PixelAtX;
    if (atY) *atY = s_PixelAtY;
    return true;
}

void VoxVkRender_Reset()
{
    VoxVkBuf_Destroy(s_PixelBuf);
    s_PixelFrames      = 0;
    s_FillProbeFrames  = 0;
    s_PixelWriteCursor = 0;
    s_PixelWarned      = false;
}

// C# 侧入口（与 Vlk_ProbeResult 同一命名段）。返回 1 = out4 已被填。
extern "C" __declspec(dllexport) int Vlk_LastPixel(float* out4, unsigned* atX, unsigned* atY)
{
    return VoxVkRender_LastPixel(out4, atX, atY) ? 1 : 0;
}

bool VoxVkRender_Submit(const RTRenderDesc* desc)
{
    VoxVkGlobal* g = VoxVk_Globals();
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready || !g->vk) return false;
    if (!desc || !desc->colorRT) { VkSetMessage("RENDER：参数非法"); return false; }
    if (!VoxVkScene_Ready()) { VkSetMessage("RENDER：场景未就绪"); return false; }
    if (!VoxVkPipeline_Ready()) { VkSetMessage("RENDER：Pipeline 未就绪"); return false; }
    if (!EnsureCbRing()) return false;

    IUnityGraphicsVulkanV2* vk = g->vk;

    // 档位 21：隔离实验 —— 一次 AccessTexture 都不调，只取 command buffer 录一条 fill。
    //  读到 0.75 → 是 AccessTexture / EnsureOutsideRenderPass 把 buffer 搞坏的；
    //  仍读 0.50 → Unity 就是不 execute 这条 secondary buffer，只能改走 AccessQueue。
    if (DiagLevelEff() == 21 && EnsurePixelBuf())
    {
        UnityVulkanRecordingState rs0{};
        if (vk->CommandRecordingState(&rs0, kUnityVulkanGraphicsQueueAccess_DontCare) &&
            rs0.commandBuffer != VK_NULL_HANDLE)
        {
            c->vkCmdFillBuffer(rs0.commandBuffer, s_PixelBuf.buffer,
                               (VkDeviceSize)kPixelSlots * kPixelStride, 16, kFillProbeBits);
            VoxVkCmd_MemoryBarrier(rs0.commandBuffer,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
            s_FillProbeFrames++;
            static bool s_Logged21 = false;
            if (!s_Logged21)
            {
                s_Logged21 = true;
                VkSetMessage("diag21：cb=%p level=%d subPass=%d renderPass=%p（未调 AccessTexture）",
                             (void*)rs0.commandBuffer, (int)rs0.commandBufferLevel,
                             rs0.subPassIndex, (void*)rs0.renderPass);
            }
        }
        return true;
    }

    // ---------- 1) 全部 AccessTexture 先做完 ----------
    auto Access = [&](void* tex, VkImageLayout layout, VkAccessFlags access,
                      VkPipelineStageFlags stage, UnityVulkanImage& out) -> bool
    {
        if (!tex) { out = UnityVulkanImage{}; return false; }
        UnityVulkanImage img{};
        if (!vk->AccessTexture(tex, UnityVulkanWholeImage, layout, stage, access,
                               kUnityVulkanResourceAccess_PipelineBarrier, &img))
            return false;
        out = img;
        return img.image != VK_NULL_HANDLE;
    };

    const VkPipelineStageFlags rtStage = VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
    const VkAccessFlags        wAccess = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

    UnityVulkanImage imgColor{}, imgMv{}, imgDepth{}, imgDiff{}, imgSpec{}, imgNr{}, imgSky{};

    if (!Access(desc->colorRT, VK_IMAGE_LAYOUT_GENERAL, wAccess, rtStage, imgColor))
    {
        VkSetMessage("RENDER：colorRT 访问失败");
        return false;
    }
    Access(desc->mvRT,            VK_IMAGE_LAYOUT_GENERAL, wAccess, rtStage, imgMv);
    Access(desc->depthRT,         VK_IMAGE_LAYOUT_GENERAL, wAccess, rtStage, imgDepth);
    Access(desc->diffuseAlbedoRT, VK_IMAGE_LAYOUT_GENERAL, wAccess, rtStage, imgDiff);
    Access(desc->specularAlbedoRT,VK_IMAGE_LAYOUT_GENERAL, wAccess, rtStage, imgSpec);
    Access(desc->normalRoughnessRT,VK_IMAGE_LAYOUT_GENERAL, wAccess, rtStage, imgNr);

    if (desc->hasSkyCube && desc->skyCubemap)
    {
        Access(desc->skyCubemap, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_ACCESS_SHADER_READ_BIT,
               VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, imgSky);
    }

    // ---------- 2) 起插件自有的 primary 命令缓冲 ----------
    // 不再使用 Unity 给的 secondary 缓冲：实测它从不 vkCmdExecuteCommands 那条缓冲，
    // 插件录的任何命令都不上 GPU（证据链见 VoxVkContext.cpp “插件自有命令缓冲”一节）。
    // AccessTexture 会录命令到 Unity 的缓冲里（布局转换），所以仍然先 Access 再取 buffer。
    if (vk->EnsureOutsideRenderPass) vk->EnsureOutsideRenderPass();

    VkCommandBuffer cmd = VoxVkCmd_BeginOwn();
    if (cmd == VK_NULL_HANDLE)
    {
        VkSetMessage("RENDER：自有命令缓冲不可用（%s）", VoxVkCmd_LastFail());
        return false;
    }

    // 首帧把提交上下文固化进消息，供 C# 探针回读。
    static bool s_CtxLogged = false;
    if (!s_CtxLogged)
    {
        s_CtxLogged = true;
        VkSetMessage("RENDER 上下文：自有 primary cb=%p queue=%p family=%u",
                     (void*)cmd, (void*)c->graphicsQueue, c->queueFamilyIndex);
    }

    // 每 60 帧报一次提交链路状态，让 C# 探针能“看见”提交和 AccessQueue 是否真的在跑。
    if ((s_RenderFrame % 60) == 0)
    {
        VkSetMessage("RENDER #%llu：自提交=%d，AccessQueue 回调=%d，上次失败=%s",
                     (unsigned long long)s_RenderFrame,
                     VoxVkCmd_SubmitCount(), VoxVkCmd_QueueAccessCount(),
                     VoxVkCmd_SubmitCount() ? "无" : VoxVkCmd_LastFail());
    }

    // ---------- 2.5) 纯 fill 阳性对照（最早录，不碰任何 image） ----------
    // 它比后面所有调用都早，所以只要 read 到 0.75 就说明“命令能上 GPU”，
    // 后面再出问题只能是具体调用 / 同步 / 布局。
    //
    // 档位 20 = “只录 fill 就返回”：跳过后续所有 barrier / descriptor / TraceRays。
    //   档位 20 读到 0.75 → 自有 primary 缓冲 + 自行提交通路正常；
    //   对照：档位 21 仍往 Unity 的 secondary 缓冲里录，恒读 0.50。
    // VOXVK_SKIP_AS / VOXVK_SKIP_TLAS：加速结构（部分）不建（见 VoxVkScene.cpp），
    // TraceRays 必然读到垃圾，所以强制走“只录 fill”分支，把「自建缓冲 + AccessQueue
    // 提交 + 回读」这条链路从「加速结构构建」里隔离出来单独验证。
    const bool fillOnly = (DiagLevelEff() == 20) || VoxVk_EnvFlag("VOXVK_SKIP_AS") ||
                          VoxVk_EnvFlag("VOXVK_SKIP_TLAS");
    if (PixelProbeOn() && EnsurePixelBuf())
    {
        c->vkCmdFillBuffer(cmd, s_PixelBuf.buffer,
                           (VkDeviceSize)kPixelSlots * kPixelStride,
                           16, kFillProbeBits);
        VoxVkCmd_MemoryBarrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
        s_FillProbeFrames++;
    }
    if (fillOnly)
    {
        if (!VoxVkCmd_EndAndSubmitOwn())
        {
            VkSetMessage("RENDER(diag20)：提交失败（%s）", VoxVkCmd_LastFail());
            return false;
        }
        // 探针从 host 可见内存读，必须等 GPU 真的写完（AccessQueue 回调可能异步）。
        if (!VoxVkCmd_WaitOwn())
        {
            VkSetMessage("RENDER(diag20)：等 GPU 完成失败（%s）", VoxVkCmd_LastFail());
            return false;
        }
        return true;
    }

    // 兜底天空 cube 的内容（1×1×6 全黑）现在录进插件自有的主缓冲。
    if (!VoxVkCtx_EnsureSkyFallback(cmd))
    {
        VoxVkCmd_AbortOwn();
        VkSetMessage("RENDER：兜底天空 cube 初始化录制失败");
        return false;
    }

    // 统一把 6 张输出图拉到 GENERAL。
    // ⚠ 不能把 AccessTexture 返回的 UnityVulkanImage::layout 当已知事实：本机实测它
    // 恒为 0（VK_IMAGE_LAYOUT_UNDEFINED）。更关键的是，AccessTexture 录的布局转换是写进
    // **Unity 自己的命令缓冲**的，而那条缓冲从不被 execute（本文件顶部结论）—— 所以
    // “它已经帮我转过布局”这个前提本身就不成立。
    // oldLayout 一律用 UNDEFINED（= 不保留旧内容），这些图每帧都被完整重写。
    auto ToGeneral = [&](const UnityVulkanImage& im)
    {
        if (im.image != VK_NULL_HANDLE)
            VoxVkCmd_ImageBarrier(cmd, im.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, rtStage, wAccess);
    };
    ToGeneral(imgColor);
    ToGeneral(imgMv);
    ToGeneral(imgDepth);
    ToGeneral(imgDiff);
    ToGeneral(imgSpec);
    ToGeneral(imgNr);

    // ---------- 3) 帧常量 ----------
    VoxVkSceneGpu* sc = VoxVk_Scene();
    ++s_RenderFrame;
    const uint32_t slot = (uint32_t)(s_RenderFrame % kCbSlotCount);
    s_CbSlot = slot;

    VoxVkFrameConstants fc{};
    if (desc->invVP)    memcpy(fc.invVP,    desc->invVP,    64);
    if (desc->curVP)    memcpy(fc.curVP,    desc->curVP,    64);
    if (desc->prevVP)   memcpy(fc.prevVP,   desc->prevVP,   64);
    if (desc->cameraPos){ fc.cameraPos[0] = desc->cameraPos[0]; fc.cameraPos[1] = desc->cameraPos[1]; fc.cameraPos[2] = desc->cameraPos[2]; }
    if (desc->sunDir)   { fc.sunDir[0] = desc->sunDir[0]; fc.sunDir[1] = desc->sunDir[1]; fc.sunDir[2] = desc->sunDir[2]; }
    if (desc->sunColor) { fc.sunColor[0] = desc->sunColor[0]; fc.sunColor[1] = desc->sunColor[1]; fc.sunColor[2] = desc->sunColor[2]; }
    if (desc->skyColor) { fc.skyColor[0] = desc->skyColor[0]; fc.skyColor[1] = desc->skyColor[1]; fc.skyColor[2] = desc->skyColor[2]; }

    fc.sunDir[3]   = desc->hasSun ? 1.0f : 0.0f;
    fc.skyColor[3] = (desc->hasSkyCube && imgSky.image != VK_NULL_HANDLE) ? 1.0f : 0.0f;

    fc.toGrid[0] = (float)sc->rootMin[0];
    fc.toGrid[1] = (float)sc->rootMin[1];
    fc.toGrid[2] = (float)sc->rootMin[2];
    fc.toGrid[3] = (sc->voxelScale > 0.0f) ? (1.0f / sc->voxelScale) : 1.0f;

    fc.params0[0] = desc->jitterX;
    fc.params0[1] = desc->jitterY;
    fc.params0[2] = (float)desc->width;
    fc.params0[3] = (float)desc->height;

    fc.params1[0] = (float)desc->maxDepth;
    fc.params1[1] = (float)desc->frameIndex;
    fc.params1[2] = desc->reset ? 1.0f : 0.0f;
    fc.params1[3] = (desc->writeGuides & VOXRT_GUIDE_MOTION_DEPTH) ? 1.0f : 0.0f;

    fc.params2[0] = sc->voxelScale;
    fc.params2[1] = (float)sc->chunkCount;
    fc.params2[2] = (float)sc->emissiveCount;
    fc.params2[3] = (float)sc->emissivePower;

    fc.flags[0] = (desc->writeGuides & VOXRT_GUIDE_RR) ? 1.0f : 0.0f;
    fc.flags[1] = (float)DiagLevelEff();
    fc.flags[2] = (desc->emissiveScale > 0.0f) ? desc->emissiveScale : 1.0f;

    memcpy((uint8_t*)s_CbRing.mapped + slot * kCbStride, &fc, sizeof(fc));
    if (c->vkFlushMappedMemoryRanges)
    {
        VkMappedMemoryRange mr{ VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
        mr.memory = s_CbRing.memory;
        mr.offset = slot * kCbStride;
        mr.size   = kCbStride;
        c->vkFlushMappedMemoryRanges(c->device, 1, &mr);
    }

    // ---------- 4) 描述符 ----------
    VkDescriptorSet ds = VoxVkCtx_DescriptorSet(s_RenderFrame);
    if (ds == VK_NULL_HANDLE) { VoxVkCmd_AbortOwn(); VkSetMessage("RENDER：描述符集为空"); return false; }

    VkImageView skyView = (imgSky.image != VK_NULL_HANDLE)
        ? VoxVkCtx_ImageView(imgSky, true)
        : VoxVkCtx_SkyFallbackView();
    if (skyView == VK_NULL_HANDLE) skyView = VoxVkCtx_SkyFallbackView();

    // 格式校验（R8：RWTexture2D<float2> 绑到非 float 家族格式会让验证层报错 / 硬件未定义）
    struct ImgBinding { uint32_t bind; const UnityVulkanImage* img; const char* name; };
    const ImgBinding outImgs[6] = {
        { 8,  &imgColor, "colorRT" },
        { 9,  &imgMv,    "mvRT" },
        { 10, &imgDepth, "depthRT" },
        { 11, &imgDiff,  "diffuseAlbedoRT" },
        { 12, &imgSpec,  "specularAlbedoRT" },
        { 13, &imgNr,    "normalRoughnessRT" },
    };

    VkImageView views[6] = {};
    // 每张视图对应写入描述符时该用的 imageLayout。占位视图（空 RT）用的是天空 cubemap，
    // 它此时在 SHADER_READ_ONLY_OPTIMAL；把它写成 GENERAL 会让描述符布局与实际布局不符，
    // 属于 VUID 违规，驱动可能把整批 vkUpdateDescriptorSets 当错误丢弃。
    VkImageLayout viewLayouts[6] = {};
    for (int i = 0; i < 6; ++i)
    {
        if (outImgs[i].img->image == VK_NULL_HANDLE)
        {
            // 引导面在 SR 模式下可能是空的：不写这一路，但描述符仍需合法
            views[i] = skyView;   // 用天空视图占位（shader 不会写它）
            viewLayouts[i] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            continue;
        }
        if (!IsFloatFormat(outImgs[i].img->format))
        {
            VoxVkCmd_AbortOwn();
            VkSetMessage("RENDER：%s 格式 %d 不是 float 家族，跳过本帧", outImgs[i].name,
                         (int)outImgs[i].img->format);
            return false;
        }
        views[i] = VoxVkCtx_ImageView(*outImgs[i].img, false);
        if (views[i] == VK_NULL_HANDLE)
        {
            VoxVkCmd_AbortOwn();
            VkSetMessage("RENDER：%s 视图创建失败", outImgs[i].name);
            return false;
        }
        viewLayouts[i] = VK_IMAGE_LAYOUT_GENERAL;
    }
    if (views[0] == VK_NULL_HANDLE) { VoxVkCmd_AbortOwn(); VkSetMessage("RENDER：颜色视图为空"); return false; }

    VkDescriptorBufferInfo bufInfos[6] = {};
    const VkBuffer buffs[6] = { sc->bricks.buffer, sc->cells.buffer, sc->materials.buffer,
                                sc->emissive.buffer, sc->alias.buffer, sc->chunkTable.buffer };
    const uint32_t bindIdx[6] = { 0, 1, 2, 3, 4, 6 };
    for (int i = 0; i < 6; ++i)
    {
        bufInfos[i].buffer = buffs[i];
        bufInfos[i].offset = 0;
        bufInfos[i].range  = VK_WHOLE_SIZE;
    }

    VkDescriptorImageInfo skyInfo{};
    skyInfo.sampler     = VK_NULL_HANDLE;
    skyInfo.imageView   = skyView;
    skyInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkDescriptorImageInfo samplerInfo{};
    samplerInfo.sampler = VoxVkCtx_SkySampler();

    VkDescriptorImageInfo outInfos[6] = {};
    for (int i = 0; i < 6; ++i)
    {
        outInfos[i].imageView   = views[i];
        // 必须写实际布局，而不是 Unity 回报的 UnityVulkanImage::layout。
        // 本机实测 layout 恒为 0（VK_IMAGE_LAYOUT_UNDEFINED），而 UNDEFINED 作为
        // writes[i].imageLayout 是非法值：驱动会把这一批 vkUpdateDescriptorSets /
        // 紧随的 vkCmdBindDescriptorSets 当错误处理，整个命令缓冲的后续录制（包括
        // vkCmdFillBuffer 这种纯 API）全部被丢弃 —— 这就是之前恒读哨兵值的真凶手。
        // 所以按 viewLayouts[] 写：真 RT 是 GENERAL（ToGeneral 刚转过），占位视图是 SHADER_READ_ONLY。
        outInfos[i].imageLayout = viewLayouts[i];
    }

    VkWriteDescriptorSetAccelerationStructureKHR asWrite{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR };
    asWrite.accelerationStructureCount = 1;
    asWrite.pAccelerationStructures    = &sc->tlas;

    VkDescriptorBufferInfo cbInfo{};
    cbInfo.buffer = s_CbRing.buffer;
    cbInfo.offset = 0;
    cbInfo.range  = sizeof(VoxVkFrameConstants);

    VkWriteDescriptorSet writes[16] = {};
    uint32_t wc = 0;
    auto addBuf = [&](uint32_t bind, const VkDescriptorBufferInfo* info)
    {
        VkWriteDescriptorSet& w = writes[wc++];
        w.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet          = ds;
        w.dstBinding      = bind;
        w.descriptorCount = 1;
        w.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo     = info;
    };

    for (int i = 0; i < 6; ++i) addBuf(bindIdx[i], &bufInfos[i]);

    writes[wc].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[wc].dstSet          = ds;
    writes[wc].dstBinding      = 5;
    writes[wc].descriptorCount = 1;
    writes[wc].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    writes[wc].pImageInfo      = &skyInfo;
    ++wc;

    writes[wc].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[wc].dstSet          = ds;
    writes[wc].dstBinding      = 7;
    writes[wc].descriptorCount = 1;
    writes[wc].descriptorType  = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    writes[wc].pNext           = &asWrite;
    ++wc;

    for (int i = 0; i < 6; ++i)
    {
        writes[wc].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[wc].dstSet          = ds;
        writes[wc].dstBinding      = 8 + (uint32_t)i;
        writes[wc].descriptorCount = 1;
        writes[wc].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[wc].pImageInfo      = &outInfos[i];
        ++wc;
    }

    writes[wc].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[wc].dstSet          = ds;
    writes[wc].dstBinding      = 14;
    writes[wc].descriptorCount = 1;
    writes[wc].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLER;
    writes[wc].pImageInfo      = &samplerInfo;
    ++wc;

    writes[wc].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[wc].dstSet          = ds;
    writes[wc].dstBinding      = 15;
    writes[wc].descriptorCount = 1;
    writes[wc].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    writes[wc].pBufferInfo     = &cbInfo;
    ++wc;

    c->vkUpdateDescriptorSets(c->device, wc, writes, 0, nullptr);

    // ---------- 5) 录制 ----------
    c->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, VoxVkPipeline_Handle());

    const uint32_t dynOffset = slot * (uint32_t)kCbStride;   // 512 % 256 == 0
    c->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                               VoxVkCtx_PipelineLayout(), 0, 1, &ds, 1, &dynOffset);

    VoxVkCmd_MemoryBarrier(cmd,
        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, VK_ACCESS_UNIFORM_READ_BIT);

    const VoxVkStridedRegion rg = VoxVkPipeline_RaygenRegion();
    const VoxVkStridedRegion ms = VoxVkPipeline_MissRegion();
    const VoxVkStridedRegion ht = VoxVkPipeline_HitRegion();

    VkStridedDeviceAddressRegionKHR rgR{ rg.deviceAddress, rg.stride, rg.size };
    VkStridedDeviceAddressRegionKHR msR{ ms.deviceAddress, ms.stride, ms.size };
    VkStridedDeviceAddressRegionKHR htR{ ht.deviceAddress, ht.stride, ht.size };
    VkStridedDeviceAddressRegionKHR clR{};

    uint32_t w = (uint32_t)(desc->width  > 0 ? desc->width  : 1);
    uint32_t h = (uint32_t)(desc->height > 0 ? desc->height : 1);
    if (VoxVk_DiagMaxDim() > 0 && VoxVk_DiagMaxDim() < w) w = VoxVk_DiagMaxDim();
    if (VoxVk_DiagMaxDim() > 0 && VoxVk_DiagMaxDim() < h) h = VoxVk_DiagMaxDim();

    const int diag = DiagLevelEff();
    // 档位 3：**纯 API 阳性对照**——完全不碰 shader，直接往 colorRT 清品红，
    // 再走同一条像素回读。它非零 → copy / 布局 / host 读回全部正常，
    // 问题在“shader 没写进去”；它也是零 → 问题在回读手端本身。
    const bool clearControl = (diag == 3);

    if (clearControl)
    {
        VoxVkCmd_ImageBarrier(cmd, imgColor.image, VK_IMAGE_LAYOUT_GENERAL,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              rtStage, wAccess,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

        VkClearColorValue magenta{};
        magenta.float32[0] = 1.0f;
        magenta.float32[2] = 1.0f;
        magenta.float32[3] = 1.0f;
        VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        c->vkCmdClearColorImage(cmd, imgColor.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                &magenta, 1, &range);
    }
    else
    {
        c->vkCmdTraceRaysKHR(cmd, &rgR, &msR, &htR, &clR, w, h, 1);

        // traceRays 写的是 STORAGE_IMAGE（UAV）。Unity 之后要用这些图做合成 / 回读，
        // 全部走别的 pipeline（copy、color attachment、compute 采样）；
        // 不给一条 SHADER_WRITE → ALL 的屏障，写入对它们不可见，实测就是“回读全黑”。
        VoxVkCmd_MemoryBarrier(cmd,
            VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }

    // ---------- 6) 像素回读探针（Vlk_LastPixel 取用，与 Unity 回读回路无关） ----------
    // 本帧是否录了回读：末尾的“等围栏”只为它服务，没录就绝不能等。
    bool recordedPixelCopy = false;
    if (PixelProbeOn() && EnsurePixelBuf())
    {
        if ((imgColor.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) == 0)
        {
            if (!s_PixelWarned)
            {
                s_PixelWarned = true;
                VkSetMessage("RENDER：colorRT 无 TRANSFER_SRC usage(0x%x)，像素回读参考信号不可用",
                             (unsigned)imgColor.usage);
            }
        }
        else
        {
            // 槽号用插件自己的计数器（不能依赖 Unity 的 currentFrameNumber，见上方变量处注释）
            s_PixelSlot = s_PixelWriteCursor % kPixelSlots;
            ++s_PixelWriteCursor;

            const uint32_t xs[kPixelCount] = { 0, w - 1, 0, w / 2 };
            const uint32_t ys[kPixelCount] = { 0, 0, h - 1, h / 2 };

            VkBufferImageCopy copies[kPixelCount]{};
            for (uint32_t i = 0; i < kPixelCount; ++i)
            {
                copies[i].bufferOffset = (VkDeviceSize)s_PixelSlot * kPixelStride + i * 16;
                copies[i].bufferRowLength = 0;
                copies[i].bufferImageHeight = 0;
                copies[i].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                copies[i].imageSubresource.mipLevel = 0;
                copies[i].imageSubresource.baseArrayLayer = 0;
                copies[i].imageSubresource.layerCount = 1;
                copies[i].imageOffset.x = (int32_t)xs[i];
                copies[i].imageOffset.y = (int32_t)ys[i];
                copies[i].imageOffset.z = 0;
                copies[i].imageExtent.width  = 1;
                copies[i].imageExtent.height = 1;
                copies[i].imageExtent.depth  = 1;
            }

            // GPU 侧第二道自证：先用 vkCmdFillBuffer（纯 API，不碰 image）把这一槽
            // 填成 0.25f，随后的 copy 会覆盖 4 个像素位置。三态判定：
            //   读到 0.50 → 命令缓冲根本没提交（连 fill 都没执行）
            //   读到 0.25 → 命令提交了，但 image→buffer 的 copy 没生效
            //   其它          → 整条链正常，值就是画面像素
            // host 读写通路本身已被哨兵值 0.50 证明过了，不必再测。
            c->vkCmdFillBuffer(cmd, s_PixelBuf.buffer,
                               (VkDeviceSize)s_PixelSlot * kPixelStride,
                               kPixelStride, 0x3E800000u /* 0.25f */);

            VoxVkCmd_MemoryBarrier(cmd,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

            // 显式走 GENERAL → TRANSFER_SRC_OPTIMAL → copy → GENERAL，
            // 不把任何“请求的 layout”当已知事实（见前面 imgColor.layout 处的注释）。
            const VkImageLayout srcLayout = clearControl
                ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
            const VkPipelineStageFlags srcStage = clearControl
                ? VK_PIPELINE_STAGE_TRANSFER_BIT : rtStage;
            const VkAccessFlags srcAccess = clearControl
                ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_SHADER_WRITE_BIT;

            VoxVkCmd_ImageBarrier(cmd, imgColor.image, srcLayout,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  srcStage, srcAccess,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);

            c->vkCmdCopyImageToBuffer(cmd, imgColor.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                      s_PixelBuf.buffer, kPixelCount, copies);

            VoxVkCmd_ImageBarrier(cmd, imgColor.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  VK_IMAGE_LAYOUT_GENERAL,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);

            VoxVkCmd_MemoryBarrier(cmd,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);

            s_PixelAtX = xs[kPixelCount - 1];
            s_PixelAtY = ys[kPixelCount - 1];
            s_PixelFrames++;
            recordedPixelCopy = true;
        }
    }

    // 诊断：确认“派发真的录进去了”以及“Unity 句柄 → VkImage”的映射是否如预期。
    //   usage 里若没有 STORAGE_BIT，就说明 RT 没带 enableRandomWrite（写入会被丢弃）。
    //   handle 与 image 不相等是正常的（Unity 可能做了一层间接），但两者必须同时非空。
    if (diag >= 1)
    {
        VkSetMessage("RENDER 完成：traceRays %ux%u colorHandle=%p image=%p fmt=%d usage=0x%x "
                     "layout=%d extent=%ux%ux%u samples=%d mip=%d layers=%d",
                     w, h, desc->colorRT, (void*)imgColor.image,
                     (int)imgColor.format, (unsigned)imgColor.usage,
                     (int)imgColor.layout, imgColor.extent.width, imgColor.extent.height,
                     imgColor.extent.depth, (int)imgColor.samples, imgColor.mipCount, imgColor.layers);
    }

    // ---------- 7) 结束录制 + 提交 + 等 GPU 完成 ----------
    // 自有 primary 缓冲只有真的提交了才会执行（Unity 不会替我们提交）。
    if (!VoxVkCmd_EndAndSubmitOwn())
    {
        VkSetMessage("RENDER：命令缓冲提交失败（%s）", VoxVkCmd_LastFail());
        return false;
    }

    // ⚠ 只有“本帧真的录了 image→buffer 回读”才等围栏。
    // 以前这里是无条件等：等于每帧把 CPU 钉在 GPU 完成上，CPU 录制与 GPU 执行
    // 完全不重叠，Play 模式下一开就发卡（用户实测反馈“比较卡”就是这个）。
    // 不等围栏不会破坏顺序：提交走的是同一条 graphicsQueue，AccessQueue 的
    // flush=true 会先把 Unity 本帧已录的命令提交掉，Unity 之后的合成本就排在我们后面。
    if (recordedPixelCopy && !VoxVkCmd_WaitOwn())
    {
        VkSetMessage("RENDER：等 GPU 完成失败（%s）", VoxVkCmd_LastFail());
        return false;
    }

    return true;
}
