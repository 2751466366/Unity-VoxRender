// ============================================================================
//  VoxVkPlugin.cpp — Unity 生命周期 + 设备事件 + 事件分发 + C 导出
//
//  导出集：
//    - RT_* 5 个（与 C# 侧 VoxRTInterop.cs 一一对应）
//    - DLSS_* 5 个（Vulkan 下 RT 与 DLSS 合成一个 DLL，因为两者都必须在
//      vkCreateDevice 的那一刻注入 device extension + feature 链）
//    - UnityPluginLoad / UnityPluginUnload
//    - Vlk_ProbeResult / Vlk_ProbeSetLogPath（拦截探针，见 VoxVkProbe.h）
//
//  事件分发语义：SetMessage 写最近一次诊断字符串，s_State 只在**本文件**里改，
//  其余模块靠返回值表达成败。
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

// ============================================================================
//  全局状态
// ============================================================================
static VoxVkGlobal s_Global;
static IUnityGraphics* s_Graphics = nullptr;

VoxVkGlobal* VoxVk_Globals() { return &s_Global; }

void VkSetMessage(const char* fmt, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    buf[sizeof(buf) - 1] = '\0';

    {
        std::lock_guard<std::mutex> lock(s_Global.msgLock);
        memcpy(s_Global.msg, buf, sizeof(buf));
    }
    OutputDebugStringA("[VoxVk] ");
    OutputDebugStringA(buf);
    OutputDebugStringA("\n");
}

const char* VkGetMessage()
{
    // 返回内部静态缓冲，调用方立即拷走，不做生命周期管理。
    return s_Global.msg;
}

// ============================================================================
//  派发追踪（纯排查用）
//  设置环境变量 VOXVK_TRACE=1 后，每个到达插件的事件都追加一行到
//  %TEMP%\voxvk_events.log。用途：区分两种完全不同的失败——
//    Unity 根本没派发事件   vs   派发了但处理函数提前返回。
//  默认关闭（不读环境变量以外的任何东西，不产生 IO）。
// ============================================================================
void VkTraceEvent(const char* tag, int code)
{
    static int enabled = -1;
    if (enabled < 0)
    {
        char v[8] = {};
        DWORD n = GetEnvironmentVariableA("VOXVK_TRACE", v, sizeof(v));
        enabled = (n > 0 && v[0] != '0') ? 1 : 0;
    }
    if (!enabled) return;

    char dir[MAX_PATH] = {};
    if (GetTempPathA(MAX_PATH, dir) == 0) return;
    char path[MAX_PATH * 2] = {};
    if (snprintf(path, sizeof(path), "%svoxvk_events.log", dir) <= 0) return;

    FILE* f = nullptr;
    if (fopen_s(&f, path, "a") != 0 || !f) return;
    fprintf(f, "[%8lu] tid=%5lu %s (%d / 0x%08x)\n",
            (unsigned long)GetTickCount(), (unsigned long)GetCurrentThreadId(), tag, code, code);
    fclose(f);
}

// ============================================================================
//  vox_vk.cfg：<DLL 目录>\vox_vk.cfg
//    level=<0..15>   诊断档位（shader 里 flags.y）
//    dim=<整数>      诊断最大边长
//  计划第 5 节：验证层与诊断开关默认关闭，避免性能影响
// ============================================================================
static void LoadDiagConfig()
{
    static bool loaded = false;
    if (loaded) return;
    loaded = true;

    HMODULE hSelf = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&LoadDiagConfig), &hSelf) || !hSelf)
        return;

    wchar_t dllPath[MAX_PATH] = {};
    if (GetModuleFileNameW(hSelf, dllPath, MAX_PATH) == 0) return;
    wchar_t* slash = wcsrchr(dllPath, L'\\');
    if (!slash) return;
    *(slash + 1) = L'\0';

    wchar_t cfgPath[MAX_PATH] = {};
    if (swprintf_s(cfgPath, MAX_PATH, L"%svox_vk.cfg", dllPath) <= 0) return;

    FILE* f = nullptr;
    if (_wfopen_s(&f, cfgPath, L"r") != 0 || !f) return;

    char line[256];
    while (fgets(line, sizeof(line), f))
    {
        int v = 0;
        if (sscanf_s(line, "level=%d", &v) == 1)
            s_Global.diagLevel = (v < 0) ? 0 : (v > 15 ? 15 : v);
        else if (sscanf_s(line, "dim=%d", &v) == 1)
            s_Global.diagMaxDim = (v > 0) ? (uint32_t)v : 0u;
    }
    fclose(f);

    if (s_Global.diagLevel || s_Global.diagMaxDim)
        VkSetMessage("vox_vk.cfg: level=%d dim=%u", s_Global.diagLevel, s_Global.diagMaxDim);
}

