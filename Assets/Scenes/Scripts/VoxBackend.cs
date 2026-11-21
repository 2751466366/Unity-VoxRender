using System;
using UnityEngine;
using UnityEngine.Rendering;

/// <summary>
/// 光追后端前置条件判定（运行期一次性求值，之后只读）。
///
/// 工程只有 Vulkan 一条路：光追与 NGX DLSS 都在 VoxVkPlugin.dll 里（插件内置 NGX Vulkan 后端），
/// 不再有 D3D12 分支，也不再需要在 P/Invoke 边界做 DLL 二选一。
///
/// 判定依据 = 当前活动的 GraphicsDeviceType：
///   - Vulkan ：RtEligible=true，VoxPathTracer 进入光追通路
///   - 其它（D3D11/D3D12/OpenGL）：RtEligible=false，VoxPathTracer 置 Unavailable，
///     CameraRender 回退到 SVO_PathTracing.compute
///
/// 注意 visibility：**必须 public**。Editor 侧工具（VoxBrickStats 等）编译在
/// Assembly-CSharp-Editor，与 Assembly-CSharp 是两个程序集，internal 会让它们编译失败。
/// </summary>
public static class VoxBackend
{
    /// <summary>当前活动后端是 Vulkan（VoxVkPlugin.dll）。</summary>
    public static readonly bool UseVulkan =
        SystemInfo.graphicsDeviceType == GraphicsDeviceType.Vulkan;

    /// <summary>是否有可用的硬件光追后端（决定 VoxPathTracer 是否进入 RT 通路）。</summary>
    public static bool RtEligible => UseVulkan;

    /// <summary>后端名（日志/诊断用）。</summary>
    public static string Name => UseVulkan ? "Vulkan" : "None";

    /// <summary>着色器二进制名（插件在 DLL 同目录查找）。</summary>
    public static string ShaderBinaryName => "voxel_pathtracing.spv";

    /// <summary>
    /// 启动横幅：一次性打印后端选择结果，便于在 Editor.log 里确认走的是哪条路。
    /// </summary>
    public static void LogBanner()
    {
        Debug.Log($"[VoxBackend] 图形 API={SystemInfo.graphicsDeviceType}，RT 后端={Name}，" +
                  $"DLSS=VoxVkPlugin(内置 NGX Vulkan)，着色器={ShaderBinaryName}，RT 可用={RtEligible}");
    }
}
