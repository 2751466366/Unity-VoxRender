// ============================================================================
//  VoxNgx.cpp — NGX Vulkan：DLSS-SR（SuperSampling）与 DLSS-RR（RayReconstruction）
//
//  导出 DLSS_* 5 个（契约见 DLSSPluginAPI.h）。
//
//  初始化顺序（顺序错了就拿到 FAIL_FeatureNotSupported）：
//    ① 拦截层已经拿到 instance / physicalDevice / device / GIPA / GDPA
//    ② vkCreateDevice 之前的扩展需求由 VoxVkHook 的扩展名单合并
//    ③ vkCreateDevice 成功后 → NVSDK_NGX_VULKAN_Init_Ext2
//    ④ GetCapabilityParameters → 查 SuperSampling.Available
//    ⑤ DLSS_EVENT_CREATE_FEATURE → 分配 scratch + CreateFeature1
//    ⑥ DLSS_EVENT_EVALUATE → EvaluateFeature（在 Unity 当前命令缓冲里）
//
//  ⚠ NGX Vulkan 的资源不是裸指针，而是（imageView, image, subresourceRange,
//    format, w, h）打包出来的 NVSDK_NGX_Resource_VK（NVSDK_NGX_Create_ImageView_Resource_VK）。
//    因此 Vulkan 侧对每个输入纹理都要额外持有 VkImageView（走 VoxVkCtx_ImageView 缓存）。
// ============================================================================

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif

#include "VoxVkShared.h"
#include "VoxVkProbe.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#ifndef VOXVK_WITH_NGX
#define VOXVK_WITH_NGX 1
#endif

#if VOXVK_WITH_NGX
#include "nvsdk_ngx.h"
#include "nvsdk_ngx_vk.h"
#include "nvsdk_ngx_params.h"
#include "nvsdk_ngx_helpers.h"
#include "nvsdk_ngx_helpers_vk.h"          // NGX_VULKAN_CREATE_DLSS_EXT1（SR）
// DLSS-D(RR) 的参数常量与枚举（DLSS_Denoise_Mode / Roughness_Mode / Use_HW_Depth / GBuffer_*）
// 不在 nvsdk_ngx_defs.h 里，必须显式包含这个自包含头。
#include "nvsdk_ngx_defs_dlssd.h"
#include "nvsdk_ngx_helpers_dlssd_vk.h"   // NGX_VULKAN_CREATE_DLSSD_EXT1（RR）
#endif

static int         s_State = DLSS_STATE_NOT_INITIALIZED;
static char        s_Msg[512] = {};
static void*       s_Feature = nullptr;      // NVSDK_NGX_Handle*
static int         s_Mode = 0;               // 0 = SR, 1 = RR
static uint32_t    s_InW = 0, s_InH = 0, s_OutW = 0, s_OutH = 0;
static VkBufferObj s_Scratch;
static bool        s_NgxInitialized = false;

static void NgxMsg(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vsnprintf(s_Msg, sizeof(s_Msg), fmt, args);
    s_Msg[sizeof(s_Msg) - 1] = '\0';
    va_end(args);
    OutputDebugStringA("[VoxVk-ngx] ");
    OutputDebugStringA(s_Msg);
    OutputDebugStringA("\n");

    // 同时镜像到插件消息通道：OutputDebugString 只有在调试器挂着时看得到，
    // 而 NGX 的失败原因（Init / CreateFeature / Evaluate）必须能从 Unity 日志里查到。
    VkSetMessage("[NGX] %s", s_Msg);
}

int  VoxNgx_State()        { return s_State; }
const char* VoxNgx_Message() { return s_Msg; }

#if VOXVK_WITH_NGX

static NVSDK_NGX_Parameter* s_CapParams = nullptr;

static bool NgxOk(NVSDK_NGX_Result r, const char* what)
{
    if (r == NVSDK_NGX_Result_Success) return true;
    const wchar_t* str = GetNGXResultAsString(r);
    NgxMsg("%s 失败: 0x%08x (%ls)", what, (unsigned)r, str ? str : L"?");
    return false;
}