int      VoxVk_DiagLevel()  { return s_Global.diagLevel; }
uint32_t VoxVk_DiagMaxDim() { return s_Global.diagMaxDim; }

// ============================================================================
//  事件处理
// ============================================================================
// 取一条**插件自有**的 primary 命令缓冲。
//
// ⚠ 这里曾经调 IUnityGraphicsVulkanV2::CommandRecordingState，拿 Unity 当前那条
//   命令缓冲来录。实测失败链（详见 VoxVkContext.cpp 里“插件自有命令缓冲”一节）：
//   Unity 2022.3 交出来的是 **secondary** 缓冲，且从不 vkCmdExecuteCommands 它，
//   于是插件录的一切（连 vkCmdBuildAccelerationStructuresKHR 也不例外）都不上 GPU ——
//   连 vkCmdFillBuffer 写 host 可见内存都读不到结果。
//   现在改成自建 primary + 自行提交，函数返回时 GPU 侧已经完成。
static bool AcquireCommandBuffer(VkCommandBuffer* out, const char* what)
{
    if (!s_Global.vk)
    {
        VkSetMessage("%s：IUnityGraphicsVulkanV2 为空", what);
        return false;
    }
    const VkCommandBuffer cmd = VoxVkCmd_BeginOwn();
    if (cmd == VK_NULL_HANDLE)
    {
        VkSetMessage("%s：自有命令缓冲不可用（%s）", what, VoxVkCmd_LastFail());
        return false;
    }
    *out = cmd;
    return true;
}

static void HandleInit(const RTInitData* data)
{
    if (!VoxVk_RtAvailable())
    {
        s_Global.state.store(RT_STATE_INIT_FAILED, std::memory_order_release);
        VkSetMessage("INIT 失败：设备不具备 Vulkan 光追能力（见 %%TEMP%%\\voxvk_probe.log）");
        return;
    }
    if (!s_Global.vk)
    {
        s_Global.state.store(RT_STATE_INIT_FAILED, std::memory_order_release);
        VkSetMessage("INIT 失败：当前不是 Vulkan 后端");
        return;
    }

    LoadDiagConfig();

    if (!VoxVkCtx_Init(s_Global.vk))
    {
        s_Global.state.store(RT_STATE_INIT_FAILED, std::memory_order_release);
        return;
    }

    // shaderPath 一律传 null → 回落到 DLL 同目录的 voxel_pathtracing.spv
    const wchar_t* spvPath = (data && data->shaderPath) ? data->shaderPath : nullptr;
    if (!VoxVkPipeline_Create(spvPath))
    {
        s_Global.state.store(RT_STATE_INIT_FAILED, std::memory_order_release);
        return;
    }

    s_Global.state.store(RT_STATE_INIT_SUCCEEDED, std::memory_order_release);
    VkSetMessage("INIT 成功：Vulkan RT 就绪，SPV=%s", spvPath ? "指定路径" : "DLL 同目录");
}

