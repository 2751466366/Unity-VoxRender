// ============================================================================
//  VoxVkProbe.h — Vulkan 设备拦截与能力探测（P0 硬门禁）
//
//  职责:
//    1. 在 Unity 创建 VkInstance / VkDevice 之前挂上 vkGetInstanceProcAddr 钩子
//    2. 给 VkDeviceCreateInfo 追加 RT 所需的 device extension + feature 链
//    3. 记录「Unity 到底给不给拦截机会」以及设备真实能力，供 P0 验收
//
//  为什么必须拦截:
//    Editor.log 实测 VK_KHR_ray_tracing_pipeline [enabled=0] —— Unity 自己不启用 RT，
//    而 device extension / feature 只能在 vkCreateDevice 那一刻生效，事后无法补开。
//
//  ⚠ 拦截函数里绝不允许抛异常/长阻塞：Unity 正在创建设备，任何异常都会让编辑器起不来。
//     全部 Vulkan 入口经 vkGetInstanceProcAddr / vkGetDeviceProcAddr 获取（VK_NO_PROTOTYPES）。
// ============================================================================

#pragma once

#include <cstdint>

// 探针结论位掩码（Vlk_ProbeResult 返回值，也写进日志尾部）
enum VoxVkProbeBit
{
    VOXVK_PROBE_HAS_VK_IFACE      = 1u << 0,  // UnityPluginLoad 拿到 IUnityGraphicsVulkanV2
    VOXVK_PROBE_INTERCEPT_OK      = 1u << 1,  // InterceptInitialization 返回 true
    VOXVK_PROBE_INSTANCE_HIT      = 1u << 2,  // 钩子看到 vkCreateInstance
    VOXVK_PROBE_DEVICE_HIT        = 1u << 3,  // 钩子看到 vkCreateDevice
    VOXVK_PROBE_EXT_AS            = 1u << 4,  // 设备有 VK_KHR_acceleration_structure
    VOXVK_PROBE_EXT_RT_PIPELINE   = 1u << 5,  // 设备有 VK_KHR_ray_tracing_pipeline
    VOXVK_PROBE_EXT_DEFERRED      = 1u << 6,  // 设备有 VK_KHR_deferred_host_operations
    VOXVK_PROBE_EXT_BDA           = 1u << 7,  // 设备有 VK_KHR_buffer_device_address
    VOXVK_PROBE_DEVICE_CREATED    = 1u << 8,  // 带我们的扩展创建设备成功
    VOXVK_PROBE_TRACE_RAYS_FN     = 1u << 9,  // vkCmdTraceRaysKHR 可解析
    VOXVK_PROBE_ALL_OK            = 0x3FF,
};

// 由探针 DLL 导出供 C# 侧轮询（0 = 还没跑到，见 VoxVkProbeBit）
extern "C" __declspec(dllexport) int  Vlk_ProbeResult();
extern "C" __declspec(dllexport) void Vlk_ProbeSetLogPath(const wchar_t* path);

// 像素回读参考信号（与 Unity 回读回路无关，详见 VoxVkRender.cpp）：
//   out4 = 中心像素 RGBA；atX/atY = 该像素的坐标；返回 1 = 已填。
extern "C" __declspec(dllexport) int  Vlk_LastPixel(float* out4, unsigned* atX, unsigned* atY);

// 运行时切诊断档位（−1 = 恢复用 vox_vk.cfg 的值）。
// cfg 只在 INIT 读一次，而每改一次 cfg 都要重启 Unity；用它可以在一个进程内把多个档位扫一遍。
extern "C" __declspec(dllexport) void Vlk_SetDiagLevel(int level);