bool VoxNgx_Init(const DLSSInitData* data)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) { NgxMsg("NGX Init：设备上下文未就绪"); s_State = DLSS_STATE_INIT_FAILED; return false; }
    if (s_NgxInitialized) return true;

    const unsigned long long appId = (data && data->appId) ? data->appId : 0x564F5852454E4445ull; // "VOXRENDE"
    const wchar_t* path = (data && data->appDataPath) ? data->appDataPath : L".";

    // ⚠ NVSDK_NGX_VULKAN_Init_Ext2 只在定义了 NGX_SNIPPET_BUILD 时才声明（见 nvsdk_ngx_vk.h L170），
    //   常规集成走 NVSDK_NGX_VULKAN_Init(GIPA, GDPA, FeatureCommonInfo, Version) 这一支，
    //   语义完全等同：同样是我们提供 GIPA/GDPA，NGX 不自己加载 loader。
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_Init(
        appId, path,
        c->instance, c->physicalDevice, c->device,
        c->gipa, c->gdpa,
        nullptr,                     // InFeatureInfo：不额外指定 feature DLL 搜索路径
        NVSDK_NGX_Version_API);
    if (!NgxOk(r, "NVSDK_NGX_VULKAN_Init"))
    {
        s_State = DLSS_STATE_INIT_FAILED;
        return false;
    }
    s_NgxInitialized = true;

    if (!NgxOk(NVSDK_NGX_VULKAN_GetCapabilityParameters(&s_CapParams),
               "GetCapabilityParameters"))
    {
        s_State = DLSS_STATE_INIT_FAILED;
        return false;
    }

    int dlssAvailable = 0;
    s_CapParams->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &dlssAvailable);
    if (!dlssAvailable)
    {
        NgxMsg("驱动不支持 SuperSampling（需要 RTX + 较新驱动 + nvngx_dlss.dll）");
        s_State = DLSS_STATE_INIT_FAILED;
        return false;
    }

    s_State = DLSS_STATE_INIT_SUCCEEDED;
    NgxMsg("NGX Vulkan 初始化成功");
    VoxVk_Globals()->ngxReady = true;
    return true;
}

void VoxNgx_Shutdown()
{
    VoxNgx_ReleaseFeature();
    if (s_NgxInitialized)
    {
        NVSDK_NGX_VULKAN_Shutdown1(VoxVk_Device()->device);
        s_NgxInitialized = false;
    }
    s_CapParams = nullptr;
    s_State = DLSS_STATE_NOT_INITIALIZED;
    VoxVk_Globals()->ngxReady = false;
}

void VoxNgx_ReleaseFeature()
{
    if (s_Feature)
    {
        NVSDK_NGX_Handle* h = (NVSDK_NGX_Handle*)s_Feature;
        NVSDK_NGX_VULKAN_ReleaseFeature(h);
        s_Feature = nullptr;
    }
    VoxVkBuf_Destroy(s_Scratch);
    if (s_State == DLSS_STATE_FEATURE_READY) s_State = DLSS_STATE_INIT_SUCCEEDED;
}