static void HandleBuildScene(const RTSceneDesc* desc)
{
    if (!desc)
    {
        VkSetMessage("BUILD_SCENE：data 为空");
        s_Global.state.store(RT_STATE_SCENE_FAILED, std::memory_order_release);
        return;
    }
    if (s_Global.state.load(std::memory_order_acquire) == RT_STATE_NOT_INITIALIZED)
    {
        VkSetMessage("BUILD_SCENE：尚未 INIT");
        return;
    }

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (!AcquireCommandBuffer(&cmd, "BUILD_SCENE"))
    {
        s_Global.state.store(RT_STATE_SCENE_FAILED, std::memory_order_release);
        return;
    }

    if (!VoxVkScene_Build(desc, cmd))
    {
        VoxVkCmd_AbortOwn();
        s_Global.state.store(RT_STATE_SCENE_FAILED, std::memory_order_release);
        return;
    }

    // BLAS/TLAS 构建命令真的上了 GPU 才算建成：提交 + 等围栏。
    if (!VoxVkCmd_EndAndSubmitOwn())
    {
        s_Global.state.store(RT_STATE_SCENE_FAILED, std::memory_order_release);
        VkSetMessage("BUILD_SCENE：命令缓冲提交失败（%s）", VoxVkCmd_LastFail());
        return;
    }
    // 后面的 RENDER 会直接用 TLAS 追踪，必须先确认结构真的建完。
    if (!VoxVkCmd_WaitOwn())
    {
        s_Global.state.store(RT_STATE_SCENE_FAILED, std::memory_order_release);
        VkSetMessage("BUILD_SCENE：等 GPU 建完加速结构失败（%s）", VoxVkCmd_LastFail());
        return;
    }

    VoxVkSceneGpu* sc = VoxVk_Scene();
    s_Global.voxelScale    = sc->voxelScale;
    s_Global.emissiveCount = sc->emissiveCount;
    s_Global.emissivePower = sc->emissivePower;
    s_Global.rootMin[0]    = sc->rootMin[0];
    s_Global.rootMin[1]    = sc->rootMin[1];
    s_Global.rootMin[2]    = sc->rootMin[2];

    s_Global.state.store(RT_STATE_READY, std::memory_order_release);
}

static void HandleUpdateVoxels(const RTVoxelDelta* delta)
{
    if (s_Global.state.load(std::memory_order_acquire) != RT_STATE_READY)
        return;   // 场景没好，编辑直接丢弃
    if (!delta || !delta->edits || delta->editCount <= 0) return;

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (!AcquireCommandBuffer(&cmd, "UPDATE_VOXELS")) return;

    // AS 完全不动：只改 BrickRecord 的 occ/cellBase/meta/flags 与 per-cell 材质
    if (!VoxVkScene_UpdateVoxels(delta, cmd))
    {
        VoxVkCmd_AbortOwn();
        return;
    }
    if (!VoxVkCmd_EndAndSubmitOwn())
    {
        VkSetMessage("UPDATE_VOXELS：提交失败（%s）", VoxVkCmd_LastFail());
        return;
    }
    // 体素数据是经 staging 上传的，没等 GPU 读完就复用环槽会串数据。
    if (!VoxVkCmd_WaitOwn())
        VkSetMessage("UPDATE_VOXELS：等 GPU 完成失败（%s）", VoxVkCmd_LastFail());
}

static void HandleUpdateEmissive(const RTEmissiveUpdate* upd)
{
    if (s_Global.state.load(std::memory_order_acquire) != RT_STATE_READY)
        return;   // 场景没好，光源表更新直接丢弃
    if (!upd) return;

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (!AcquireCommandBuffer(&cmd, "UPDATE_EMISSIVE")) return;

    // AS 完全不动：只改 emissive / alias 两个 buffer 的前 count 项与计数/功率
    if (!VoxVkScene_UpdateEmissive(upd, cmd))
    {
        VoxVkCmd_AbortOwn();
        return;
    }
    if (!VoxVkCmd_EndAndSubmitOwn())
    {
        VkSetMessage("UPDATE_EMISSIVE：提交失败（%s）", VoxVkCmd_LastFail());
        return;
    }
    if (!VoxVkCmd_WaitOwn())
    {
        VkSetMessage("UPDATE_EMISSIVE：等 GPU 完成失败（%s）", VoxVkCmd_LastFail());
        return;
    }

    s_Global.emissiveCount = upd->count;
    s_Global.emissivePower = (upd->count > 0) ? (double)upd->totalPower : 0.0;
}

static void HandleDetachIsland(const RTDetachIslandDesc* desc)
{
    if (!desc) return;
    // outStatus 终态只写一次：C# 侧初始化为 -1 哨兵；处理中途不得提前写 0
    // （主线程轮询若在处理中途读到 0 会误判失败并释放槽位，导致插件/宿主机槽位状态失步）
    int status = 0;

    if (s_Global.state.load(std::memory_order_acquire) == RT_STATE_READY)
    {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        if (AcquireCommandBuffer(&cmd, "DETACH_ISLAND"))
        {
            if (!VoxVkScene_DetachIsland(desc, cmd))
            {
                VoxVkCmd_AbortOwn();
            }
            else if (!VoxVkCmd_EndAndSubmitOwn())
            {
                // CPU 镜像已提交（槽位/砖已改）：保持成功语义，避免 C# 回滚后槽位失步；仅告警
                VkSetMessage("DETACH_ISLAND：提交失败（%s）", VoxVkCmd_LastFail());
                status = 1;
            }
            else if (!VoxVkCmd_WaitOwn())
            {
                VkSetMessage("DETACH_ISLAND：等 GPU 完成失败（%s）", VoxVkCmd_LastFail());
                status = 1;
            }
            else
            {
                status = 1;
            }
        }
    }

    if (desc->outStatus) *desc->outStatus = status;
}

