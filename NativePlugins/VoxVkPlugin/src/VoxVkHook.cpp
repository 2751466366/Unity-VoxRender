// ============================================================================
//  VoxVkHook.cpp — Vulkan 设备拦截层（P0 硬门禁的实现）
//
//  流程：
//    UnityPluginLoad
//      └─ interfaces->Get<IUnityGraphicsVulkanV2>()
//           └─ InterceptInitialization(&OnInit, nullptr)
//                └─ OnInit(loaderGIPA) → 返回 &HookedGIPA
//                     ├─ HookedGIPA(inst,"vkCreateInstance") → HookedCreateInstance
//                     │     └─ 记录 VkInstance
//                     └─ HookedGIPA(inst,"vkCreateDevice")   → HookedCreateDevice
//                           ├─ 探测设备扩展 ∩ 我们的需求
//                           ├─ 注入 VkPhysicalDeviceFeatures2 / AS / RT / BDA 特性
//                           ├─ 调真实 vkCreateDevice
//                           ├─ 失败且我们加过东西 → 用原始 ci 再试一次（保证 Unity 仍有设备）
//                           └─ 成功 → 填 VoxVkDeviceCtx（含全部入口指针与 RT 属性）
//
//  ⚠ VK_NO_PROTOTYPES：不静态链接任何 Vulkan 入口，一律经 GIPA/GDPA 取。
//  ⚠ 绝不销毁 Unity 拥有的 VkInstance / VkDevice。
// ============================================================================

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif

#include "VoxVkHook.h"
#include "VoxVkProbe.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// ============================================================================
//  探针日志
// ============================================================================

static wchar_t            s_LogPath[MAX_PATH] = {};
static std::atomic<bool>  s_LogPathReady{ false };
static std::atomic<unsigned> s_ProbeBits{ 0 };

static void EnsureLogPath()
{
    if (s_LogPathReady.load(std::memory_order_acquire)) return;
    wchar_t tmp[MAX_PATH] = {};
    const DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n == 0 || n >= MAX_PATH) return;
    swprintf_s(s_LogPath, MAX_PATH, L"%svoxvk_probe.log", tmp);
    s_LogPathReady.store(true, std::memory_order_release);
}

void Vlk_ProbeSetLogPath(const wchar_t* path)
{
    if (!path || !*path) return;
    wcsncpy_s(s_LogPath, MAX_PATH, path, _TRUNCATE);
    s_LogPathReady.store(true, std::memory_order_release);
}

static void ProbeLog(const char* fmt, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    buf[sizeof(buf) - 1] = '\0';

    OutputDebugStringA("[VoxVk] ");
    OutputDebugStringA(buf);
    OutputDebugStringA("\n");

    EnsureLogPath();
    if (!s_LogPathReady.load(std::memory_order_acquire)) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, s_LogPath, L"a") == 0 && f)
    {
        SYSTEMTIME st;
        GetLocalTime(&st);
        fprintf(f, "[%02d:%02d:%02d.%03d] %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);
        fclose(f);
    }
}

int Vlk_ProbeResult()
{
    return (int)s_ProbeBits.load(std::memory_order_acquire);
}

// ============================================================================
//  全局状态
// ============================================================================

static IUnityGraphicsVulkanV2*  s_VkIface          = nullptr;
static PFN_vkGetInstanceProcAddr s_LoaderGIPA       = nullptr;
static PFN_vkCreateInstance      s_RealCreateInstance = nullptr;
static PFN_vkCreateDevice        s_RealCreateDevice   = nullptr;
static VkInstance                s_Instance           = VK_NULL_HANDLE;

static VoxVkDeviceCtx   s_Ctx;
static std::atomic<bool> s_RtAvailable{ false };

VoxVkDeviceCtx* VoxVk_Device()      { return &s_Ctx; }
bool            VoxVk_RtAvailable() { return s_RtAvailable.load(std::memory_order_acquire); }