bool VoxNgx_CreateFeature(const DLSSCreateData* d, VkCommandBuffer cmd)
{
    if (!s_NgxInitialized || !s_CapParams) { NgxMsg("CreateFeature：NGX 未初始化"); return false; }
    if (!d || d->inputWidth == 0 || d->outputWidth == 0) { NgxMsg("CreateFeature：参数非法"); return false; }

    VoxNgx_ReleaseFeature();

    s_Mode = (d->mode == 1) ? 1 : 0;
    s_InW  = d->inputWidth;  s_InH  = d->inputHeight;
    s_OutW = d->outputWidth; s_OutH = d->outputHeight;

    const NVSDK_NGX_Feature feature = (s_Mode == 1)
        ? NVSDK_NGX_Feature_RayReconstruction
        : NVSDK_NGX_Feature_SuperSampling;

    // 先按目标尺寸算 scratch。
    // ⚠ 类型必须与官方 helper 内部一致（Width/Height/OutWidth/OutHeight 是 SetUI，
    //    PerfQualityValue / Feature_Create_Flags 是 SetI）：类型错了会拿到
    //    FAIL_InvalidParameter，不报原因。
    s_CapParams->Set(NVSDK_NGX_Parameter_Width,    (unsigned int)s_InW);
    s_CapParams->Set(NVSDK_NGX_Parameter_Height,   (unsigned int)s_InH);
    s_CapParams->Set(NVSDK_NGX_Parameter_OutWidth, (unsigned int)s_OutW);
    s_CapParams->Set(NVSDK_NGX_Parameter_OutHeight,(unsigned int)s_OutH);
    s_CapParams->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int)d->perfQuality);
    s_CapParams->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, (int)d->featureFlags);

    size_t scratchSize = 0;
    if (!NgxOk(NVSDK_NGX_VULKAN_GetScratchBufferSize(feature, s_CapParams, &scratchSize),
               "GetScratchBufferSize"))
    {
        s_State = DLSS_STATE_FEATURE_FAILED;
        return false;
    }
    if (scratchSize > 0)
    {
        s_Scratch = VoxVkBuf_Create((VkDeviceSize)scratchSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false);
        if (s_Scratch.buffer == VK_NULL_HANDLE)
        {
            NgxMsg("CreateFeature：scratch 缓冲创建失败 (%zu 字节)", scratchSize);
            s_State = DLSS_STATE_FEATURE_FAILED;
            return false;
        }
    }

    if (s_Scratch.buffer)
    {
        s_CapParams->Set(NVSDK_NGX_Parameter_Scratch, (void*)s_Scratch.buffer);
        s_CapParams->Set(NVSDK_NGX_Parameter_Scratch_SizeInBytes, (unsigned long long)scratchSize);
    }

    // 参数设置交给 SDK 官方 Vulkan helper（NGX_VULKAN_CREATE_DLSS[D]_EXT1）。
    // ⚠ 不要手写参数表：手写版曾漏掉 DLSS_Enable_Output_Subrects，导致 RR 的
    //    CreateFeature1 直接返回 0xbad00005 (InvalidParameter)，而错误信息里
    //    完全看不出是哪个参数 —— 官方 helper 的字段列表就是权威清单。
    NVSDK_NGX_Handle* handle = nullptr;
    NVSDK_NGX_Result   r      = NVSDK_NGX_Result_Success;
    const VkDevice     dev    = VoxVk_Device()->device;

    if (s_Mode == 1)
    {
        NVSDK_NGX_DLSSD_Create_Params p{};
        p.InDenoiseMode          = NVSDK_NGX_DLSS_Denoise_Mode_DLUnified;
        p.InRoughnessMode        = (d->roughnessMode == 1) ? NVSDK_NGX_DLSS_Roughness_Mode_Packed
                                                          : NVSDK_NGX_DLSS_Roughness_Mode_Unpacked;
        p.InUseHWDepth           = NVSDK_NGX_DLSS_Depth_Type_HW;   // 输出即 HW depth（非反转）
        p.InWidth                = s_InW;
        p.InHeight               = s_InH;
        p.InTargetWidth          = s_OutW;
        p.InTargetHeight         = s_OutH;
        p.InPerfQualityValue     = (NVSDK_NGX_PerfQuality_Value)d->perfQuality;
        // RR 强制要求声明 MV 位于渲染分辨率（MVLowRes）
        p.InFeatureCreateFlags   = (int)d->featureFlags | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
        p.InEnableOutputSubrects = false;

        // DLAA 档固定 preset D（transformer 模型）；1/2/3 是已移除的 preset A/B/C，勿用。
        // 用 unsigned 重载（与 helper 内部 SetUI 一致，避免参数表类型不匹配）
        s_CapParams->Set(NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_DLAA,
                         static_cast<unsigned int>(NVSDK_NGX_RayReconstruction_Hint_Render_Preset_D));

        r = NGX_VULKAN_CREATE_DLSSD_EXT1(dev, cmd, 0, 0, &handle, s_CapParams, &p);
    }
    else
    {
        NVSDK_NGX_DLSS_Create_Params p{};
        p.Feature.InWidth            = s_InW;
        p.Feature.InHeight           = s_InH;
        p.Feature.InTargetWidth      = s_OutW;
        p.Feature.InTargetHeight     = s_OutH;
        p.Feature.InPerfQualityValue = (NVSDK_NGX_PerfQuality_Value)d->perfQuality;
        p.InFeatureCreateFlags       = (int)d->featureFlags;
        p.InEnableOutputSubrects     = false;

        r = NGX_VULKAN_CREATE_DLSS_EXT1(dev, cmd, 0, 0, &handle, s_CapParams, &p);
    }

    if (!NgxOk(r, s_Mode == 1 ? "NGX_VULKAN_CREATE_DLSSD_EXT1"
                              : "NGX_VULKAN_CREATE_DLSS_EXT1"))
    {
        VoxVkBuf_Destroy(s_Scratch);
        s_State = DLSS_STATE_FEATURE_FAILED;
        return false;
    }

    s_Feature = handle;
    s_State = DLSS_STATE_FEATURE_READY;
    NgxMsg("%s 就绪: %ux%u → %ux%u", s_Mode ? "DLSS-RR" : "DLSS-SR", s_InW, s_InH, s_OutW, s_OutH);
    return true;
}

// 把 Unity 纹理包成 NGX 的 ImageView 资源
struct NgxImg
{
    NVSDK_NGX_Resource_VK res{};
    bool valid = false;
};