static void HandleUpdateDynamic(const RTSetDynamicDesc* desc)
{
    if (s_Global.state.load(std::memory_order_acquire) != RT_STATE_READY) return;
    if (!desc || !desc->items || desc->count <= 0) return;

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (!AcquireCommandBuffer(&cmd, "UPDATE_DYNAMIC")) return;

    if (!VoxVkScene_UpdateDynamic(desc, cmd))
    {
        VoxVkCmd_AbortOwn();
        return;
    }
    if (!VoxVkCmd_EndAndSubmitOwn())
    {
        VkSetMessage("UPDATE_DYNAMIC：提交失败（%s）", VoxVkCmd_LastFail());
        return;
    }
    if (!VoxVkCmd_WaitOwn())
        VkSetMessage("UPDATE_DYNAMIC：等 GPU 完成失败（%s）", VoxVkCmd_LastFail());
}

static void HandleRender(const RTRenderDesc* desc)
{
    if (s_Global.state.load(std::memory_order_acquire) != RT_STATE_READY) return;
    VoxVkRender_Submit(desc);
}

static void HandlePost(const RTPostDesc* desc)
{
    // Bloom 后处理：失败原因由 VoxVkPost_Submit 内部写入插件消息通道
    VoxVkPost_Submit(desc);
}

static void HandleReleaseScene()
{
    if (VoxVk_Device()->ready)
    {
        VoxVk_Device()->vkDeviceWaitIdle(VoxVk_Device()->device);
        VoxVkScene_Release();
    }
    if (s_Global.state.load(std::memory_order_acquire) == RT_STATE_READY)
        s_Global.state.store(RT_STATE_INIT_SUCCEEDED, std::memory_order_release);
    VkSetMessage("RELEASE_SCENE 完成");
}

static void HandleShutdown()
{
    if (VoxVk_Device()->ready)
        VoxVk_Device()->vkDeviceWaitIdle(VoxVk_Device()->device);

    VoxNgx_Shutdown();
    VoxVkPipeline_Destroy();
    VoxVkScene_Release();
    VoxVkPost_Shutdown();
    VoxVkRender_Reset();
    VoxVkCtx_Shutdown();

    s_Global.state.store(RT_STATE_NOT_INITIALIZED, std::memory_order_release);
    VkSetMessage("SHUTDOWN 完成");
}

// ============================================================================
//  DLSS 事件处理
// ============================================================================
static void HandleDlssInit(const DLSSInitData* data)
{
    VoxNgx_Init(data);   // VoxNgx 内部维护自己的状态机
}

static void HandleDlssCreateFeature(const DLSSCreateData* data)
{
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (!AcquireCommandBuffer(&cmd, "DLSS CREATE_FEATURE")) return;
    if (!VoxNgx_CreateFeature(data, cmd)) { VoxVkCmd_AbortOwn(); return; }
    VoxVkCmd_EndAndSubmitOwn();
}

static void HandleDlssEvaluate(const DLSSEvalData* data)
{
    // ⚠ VoxNgx_Evaluate 内部先做完全部 AccessTexture，再自己取 CommandRecordingState（R5）
    VoxNgx_Evaluate(data);
}

// ============================================================================
//  事件入口
// ============================================================================
static void ConfigureAllEvents();          // 定义在下面“设备事件”一节

// 事件配置真的下发了几次 —— C# 侧通过 Vlk_EventConfigCount 回读。
// 这是区分“ConfigureEvent 没生效”与“命令录了但 Unity 不 execute secondary buffer”的唯一手段。
static std::atomic<int> s_ConfigureDone{ 0 };
static std::atomic<int> s_DeviceEventInit{ 0 };

extern "C" __declspec(dllexport) int Vlk_EventConfigCount()
{
    return s_ConfigureDone.load(std::memory_order_relaxed);
}

extern "C" __declspec(dllexport) int Vlk_DeviceEventInitCount()
{
    return s_DeviceEventInit.load(std::memory_order_relaxed);
}