// ============================================================================
//  能力探测小工具
// ============================================================================

static bool DeviceExtSupported(VkPhysicalDevice pd, PFN_vkEnumerateDeviceExtensionProperties fn,
                               const char* name)
{
    if (!fn) return false;
    uint32_t n = 0;
    if (fn(pd, nullptr, &n, nullptr) != VK_SUCCESS || n == 0) return false;
    std::vector<VkExtensionProperties> v(n);
    if (fn(pd, nullptr, &n, v.data()) != VK_SUCCESS) return false;
    for (uint32_t i = 0; i < n; ++i)
        if (strcmp(v[i].extensionName, name) == 0) return true;
    return false;
}

static VkDeviceCreateInfo const* ChainFind(const void* pNext, VkStructureType st, void** outMutable)
{
    for (const VkBaseInStructure* p = (const VkBaseInStructure*)pNext; p; p = p->pNext)
    {
        if (p->sType == st)
        {
            if (outMutable) *outMutable = const_cast<VkBaseInStructure*>(p);
            return (const VkDeviceCreateInfo*)p;   // 仅用于判空
        }
    }
    return nullptr;
}

// ============================================================================
//  vkCreateInstance 拦截（记录 instance 句柄 + 应用请求的 API 版本）
// ============================================================================

// 应用在 VkApplicationInfo 里请求的版本（Unity 2022.3 请求 1.1.0）。
// ⚠ 设备级特性/扩展的可用性按**这个**版本判定，不是按驱动支持的版本：
//   物理设备的 props.apiVersion 报 1.4（驱动能力），但 Unity 实际建的是 1.1 device，
//   此时 core 1.2 的 VkPhysicalDeviceBufferDeviceAddressFeatures 会被驱动忽略，
//   vkGetBufferDeviceAddressKHR 也就拿不到 → AS 输入缓冲地址恒为 0。
static uint32_t s_AppApiVersion = 0;

static VKAPI_ATTR VkResult VKAPI_CALL HookedCreateInstance(
    const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkInstance* pInstance)
{
    if (!s_RealCreateInstance && s_LoaderGIPA)
        s_RealCreateInstance = (PFN_vkCreateInstance)s_LoaderGIPA(VK_NULL_HANDLE, "vkCreateInstance");
    if (!s_RealCreateInstance) return VK_ERROR_INITIALIZATION_FAILED;

    if (ci && ci->pApplicationInfo)
    {
        s_AppApiVersion = ci->pApplicationInfo->apiVersion;
        ProbeLog("应用请求 API 版本: %u.%u.%u",
                 VK_VERSION_MAJOR(s_AppApiVersion), VK_VERSION_MINOR(s_AppApiVersion),
                 VK_VERSION_PATCH(s_AppApiVersion));
    }

    const VkResult r = s_RealCreateInstance(ci, alloc, pInstance);
    if (r == VK_SUCCESS && pInstance && *pInstance != VK_NULL_HANDLE)
    {
        s_Instance = *pInstance;
        s_ProbeBits.fetch_or(VOXVK_PROBE_INSTANCE_HIT, std::memory_order_acq_rel);
        ProbeLog("vkCreateInstance 成功: instance=%p", (void*)s_Instance);
    }
    else
    {
        ProbeLog("vkCreateInstance 失败: VkResult=%d", (int)r);
    }
    return r;
}

// ============================================================================
//  vkCreateDevice 拦截 —— 全流程核心
// ============================================================================