static NgxImg WrapTexture(IUnityGraphicsVulkanV2* vk, void* tex,
                          uint32_t w, uint32_t h, bool readWrite)
{
    NgxImg out{};
    if (!tex || w == 0 || h == 0) return out;

    UnityVulkanImage img{};
    if (!vk->AccessTexture(tex, UnityVulkanWholeImage, VK_IMAGE_LAYOUT_GENERAL,
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                           readWrite ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT,
                           kUnityVulkanResourceAccess_PipelineBarrier, &img))
        return out;
    if (img.image == VK_NULL_HANDLE) return out;

    VkImageView view = VoxVkCtx_ImageView(img, false);
    if (view == VK_NULL_HANDLE) return out;

    VkImageSubresourceRange range{
        img.aspect ? img.aspect : VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    out.res   = NVSDK_NGX_Create_ImageView_Resource_VK(view, img.image, range, img.format, w, h, readWrite);
    out.valid = true;
    return out;
}

bool VoxNgx_Evaluate(const DLSSEvalData* d)
{
    if (s_State != DLSS_STATE_FEATURE_READY || !s_Feature || !d)
    {
        NgxMsg("Evaluate：feature 未就绪");
        return false;
    }
    VoxVkGlobal* g = VoxVk_Globals();
    IUnityGraphicsVulkanV2* vk = g->vk;
    if (!vk) return false;

    const uint32_t inW  = d->subrectWidth  ? d->subrectWidth  : s_InW;
    const uint32_t inH  = d->subrectHeight ? d->subrectHeight : s_InH;

    // ⚠ 全部 AccessTexture 必须在取 CommandRecordingState 之前完成（R5）
    NgxImg color = WrapTexture(vk, d->color,          inW,  inH,  false);
    NgxImg mv    = WrapTexture(vk, d->motionVectors,  inW,  inH,  false);
    NgxImg depth = WrapTexture(vk, d->depth,          inW,  inH,  false);
    NgxImg out   = WrapTexture(vk, d->output,         s_OutW, s_OutH, true);

    NgxImg diff{}, spec{}, norm{};
    if (s_Mode == 1)
    {
        diff = WrapTexture(vk, d->diffuseAlbedo,  inW, inH, false);
        spec = WrapTexture(vk, d->specularAlbedo, inW, inH, false);
        norm = WrapTexture(vk, d->normals,        inW, inH, false);
    }

    if (!color.valid || !mv.valid || !depth.valid || !out.valid)
    {
        NgxMsg("Evaluate：输入纹理访问失败 (color=%d mv=%d depth=%d out=%d)",
               color.valid, mv.valid, depth.valid, out.valid);
        return false;
    }

    UnityVulkanRecordingState rs{};
    if (!vk->CommandRecordingState(&rs, kUnityVulkanGraphicsQueueAccess_DontCare) ||
        rs.commandBuffer == VK_NULL_HANDLE)
    {
        NgxMsg("Evaluate：CommandRecordingState 不可用");
        return false;
    }

    NVSDK_NGX_Parameter* p = s_CapParams;
    p->Set(NVSDK_NGX_Parameter_Color,         (void*)&color.res);
    p->Set(NVSDK_NGX_Parameter_MotionVectors, (void*)&mv.res);
    p->Set(NVSDK_NGX_Parameter_Depth,         (void*)&depth.res);
    p->Set(NVSDK_NGX_Parameter_Output,        (void*)&out.res);

    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, d->jitterX);
    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, d->jitterY);
    p->Set(NVSDK_NGX_Parameter_Reset, d->reset ? 1 : 0);
    p->Set(NVSDK_NGX_Parameter_MV_Scale_X, d->mvScaleX != 0.0f ? d->mvScaleX : 1.0f);
    p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, d->mvScaleY != 0.0f ? d->mvScaleY : 1.0f);

    if (s_Mode == 1)
    {
        if (!diff.valid || !spec.valid || !norm.valid)
        {
            NgxMsg("Evaluate：RR 引导面缺失 (diff=%d spec=%d norm=%d)",
                   diff.valid, spec.valid, norm.valid);
            return false;
        }
        // ⚠ 引导面的 key 名是 RR 最容易错的一处，实测错过一次：
        //    漫反射/高光反照率必须用 "DLSS.Input.DiffuseAlbedo" / "DLSS.Input.SpecularAlbedo"
        //    （即 NVSDK_NGX_Parameter_DiffuseAlbedo / _SpecularAlbedo，与官方
        //    NGX_VULKAN_EVALUATE_DLSSD_EXT 的映射逐字一致）。
        //    写成 GBuffer_DiffuseAlbedo / GBuffer_SpecularAlbedo（"GBuffer.DiffuseAlbedo"）
        //    不会报参数错误，而是 EvaluateFeature 返回 0xBAD0000A (FAIL_MissingInput)，
        //    因为 NGX 根本在参数表里找不到它要的那两个 key。
        // 法线是 GBuffer 语义，Key 就是 "GBuffer.Normals"。
        p->Set(NVSDK_NGX_Parameter_DiffuseAlbedo,    (void*)&diff.res);
        p->Set(NVSDK_NGX_Parameter_SpecularAlbedo,   (void*)&spec.res);
        p->Set(NVSDK_NGX_Parameter_GBuffer_Normals,  (void*)&norm.res);
    }

    const NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_EvaluateFeature(
        rs.commandBuffer, (NVSDK_NGX_Handle*)s_Feature, p, nullptr);
    if (r != NVSDK_NGX_Result_Success)
    {
        NgxMsg("EvaluateFeature 失败: 0x%08x", (unsigned)r);
        s_State = DLSS_STATE_FEATURE_FAILED;
        return false;
    }
    return true;
}