// 自有命令缓冲的提交计数 / AccessQueue 回调计数。
// 两个数一起看才能判定提交链路：
//   qaccess 涨而 submit 不涨 → AccessQueue 请求没被兑现
//   两个都不涨               → 根本没走到提交
extern "C" __declspec(dllexport) int Vlk_SubmitCount()
{
    return VoxVkCmd_SubmitCount();
}

extern "C" __declspec(dllexport) int Vlk_QueueAccessCount()
{
    return VoxVkCmd_QueueAccessCount();
}

// UnityPluginLoad 里手动触发 OnDeviceEvent 时置 true：那次调用发生在 GfxDeviceVK
// 建成之前，任何 ConfigureEvent 都会崩（见下方注释）。
static bool s_InFakeInit = false;

static std::atomic<int> s_ConfigureAttempts{ 0 };

static void UNITY_INTERFACE_API RT_RenderEvent(int eventId, void* data)
{
    VkTraceEvent("RT_RenderEvent", eventId);

    // 兜底：前几次渲染事件进来时再下发一遍事件配置。
    // 这里一定安全：能进来就说明 GfxDevice 已经建完并在派发事件。
    if (s_ConfigureAttempts.load(std::memory_order_relaxed) < 16)
    {
        s_ConfigureAttempts.fetch_add(1, std::memory_order_relaxed);
        ConfigureAllEvents();
    }

    switch (eventId)
    {
    case RT_EVENT_INIT:          HandleInit(reinterpret_cast<const RTInitData*>(data));          break;
    case RT_EVENT_BUILD_SCENE:   HandleBuildScene(reinterpret_cast<const RTSceneDesc*>(data));   break;
    case RT_EVENT_UPDATE_VOXELS: HandleUpdateVoxels(reinterpret_cast<const RTVoxelDelta*>(data)); break;
    case RT_EVENT_UPDATE_EMISSIVE: HandleUpdateEmissive(reinterpret_cast<const RTEmissiveUpdate*>(data)); break;
    case RT_EVENT_DETACH_ISLAND:  HandleDetachIsland(reinterpret_cast<const RTDetachIslandDesc*>(data));   break;
    case RT_EVENT_UPDATE_DYNAMIC: HandleUpdateDynamic(reinterpret_cast<const RTSetDynamicDesc*>(data));  break;
    case RT_EVENT_RENDER:        HandleRender(reinterpret_cast<const RTRenderDesc*>(data));      break;
    case RT_EVENT_POST:          HandlePost(reinterpret_cast<const RTPostDesc*>(data));          break;
    case RT_EVENT_RELEASE_SCENE: HandleReleaseScene();                                           break;
    case RT_EVENT_SHUTDOWN:      HandleShutdown();                                               break;
    default:                     VkSetMessage("未知 RT 事件 ID: 0x%08x", eventId);                 break;
    }
}

static void UNITY_INTERFACE_API DLSS_RenderEvent(int eventId, void* data)
{
    VkTraceEvent("DLSS_RenderEvent", eventId);
    switch (eventId)
    {
    case DLSS_EVENT_INIT:            HandleDlssInit(reinterpret_cast<const DLSSInitData*>(data));        break;
    case DLSS_EVENT_CREATE_FEATURE:  HandleDlssCreateFeature(reinterpret_cast<const DLSSCreateData*>(data)); break;
    case DLSS_EVENT_EVALUATE:        HandleDlssEvaluate(reinterpret_cast<const DLSSEvalData*>(data));    break;
    case DLSS_EVENT_RELEASE_FEATURE: VoxNgx_ReleaseFeature();                                            break;
    case DLSS_EVENT_SHUTDOWN:        VoxNgx_Shutdown();                                                  break;
    default:                         VkSetMessage("未知 DLSS 事件 ID: 0x%08x", eventId);                   break;
    }
}

// ============================================================================
//  设备事件
// ============================================================================