static VKAPI_ATTR VkResult VKAPI_CALL HookedCreateDevice(
    VkPhysicalDevice pd, const VkDeviceCreateInfo* ci,
    const VkAllocationCallbacks* alloc, VkDevice* pDevice)
{
    if (!s_RealCreateDevice)
    {
        ProbeLog("HookedCreateDevice: 真实 vkCreateDevice 未解析，放弃拦截");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    s_ProbeBits.fetch_or(VOXVK_PROBE_DEVICE_HIT, std::memory_order_acq_rel);

    const VkInstance inst = s_Instance;
    auto GIPA = [&](const char* n) -> PFN_vkVoidFunction
    {
        return s_LoaderGIPA ? s_LoaderGIPA(inst, n) : nullptr;
    };

    PFN_vkEnumerateDeviceExtensionProperties enumDevExt =
        (PFN_vkEnumerateDeviceExtensionProperties)GIPA("vkEnumerateDeviceExtensionProperties");
    PFN_vkGetPhysicalDeviceProperties gpp =
        (PFN_vkGetPhysicalDeviceProperties)GIPA("vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceProperties2 gpp2 =
        (PFN_vkGetPhysicalDeviceProperties2)GIPA("vkGetPhysicalDeviceProperties2");
    if (!gpp2)
        gpp2 = (PFN_vkGetPhysicalDeviceProperties2)GIPA("vkGetPhysicalDeviceProperties2KHR");
    PFN_vkGetPhysicalDeviceFeatures2 gpf2 =
        (PFN_vkGetPhysicalDeviceFeatures2)GIPA("vkGetPhysicalDeviceFeatures2");
    if (!gpf2)
        gpf2 = (PFN_vkGetPhysicalDeviceFeatures2)GIPA("vkGetPhysicalDeviceFeatures2KHR");

    // ---- 1) 设备身份 ----
    VkPhysicalDeviceProperties props{};
    if (gpp) gpp(pd, &props);
    else if (gpp2)
    {
        VkPhysicalDeviceProperties2 p2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
        gpp2(pd, &p2);
        props = p2.properties;
    }
    ProbeLog("选中设备: \"%s\" type=%d apiVersion=%u.%u.%u driver=%u",
             props.deviceName,
             (int)props.deviceType,
             VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
             VK_VERSION_PATCH(props.apiVersion), props.driverVersion);

    // 设备级功能按“实际创建的 device 版本”判定：Unity 请求 1.1 时就按 1.1 算，
    // 否则会把 core 1.2 的特性结构挂到一个 1.1 设备上——驱动直接忽略，
    // 表现就是 vkGetBufferDeviceAddressKHR 拿不到 / 返回 0。
    const uint32_t devApi = (s_AppApiVersion != 0 && s_AppApiVersion < props.apiVersion)
                                ? s_AppApiVersion : props.apiVersion;
    const bool api12 = (devApi >= VK_API_VERSION_1_2);
    const bool api11 = (devApi >= VK_API_VERSION_1_1);
    ProbeLog("设备判定版本: %u.%u（驱动支持 %u.%u，应用请求 %u.%u）→ api12=%d api11=%d",
             VK_VERSION_MAJOR(devApi), VK_VERSION_MINOR(devApi),
             VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
             VK_VERSION_MAJOR(s_AppApiVersion), VK_VERSION_MINOR(s_AppApiVersion),
             (int)api12, (int)api11);

    // ---- 2) 扩展探测 ----
    const bool hasAS       = DeviceExtSupported(pd, enumDevExt, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
    const bool hasRT       = DeviceExtSupported(pd, enumDevExt, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
    const bool hasDeferred = DeviceExtSupported(pd, enumDevExt, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    const bool hasBDAExt   = DeviceExtSupported(pd, enumDevExt, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
    const bool hasRayQuery = DeviceExtSupported(pd, enumDevExt, VK_KHR_RAY_QUERY_EXTENSION_NAME);
    const bool hasSpirv14  = DeviceExtSupported(pd, enumDevExt, VK_KHR_SPIRV_1_4_EXTENSION_NAME);
    const bool hasFloatCtl = DeviceExtSupported(pd, enumDevExt, VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME);

    ProbeLog("扩展: AS=%d RT=%d deferred=%d BDA(ext=%d,core=%d) rayQuery=%d spirv1.4=%d floatCtl=%d",
             hasAS, hasRT, hasDeferred, hasBDAExt, api12, hasRayQuery, hasSpirv14, hasFloatCtl);

    if (hasAS)  s_ProbeBits.fetch_or(VOXVK_PROBE_EXT_AS, std::memory_order_acq_rel);
    if (hasRT)  s_ProbeBits.fetch_or(VOXVK_PROBE_EXT_RT_PIPELINE, std::memory_order_acq_rel);
    if (hasDeferred) s_ProbeBits.fetch_or(VOXVK_PROBE_EXT_DEFERRED, std::memory_order_acq_rel);
    if (hasBDAExt || api12) s_ProbeBits.fetch_or(VOXVK_PROBE_EXT_BDA, std::memory_order_acq_rel);

    const bool canBda = api12 || hasBDAExt;
    const bool rtInject = hasAS && hasRT && hasDeferred && canBda;

    if (!rtInject)
    {
        ProbeLog("⛔ 缺少 RT 必需扩展，不注入任何内容（RT 后端应回退 compute）");
        return s_RealCreateDevice(pd, ci, alloc, pDevice);
    }

    // ---- 3) 特性支持校验（不支持就不注入，避免整设备创建失败）----
    VkPhysicalDeviceAccelerationStructureFeaturesKHR qAs{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR };
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR qRt{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR };
    VkPhysicalDeviceRayQueryFeaturesKHR qRq{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR };
    VkPhysicalDeviceBufferDeviceAddressFeatures qBda{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES };
    VkPhysicalDeviceFeatures2 q2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };

    q2.pNext = &qAs;   qAs.pNext = &qRt;   qRt.pNext = &qRq;
    qRq.pNext = canBda ? (void*)&qBda : nullptr;

    bool featOk = true;
    if (gpf2)
    {
        gpf2(pd, &q2);
        featOk = qAs.accelerationStructure && qRt.rayTracingPipeline && qBda.bufferDeviceAddress;
        ProbeLog("特性校验: AS=%d RT=%d BDA=%d rayQuery=%d esif=%d int64=%d",
                 qAs.accelerationStructure, qRt.rayTracingPipeline,
                 qBda.bufferDeviceAddress, qRq.rayQuery,
                 q2.features.shaderStorageImageExtendedFormats, q2.features.shaderInt64);
    }
    else
    {
        ProbeLog("⚠ vkGetPhysicalDeviceFeatures2 不可用，跳过特性预校验");
    }
    if (!featOk)
    {
        ProbeLog("⛔ 设备声明缺少 RT 特性，不注入");
        return s_RealCreateDevice(pd, ci, alloc, pDevice);
    }
    const bool injectRayQuery = qRq.rayQuery;

    // ---- 4) 组装扩展名单 ----
    std::vector<const char*> exts;
    exts.reserve((size_t)ci->enabledExtensionCount + 8u);
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i)
        exts.push_back(ci->ppEnabledExtensionNames[i]);

    auto addExt = [&exts](const char* n)
    {
        for (const char* e : exts) if (strcmp(e, n) == 0) return;
        exts.push_back(n);
    };

    addExt(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
    addExt(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
    addExt(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    if (!api12 && hasBDAExt) addExt(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
    if (!api11 && hasSpirv14)
    {
        if (hasFloatCtl) addExt(VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME);
        addExt(VK_KHR_SPIRV_1_4_EXTENSION_NAME);
    }
    if (injectRayQuery && hasRayQuery) addExt(VK_KHR_RAY_QUERY_EXTENSION_NAME);

    // ---- 5) 组装特性链 ----
    //  规则（见计划 R2/R3）：
    //    · pEnabledFeatures 与 VkPhysicalDeviceFeatures2 互斥 → 迁移而不是并存
    //    · Vulkan12Features 与 BufferDeviceAddressFeatures 互斥 → 已有 12 就就地改写
    void* mut12 = nullptr;
    const bool hasVk12 = (ChainFind(ci->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &mut12) != nullptr);
    void* mutF2 = nullptr;
    const bool hasFeat2 = (ChainFind(ci->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &mutF2) != nullptr);

    VkDeviceCreateInfo newCi = *ci;
    // ⚠ 特性结构体的 pNext 是 void*（既可输入也可输出），而 ci->pNext 是 const void*，
    //   这里把链尾指针换成 void*，链条本身仍指向 Unity 的只读结构 —— 我们只在头部插入自己的。
    void* tail = const_cast<void*>(ci->pNext);
    bool injected = false;

    VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR };
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtFeat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR };
    VkPhysicalDeviceRayQueryFeaturesKHR rqFeat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR };
    VkPhysicalDeviceBufferDeviceAddressFeatures bdaFeat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES };
    VkPhysicalDeviceFeatures2 feat2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };

    // g_MotionVector 是 RWTexture2D<float2>（R32G32_SFLOAT 存储图像）。
    // 没有 shaderStorageImageExtendedFormats 时，该格式的 OpImageWrite 属于
    // 未定义行为——实测表现为写入丢失 / 整帧无输出。
    // gpf2 不可用时乐观置位（真不支持就靠下面“回退原始参数重试”兜底）。
    const bool wantEsif  = gpf2 ? (q2.features.shaderStorageImageExtendedFormats != 0) : true;
    const bool wantInt64 = gpf2 ? (q2.features.shaderInt64 != 0) : false;
    VkPhysicalDeviceFeatures coreWanted{};
    if (wantEsif)  coreWanted.shaderStorageImageExtendedFormats = VK_TRUE;
    if (wantInt64) coreWanted.shaderInt64 = VK_TRUE;

    if (!api12 && !hasVk12)
    {
        bdaFeat.pNext = tail;
        bdaFeat.bufferDeviceAddress = VK_TRUE;
        tail = &bdaFeat;
        injected = true;
    }
    else if (hasVk12)
    {
        // Unity 多数情况下已经链了 Vulkan12Features：就地改写（ci 在本次调用后即废弃）
        ((VkPhysicalDeviceVulkan12Features*)mut12)->bufferDeviceAddress = VK_TRUE;
        ProbeLog("已存在 Vulkan12Features → 就地改写 bufferDeviceAddress=TRUE");
    }
    else
    {
        // api12 且 Unity 没链 Vulkan12Features：单独挂 BDA 特性结构也是合法的
        bdaFeat.pNext = tail;
        bdaFeat.bufferDeviceAddress = VK_TRUE;
        tail = &bdaFeat;
        injected = true;
    }

    rtFeat.pNext = tail;  rtFeat.rayTracingPipeline = VK_TRUE;  tail = &rtFeat; injected = true;
    asFeat.pNext = tail;  asFeat.accelerationStructure = VK_TRUE; tail = &asFeat; injected = true;

    if (injectRayQuery && hasRayQuery)
    {
        rqFeat.pNext = tail;
        rqFeat.rayQuery = VK_TRUE;
        tail = &rqFeat;
    }

    if (hasFeat2)
    {
        // Unity 已经链了 Features2：就地合并（绝不能再追加第二个同类型结构）
        VkPhysicalDeviceFeatures2* f2 = (VkPhysicalDeviceFeatures2*)mutF2;
        if (wantEsif)  f2->features.shaderStorageImageExtendedFormats = VK_TRUE;
        if (wantInt64) f2->features.shaderInt64 = VK_TRUE;
        newCi.pEnabledFeatures = nullptr;
        ProbeLog("已存在 Features2 → 就地合并 esif=%d int64=%d", wantEsif, wantInt64);
    }
    else if (ci->pEnabledFeatures)
    {
        // 迁移而非追加：pEnabledFeatures 与 VkPhysicalDeviceFeatures2 互斥
        feat2.pNext    = tail;
        feat2.features = *ci->pEnabledFeatures;
        if (wantEsif)  feat2.features.shaderStorageImageExtendedFormats = VK_TRUE;
        if (wantInt64) feat2.features.shaderInt64 = VK_TRUE;
        tail = &feat2;
        newCi.pEnabledFeatures = nullptr;
        ProbeLog("迁移 pEnabledFeatures → Features2，并置位 esif=%d int64=%d", wantEsif, wantInt64);
    }
    else if (wantEsif || wantInt64)
    {
        // Unity 压根没请求任何核心特性：追加一个只含我们需求集合的 Features2
        feat2.pNext    = tail;
        feat2.features = coreWanted;
        tail = &feat2;
        ProbeLog("追加 Features2（仅 esif=%d int64=%d）", wantEsif, wantInt64);
    }

    newCi.pNext                    = tail;
    newCi.enabledExtensionCount    = (uint32_t)exts.size();
    newCi.ppEnabledExtensionNames  = exts.data();

    // ---- 6) 创建 ----
    VkResult r = s_RealCreateDevice(pd, &newCi, alloc, pDevice);
    ProbeLog("vkCreateDevice(注入 %u 个扩展) → VkResult=%d", (unsigned)exts.size(), (int)r);

    if (r != VK_SUCCESS && injected)
    {
        ProbeLog("⚠ 注入后创建失败，回退原始创建参数重试（保证 Unity 仍能拿到设备）");
        r = s_RealCreateDevice(pd, ci, alloc, pDevice);
        ProbeLog("回退重试 → VkResult=%d", (int)r);
        if (r == VK_SUCCESS) s_RtAvailable.store(false, std::memory_order_release);
    }
    if (r != VK_SUCCESS) return r;

    s_ProbeBits.fetch_or(VOXVK_PROBE_DEVICE_CREATED, std::memory_order_acq_rel);

    // ========================================================================
    //  7) 填充设备上下文
    // ========================================================================
    s_Ctx.instance       = inst;
    s_Ctx.physicalDevice = pd;
    s_Ctx.device         = *pDevice;
    s_Ctx.gipa           = s_LoaderGIPA;
    s_Ctx.gdpa = (PFN_vkGetDeviceProcAddr)s_LoaderGIPA(inst, "vkGetDeviceProcAddr");
    if (!s_Ctx.gdpa)
    {
        ProbeLog("⛔ vkGetDeviceProcAddr 解析失败");
        s_RtAvailable.store(false, std::memory_order_release);
        return r;
    }

    auto devFn = [&](const char* n) -> PFN_vkVoidFunction { return s_Ctx.gdpa(*pDevice, n); };

#define VOXVK_LOAD_FN(name) s_Ctx.name = (PFN_##name)devFn(#name);
    VOXVK_DEVICE_FUNC_LIST(VOXVK_LOAD_FN)
    VOXVK_RT_FUNC_LIST(VOXVK_LOAD_FN)
#undef VOXVK_LOAD_FN

    if (s_Ctx.vkCmdTraceRaysKHR) s_ProbeBits.fetch_or(VOXVK_PROBE_TRACE_RAYS_FN, std::memory_order_acq_rel);

    // 队列：从 pQueueCreateInfos 里挑第一个支持 GRAPHICS 的族
    PFN_vkGetPhysicalDeviceQueueFamilyProperties qfp =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)GIPA("vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkGetDeviceQueue getQueue = (PFN_vkGetDeviceQueue)devFn("vkGetDeviceQueue");

    uint32_t chosenFamily = UINT32_MAX;
    if (qfp && ci->pQueueCreateInfos)
    {
        uint32_t famCount = 0;
        qfp(pd, &famCount, nullptr);
        std::vector<VkQueueFamilyProperties> fams(famCount);
        if (famCount) qfp(pd, &famCount, fams.data());

        for (uint32_t i = 0; i < ci->queueCreateInfoCount && chosenFamily == UINT32_MAX; ++i)
        {
            const uint32_t fam = ci->pQueueCreateInfos[i].queueFamilyIndex;
            if (fam < famCount && (fams[fam].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0)
                chosenFamily = fam;
        }
        if (chosenFamily == UINT32_MAX && ci->queueCreateInfoCount > 0)
            chosenFamily = ci->pQueueCreateInfos[0].queueFamilyIndex;
    }
    s_Ctx.queueFamilyIndex = (chosenFamily == UINT32_MAX) ? 0u : chosenFamily;
    if (getQueue)
        getQueue(*pDevice, s_Ctx.queueFamilyIndex, 0, &s_Ctx.graphicsQueue);

    // RT 属性
    if (gpp2)
    {
        VkPhysicalDeviceRayTracingPipelinePropertiesKHR rtProps{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR };
        VkPhysicalDeviceAccelerationStructurePropertiesKHR asProps{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR };
        VkPhysicalDeviceProperties2 p2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
        p2.pNext  = &rtProps;
        rtProps.pNext = &asProps;
        gpp2(pd, &p2);

        s_Ctx.shaderGroupHandleSize      = rtProps.shaderGroupHandleSize;
        s_Ctx.shaderGroupHandleAlignment = rtProps.shaderGroupHandleAlignment;
        s_Ctx.shaderGroupBaseAlignment   = rtProps.shaderGroupBaseAlignment;
        s_Ctx.maxRayRecursionDepth       = rtProps.maxRayRecursionDepth;
        s_Ctx.maxGeometryCount           = asProps.maxGeometryCount;
        s_Ctx.maxInstanceCount           = asProps.maxInstanceCount;
        s_Ctx.minAccelScratchOffsetAlign = asProps.minAccelerationStructureScratchOffsetAlignment;
        if (s_Ctx.minAccelScratchOffsetAlign == 0) s_Ctx.minAccelScratchOffsetAlign = 256;
    }

    // 内存类型
    PFN_vkGetPhysicalDeviceMemoryProperties gpmp =
        (PFN_vkGetPhysicalDeviceMemoryProperties)GIPA("vkGetPhysicalDeviceMemoryProperties");
    if (gpmp)
    {
        VkPhysicalDeviceMemoryProperties mp{};
        gpmp(pd, &mp);
        s_Ctx.deviceLocalMemoryType = UINT32_MAX;
        s_Ctx.hostVisibleMemoryType = UINT32_MAX;
        for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i)
        {
            const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
            if (s_Ctx.deviceLocalMemoryType == UINT32_MAX &&
                (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0)
                s_Ctx.deviceLocalMemoryType = i;
            if (s_Ctx.hostVisibleMemoryType == UINT32_MAX &&
                (f & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                    (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
                s_Ctx.hostVisibleMemoryType = i;
        }
    }

    const bool fnOk = s_Ctx.vkCreateAccelerationStructureKHR && s_Ctx.vkCmdBuildAccelerationStructuresKHR &&
                      s_Ctx.vkGetAccelerationStructureBuildSizesKHR &&
                      s_Ctx.vkCreateRayTracingPipelinesKHR && s_Ctx.vkCmdTraceRaysKHR &&
                      s_Ctx.vkGetRayTracingShaderGroupHandlesKHR;
    if (!fnOk)
    {
        ProbeLog("⚠ 部分 RT 入口指针为空，RT 后端置为不可用");
        s_RtAvailable.store(false, std::memory_order_release);
        return r;
    }

    s_Ctx.ready = true;
    s_RtAvailable.store(true, std::memory_order_release);

    ProbeLog("══ RT 就绪 ══ groupHandleSize=%u align=%u baseAlign=%u maxRecursion=%u scratchAlign=%llu",
             s_Ctx.shaderGroupHandleSize, s_Ctx.shaderGroupHandleAlignment,
             s_Ctx.shaderGroupBaseAlignment, s_Ctx.maxRayRecursionDepth,
             (unsigned long long)s_Ctx.minAccelScratchOffsetAlign);
    ProbeLog("入口指针: traceRays=%p buildAS=%p createRTPSO=%p groupHandles=%p",
             (void*)s_Ctx.vkCmdTraceRaysKHR, (void*)s_Ctx.vkCmdBuildAccelerationStructuresKHR,
             (void*)s_Ctx.vkCreateRayTracingPipelinesKHR,
             (void*)s_Ctx.vkGetRayTracingShaderGroupHandlesKHR);

    return r;
}

// ============================================================================
//  vkGetInstanceProcAddr 拦截
// ============================================================================

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL HookedGIPA(VkInstance instance, const char* pName)
{
    if (!pName) return nullptr;

    if (instance == VK_NULL_HANDLE)
    {
        if (strcmp(pName, "vkCreateInstance") == 0)
            return (PFN_vkVoidFunction)&HookedCreateInstance;
        return s_LoaderGIPA ? s_LoaderGIPA(VK_NULL_HANDLE, pName) : nullptr;
    }

    PFN_vkVoidFunction real = s_LoaderGIPA ? s_LoaderGIPA(instance, pName) : nullptr;
    if (!real) return nullptr;

    if (strcmp(pName, "vkCreateDevice") == 0)
    {
        s_RealCreateDevice = (PFN_vkCreateDevice)real;
        if (s_Instance == VK_NULL_HANDLE) s_Instance = instance;
        return (PFN_vkVoidFunction)&HookedCreateDevice;
    }
    return real;
}

// ============================================================================
//  初始化回调
// ============================================================================

static PFN_vkGetInstanceProcAddr UNITY_INTERFACE_API OnInitCallback(
    PFN_vkGetInstanceProcAddr getInstanceProcAddr, void* /*userdata*/)
{
    s_LoaderGIPA = getInstanceProcAddr;
    if (!s_LoaderGIPA)
    {
        ProbeLog("⛔ initWithProcAddr 为 null");
        return nullptr;
    }
    if (s_RealCreateInstance == nullptr)
        s_RealCreateInstance = (PFN_vkCreateInstance)s_LoaderGIPA(VK_NULL_HANDLE, "vkCreateInstance");

    ProbeLog("InterceptInitialization 回调已触发，返回 HookedGIPA");
    return &HookedGIPA;
}

bool VoxVk_InstallHook(IUnityInterfaces* interfaces)
{
    if (!interfaces) return false;

    s_VkIface = interfaces->Get<IUnityGraphicsVulkanV2>();
    if (!s_VkIface)
    {
        ProbeLog("❌ 拿不到 IUnityGraphicsVulkanV2（当前不是 Vulkan 后端？）");
        return false;
    }
    s_ProbeBits.fetch_or(VOXVK_PROBE_HAS_VK_IFACE, std::memory_order_acq_rel);
    ProbeLog("✅ 拿到 IUnityGraphicsVulkanV2，开始 InterceptInitialization");

    const bool ok = s_VkIface->InterceptInitialization(&OnInitCallback, nullptr);
    ProbeLog("InterceptInitialization → %s", ok ? "true" : "false");
    if (!ok)
    {
        // 插件加载晚于 Vulkan 设备创建。此时把已有设备信息记进日志，
        // 方便判断是"加载太晚"还是"根本不是 Vulkan"。
        const UnityVulkanInstance ui = s_VkIface->Instance();
        if (ui.instance != VK_NULL_HANDLE)
        {
            ProbeLog("已有 instance=%p device=%p（说明设备已创建，恢复拦截需改用 InterceptVulkanAPI）",
                     (void*)ui.instance, (void*)ui.device);
        }
        return false;
    }
    s_ProbeBits.fetch_or(VOXVK_PROBE_INTERCEPT_OK, std::memory_order_acq_rel);
    return true;
}

void VoxVk_RemoveHook()
{
    if (s_VkIface)
    {
        s_VkIface->RemoveInterceptInitialization(&OnInitCallback);
        s_VkIface = nullptr;
    }
    s_RtAvailable.store(false, std::memory_order_release);
    s_Ctx.ready = false;
}