int VoxNgx_Optimal(int outWidth, int outHeight, int perfQuality, int* outW, int* outH)
{
    if (outW) *outW = outWidth;
    if (outH) *outH = outHeight;
    if (!s_NgxInitialized || !s_CapParams) return -1;

    // ⚠ 不要手写 Set(Width/Height/PerfQuality) + Get(OutWidth/OutHeight)：
    //   OutWidth/OutHeight 是**输出**分辨率，直接 Get 回来就是原样传进去的值，
    //   实测 1920x1080 + Performance 得到“推荐渲染分辨率 1920x1080”，显然是错的。
    //   官方辅助函数 NGX_DLSS_GET_OPTIMAL_SETTINGS 才会真正算出渲染分辨率。
    unsigned int optW = 0, optH = 0, maxW = 0, maxH = 0, minW = 0, minH = 0;
    float sharpness = 0.0f;
    const NVSDK_NGX_Result r = NGX_DLSS_GET_OPTIMAL_SETTINGS(
        s_CapParams,
        (unsigned int)outWidth, (unsigned int)outHeight,
        (NVSDK_NGX_PerfQuality_Value)perfQuality,
        &optW, &optH, &maxW, &maxH, &minW, &minH, &sharpness);
    if (NVSDK_NGX_FAILED(r))
    {
        NgxMsg("GetOptimalSettings 失败: 0x%08x", (unsigned)r);
        return -3;
    }

    if (outW) *outW = (int)optW;
    if (outH) *outH = (int)optH;
    return 0;
}

int VoxNgx_RrAvailable()
{
    if (!s_NgxInitialized || !s_CapParams) return -1;

    // RR（DLSS-D）的可用性挂在能力参数的 SuperSamplingDenoising_Available 上。
    // 以前这里拿 RayReconstruction 的 scratch buffer 大小去猜，驱动不认时恒报 0，
    // 无法区分“真的不支持”与“我们查错了”。
    int v = 0;
    const NVSDK_NGX_Result r = NVSDK_NGX_Parameter_GetI(
        s_CapParams, NVSDK_NGX_Parameter_SuperSamplingDenoising_Available, &v);
    if (NVSDK_NGX_FAILED(r))
    {
        NgxMsg("RRAvailable：GetI 失败 0x%08x", (unsigned)r);
        return 0;
    }
    NgxMsg("RRAvailable: %d（需要 nvngx_dlssd.dll 在搜索路径里）", v);
    return v ? 1 : 0;
}

#else   // VOXVK_WITH_NGX == 0：无 NGX 的降级实现（保证导出集不变）

bool VoxNgx_Init(const DLSSInitData*)            { s_State = DLSS_STATE_INIT_FAILED; NgxMsg("编译时未启用 NGX"); return false; }
void VoxNgx_Shutdown()                          { s_State = DLSS_STATE_NOT_INITIALIZED; }
void VoxNgx_ReleaseFeature()                    { }
bool VoxNgx_CreateFeature(const DLSSCreateData*, VkCommandBuffer) { return false; }
bool VoxNgx_Evaluate(const DLSSEvalData*)        { return false; }
int  VoxNgx_Optimal(int w, int h, int, int* ow, int* oh) { if (ow) *ow = w; if (oh) *oh = h; return -1; }
int  VoxNgx_RrAvailable()                        { return -1; }

#endif