// ConfigureEvent 的硬约束（实测踩出来的）：
//   它内部会去查 GfxDeviceVK 的 PluginEventConfig 哈希表，而 GfxDeviceVK 要等
//   Unity 真正把图形设备建完才有。在 UnityPluginLoad（PluginManager::RefreshPlugins）
//   阶段调会直接空指针崩在 core::base_hash_map<int,vk::PluginEventConfig>::get_value。
//   所以只有一个安全位置：Unity 亲自派发的 kUnityGfxDeviceEventInitialize 回调。
//
// 另外 ModifiesCommandBuffersState 在 Unity 头文件里标注的是 (default: set)，即就算
// 不调 ConfigureEvent 也会生效 —— 所以这从来不是「命令被丢弃」的解释，排查时别先怀疑它。
static void ConfigureAllEvents()
{
    if (!s_Global.vk) return;

    UnityVulkanPluginEventConfig cfg{};
    cfg.renderPassPrecondition = kUnityVulkanRenderPass_EnsureOutside;  // TraceRays 不能在 render pass 内
    cfg.graphicsQueueAccess    = kUnityVulkanGraphicsQueueAccess_DontCare;
    // 三个位必须都显式带上：
    //   EnsurePreviousFrameSubmission —— 头文件标注 (default: set)，一旦自己给 flags 赋值
    //     就会把默认位冲掉；丢了它 Unity 不保证上一帧已提交。
    //   FlushCommandBuffers —— “submit existing command buffers”。
    //     实测现象：插件在 CommandRecordingState 里录的命令（哪怕只有一条
    //     vkCmdFillBuffer）恒读哨兵值 —— 抱着“命令录进去了但没被提交”的判断，
    //     把这个提交点也打开。
    //   ModifiesCommandBuffersState —— 声明我们会改描述符/管线状态。
    cfg.flags = kUnityVulkanEventConfigFlag_EnsurePreviousFrameSubmission
              | kUnityVulkanEventConfigFlag_FlushCommandBuffers
              | kUnityVulkanEventConfigFlag_ModifiesCommandBuffersState;

    s_Global.vk->ConfigureEvent(RT_EVENT_BUILD_SCENE,   &cfg);
    s_Global.vk->ConfigureEvent(RT_EVENT_UPDATE_VOXELS, &cfg);
    s_Global.vk->ConfigureEvent(RT_EVENT_UPDATE_EMISSIVE, &cfg);
    s_Global.vk->ConfigureEvent(RT_EVENT_DETACH_ISLAND,  &cfg);
    s_Global.vk->ConfigureEvent(RT_EVENT_UPDATE_DYNAMIC, &cfg);
    s_Global.vk->ConfigureEvent(RT_EVENT_RENDER,        &cfg);
    s_Global.vk->ConfigureEvent(RT_EVENT_POST,          &cfg);
    s_Global.vk->ConfigureEvent(RT_EVENT_RELEASE_SCENE, &cfg);

    s_Global.vk->ConfigureEvent(DLSS_EVENT_CREATE_FEATURE, &cfg);
    s_Global.vk->ConfigureEvent(DLSS_EVENT_EVALUATE,       &cfg);

    s_ConfigureDone.fetch_add(1, std::memory_order_relaxed);
}

static void UNITY_INTERFACE_API OnDeviceEvent(UnityGfxDeviceEventType type)
{
    VkTraceEvent("OnDeviceEvent", (int)type);
    switch (type)
    {
    case kUnityGfxDeviceEventInitialize:
        s_DeviceEventInit.fetch_add(1, std::memory_order_relaxed);
        // 只有 Unity 亲自派发时 GfxDeviceVK 才存在。UnityPluginLoad 里那次手动
        // 触发（s_InFakeInit）仅用于拿设备指针，绝不能调 ConfigureEvent（会空指针崩）。
        if (!s_InFakeInit && s_Global.vk)
        {
            ConfigureAllEvents();
            VkTraceEvent("ConfigureEvent 完成（ModifiesCommandBuffersState）", 0);
        }
        break;

    case kUnityGfxDeviceEventBeforeReset:
    case kUnityGfxDeviceEventShutdown:
        // VkDevice 归 Unity 所有，绝不在这里 destroy；只释放我们自己的资源。
        if (VoxVk_Device()->ready)
        {
            VoxNgx_Shutdown();
            VoxVkPipeline_Destroy();
            VoxVkScene_Release();
            VoxVkPost_Shutdown();
            VoxVkRender_Reset();
            VoxVkCtx_Shutdown();
        }
        break;

    default:
        break;
    }
}

// ============================================================================
//  Unity 生命周期
// ============================================================================
void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API UnityPluginLoad(IUnityInterfaces* unityInterfaces)
{
    if (!unityInterfaces) return;

    VkTraceEvent("UnityPluginLoad", 0);

    s_Graphics = unityInterfaces->Get<IUnityGraphics>();

    // 拦截层：拿 IUnityGraphicsVulkanV2 → InterceptInitialization
    s_Global.hookOk = VoxVk_InstallHook(unityInterfaces);
    s_Global.vk     = (s_Global.hookOk || VoxVk_RtAvailable())
                        ? unityInterfaces->Get<IUnityGraphicsVulkanV2>()
                        : nullptr;

    if (s_Graphics)
    {
        s_Graphics->RegisterDeviceEventCallback(OnDeviceEvent);
        // 插件加载可能晚于设备创建，手动触发一次以捕获当前设备。
        // s_InFakeInit 告诉 OnDeviceEvent“这不是 Unity 派的，别碰 ConfigureEvent”（会崩）。
        s_InFakeInit = true;
        OnDeviceEvent(kUnityGfxDeviceEventInitialize);
        s_InFakeInit = false;
    }

    // 这里绝对不能调 ConfigureEvent：此时还处于 PluginManager::RefreshPlugins 阶段，
    // GfxDeviceVK 尚未建立，调用会直接空指针崩溃（已实际复现并抓到栈）。
    // 真正的配置时机是 Unity 随后派发的 kUnityGfxDeviceEventInitialize。
    if (!s_Global.hookOk)
    {
        // 不是 Vulkan 后端，或插件加载晚于设备创建 → C# 侧自动回退 compute
        s_Global.state.store(RT_STATE_INIT_FAILED, std::memory_order_release);
        VkSetMessage("UnityPluginLoad：Vulkan 拦截未就绪（非 Vulkan 后端或加载过晚）");
    }
    else
    {
        VkSetMessage("UnityPluginLoad：Vulkan 拦截已就绪");
    }
}

void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API UnityPluginUnload()
{
    if (VoxVk_Device()->ready)
        VoxVk_Device()->vkDeviceWaitIdle(VoxVk_Device()->device);

    VoxNgx_Shutdown();
    VoxVkPipeline_Destroy();
    VoxVkScene_Release();
    VoxVkPost_Shutdown();
    VoxVkRender_Reset();
    VoxVkCtx_Shutdown();
    VoxVk_RemoveHook();

    if (s_Graphics) s_Graphics->UnregisterDeviceEventCallback(OnDeviceEvent);
    s_Graphics      = nullptr;
    s_Global.vk     = nullptr;
    s_Global.hookOk = false;
    s_Global.state.store(RT_STATE_NOT_INITIALIZED, std::memory_order_release);
}

// ============================================================================
//  RT_* 导出（与 VoxRTPlugin 逐签名一致）
// ============================================================================
RT_API void* RT_GetRenderEventFunc(void)
{
    return reinterpret_cast<void*>(&RT_RenderEvent);
}

RT_API int RT_GetState(void)
{
    return s_Global.state.load(std::memory_order_acquire);
}

RT_API int RT_GetCapability(RTCapability* outCapability)
{
    if (!outCapability) return -1;
    const bool rt = VoxVk_RtAvailable();
    outCapability->raytracingTier     = rt ? 10 : 0;   // 10 = RT 1.0 等价等级
    outCapability->hasRayQuery        = rt ? 1 : 0;
    outCapability->maxBrickPrimitives = VOXRT_MAX_BRICKS;
    outCapability->reserved           = 0;
    return rt ? 0 : -1;
}

RT_API const char* RT_GetLastMessage(void)
{
    return VkGetMessage();
}

RT_API void RT_GetStats(RTStats* outStats)
{
    if (!outStats) return;
    *outStats = s_Global.stats;
}

// ============================================================================
//  DLSS_* 导出（与 DLSSPlugin 逐签名一致）
// ============================================================================
DLSS_API void* DLSS_GetRenderEventFunc(void)
{
    return reinterpret_cast<void*>(&DLSS_RenderEvent);
}

DLSS_API int DLSS_GetState(void)
{
    return VoxNgx_State();
}

DLSS_API int DLSS_GetOptimalSettings(int outputWidth, int outputHeight, int perfQuality,
                                     int* outOptimalWidth, int* outOptimalHeight)
{
    return VoxNgx_Optimal(outputWidth, outputHeight, perfQuality,
                          outOptimalWidth, outOptimalHeight);
}

DLSS_API const char* DLSS_GetLastMessage(void)
{
    return VoxNgx_Message();
}

DLSS_API int DLSS_RRAvailable(void)
{
    return VoxNgx_RrAvailable();
}
