using System;
using System.Runtime.InteropServices;
using UnityEngine;
using UnityEngine.Rendering;

/// <summary>
/// 光追插件的 P/Invoke 封装 —— 插件固定为 VoxVkPlugin.dll（Vulkan 光追 + 内置 NGX DLSS）。
///
/// 契约对齐:NativePlugins/VoxVkPlugin/src/VoxRTPluginAPI.h
///   - 结构体字段顺序/宽度必须与 C++ 完全一致(LayoutKind.Sequential, 默认 Pack)
///   - GPU 操作(BUILD_SCENE / UPDATE_VOXELS / RENDER)必须经
///     CommandBuffer.IssuePluginEventAndData 在 Unity 渲染线程执行；
///     查询接口(GetState / GetCapability / GetStats)主线程随时可调
///
/// 数据指针生命周期:
///   - BUILD_SCENE 的体素/材质/自发光数组由 C# 侧 pin 住，事件返回即释放
///   - RENDER 的矩阵块为持久 HGlobal（渲染线程异步消费），由 VoxPathTracer 持有
///
/// 封送辅助一律复用 DLSSInterop 的既有实现（AllocStruct / WriteStruct / AllocWideString），
/// 不在本文件重复实现。
/// </summary>
public static class VoxRTInterop
{
    // ---- 编译期常量(必须与 VoxRTPluginAPI.h / voxel_common.hlsli 三处一致)----
    public const int BrickSize = 8;
    public const int BrickCells = 512;
    public const int BrickOccU32 = 16;
    public const int ChunkSize = 64;
    public const int BricksPerChunkAxis = 8;
    public const int BricksPerChunk = 512;
    public const int MaxBricks = 4000000;

    // ---- RenderDesc.writeGuides 位掩码(与 VOXRT_GUIDE_* 一致)----
    /// <summary>写 MV(u1) + 深度(u2)。DLSS SR / RR 都必须置位。</summary>
    public const int GuideMotionDepth = 1 << 0;
    /// <summary>写 RR 引导面(u3/u4/u5) + 大幅放宽萤火虫钳制。仅 RR 模式置位。</summary>
    public const int GuideRR          = 1 << 1;

    // ---- 渲染事件 ID(与 VoxRTPluginAPI.h 一致)----
    public const int EventInit         = unchecked((int)0x56540001);
    public const int EventBuildScene   = unchecked((int)0x56540002);
    public const int EventUpdateVoxels = unchecked((int)0x56540003);
    public const int EventRender       = unchecked((int)0x56540004);
    public const int EventReleaseScene = unchecked((int)0x56540005);
    public const int EventShutdown     = unchecked((int)0x56540006);
    /// <summary>运行期更新 NEE 自发光光源表（删除发光体素后重建，不改 AS）</summary>
    public const int EventUpdateEmissive = unchecked((int)0x56540007);
    /// <summary>Vulkan Bloom 后处理（在 DLSS evaluate 之后 / 无 DLSS 时在 RENDER 之后）</summary>
    public const int EventPost = unchecked((int)0x56540008);
    /// <summary>失稳岛脱离：清静态砖岛位 + 岛砖副本进动态区 + 建岛 BLAS + TLAS UPDATE（同步）</summary>
    public const int EventDetachIsland = unchecked((int)0x56540009);
    /// <summary>更新动态岛实例位姿（instances transform + chunkTable 行 + TLAS UPDATE）</summary>
    public const int EventUpdateDynamic = unchecked((int)0x5654000A);

    // ---- 动态岛容量（必须与 VoxRTPluginAPI.h 的 VOXRT_DYN_* 一致）----
    /// <summary>动态砖区容量（岛砖副本追加；= VOXRT_DYN_BRICK_CAP）</summary>
    public const int DynBrickCapacity = 262144;
    /// <summary>动态实例槽数（1 岛 = 1 槽，落定冻结后不回收；= VOXRT_DYN_INST_CAP）</summary>
    public const int DynInstCapacity = 2048;

    // ---- 插件状态(RT_GetState 返回值)----
    public const int StateNotInitialized = 0;
    public const int StateInitSucceeded  = 1;
    public const int StateReady          = 2;
    public const int StateInitFailed     = -1;
    public const int StateSceneFailed    = -2;
    public const int StateDeviceLost     = -3;

    // ---- 事件数据结构 ----

    /// <summary>RT_EVENT_INIT：shaderPath 为持久 UTF-16 缓冲指针（null = DLL 同目录）。</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct InitData
    {
        public IntPtr shaderPath;
        public int    reserved;
    }

    /// <summary>RT_EVENT_BUILD_SCENE：体素/材质数组为 pin 内存，插件只读不持有。</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct SceneDesc
    {
        public IntPtr voxels;             // VoxelElement[16B]
        public int    voxelCount;
        public IntPtr materials;          // MaterialElement[48B]
        public int    materialCount;
        public IntPtr emissiveLights;     // float4[]
        public IntPtr emissiveAlias;      // float2[]
        public int    emissiveCount;
        public float  emissiveTotalPower;
        public int    rootMinX;
        public int    rootMinY;
        public int    rootMinZ;
        public float  voxelScale;
        public int    svoDepth;
    }

    /// <summary>
    /// RT_EVENT_UPDATE_VOXELS：int4 { x, y, z, matIndex(-1=删除) }。
    /// (x,y,z) 是**场景空间绝对整数体素坐标**（与 VoxelElement.worldPos 同源，
    /// 不是相对 rootMin 的 grid 坐标）；插件内部自行减 rootMin 后再定位砖。
    /// </summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct VoxelDelta
    {
        public IntPtr edits;
        public int    editCount;
    }

    /// <summary>
    /// RT_EVENT_UPDATE_EMISSIVE：运行期更新 NEE 自发光光源表（删除发光体素后重建）。
    /// lights = float4[] (xyz=grid coord, w=matIndex)；alias = float2[] (x=prob, y=alias)。
    /// count 不得超过 BUILD_SCENE 时的初始 emissiveCount 容量（删除只减不增）。
    /// 数据块由 C# 侧晚数帧释放（渲染线程异步消费）。
    /// </summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct EmissiveUpdate
    {
        public IntPtr lights;
        public IntPtr alias;
        public int    count;
        public float  totalPower;
    }

    /// <summary>
    /// RT_EVENT_DETACH_ISLAND：bricks 指向的手工布局数组为
    /// RTDetachBrick[76B] = int32 bx,by,bz + uint32 islandOcc[16]（见 VoxRTPluginAPI.h）。
    /// outStatus：插件写 1=成功 / 0=失败。事件同步返回。
    /// </summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct DetachIslandDesc
    {
        public int    instanceSlot;
        public int    brickCount;
        public IntPtr bricks;
        public IntPtr outStatus;
    }

    /// <summary>RTDetachBrick 的字节步长（3×int32 + 16×uint32）。</summary>
    public const int DetachBrickBytes = 3 * 4 + 16 * 4; // 76

    /// <summary>
    /// RT_EVENT_UPDATE_DYNAMIC：items 指向手工布局数组
    /// RTDynamicTransform[56B] = int32 slot, int32 active, float row0[4], row1[4], row2[4]（见 VoxRTPluginAPI.h）。
    /// </summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct SetDynamicDesc
    {
        public IntPtr items;
        public int    count;
        public int    reserved;
    }

    /// <summary>RTDynamicTransform 的字节步长（2×int32 + 12×float）。</summary>
    public const int DynamicTransformBytes = 2 * 4 + 12 * 4; // 56

    /// <summary>RT_EVENT_RENDER：矩阵指针必须指向持久 16-float 块（列主序）。</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct RenderDesc
    {
        public IntPtr invVP;
        public IntPtr curVP;
        public IntPtr prevVP;
        public IntPtr cameraPos;
        public IntPtr sunDir;
        public IntPtr sunColor;
        public IntPtr skyColor;
        public int    hasSun;
        public int    hasSkyCube;
        public IntPtr skyCubemap;
        public IntPtr colorRT;
        public IntPtr mvRT;
        public IntPtr depthRT;
        public IntPtr diffuseAlbedoRT;
        public IntPtr specularAlbedoRT;
        public IntPtr normalRoughnessRT;
        public float  jitterX;
        public float  jitterY;
        public int    width;
        public int    height;
        public int    maxDepth;
        public int    frameIndex;
        public int    reset;
        /// <summary>引导面位掩码(GuideMotionDepth | GuideRR)，0 = 纯时域累积回退。</summary>
        public int    writeGuides;
        /// <summary>自发光体素亮度增益（<=0 按 1.0 处理），映射到 shader g_Flags.z。</summary>
        public float  emissiveScale;
    }

    /// <summary>RT_EVENT_POST：Bloom 后处理（colorRT 原地读+写，插件内部维护 bloom mip 链）。</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct PostDesc
    {
        public IntPtr colorRT;
        public int    width;
        public int    height;
        public float  threshold;
        public float  intensity;
        public float  softKnee;
        public int    enabled;
        public int    reserved;
    }

    /// <summary>能力信息（只读查询）。</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct Capability
    {
        public int raytracingTier;
        public int hasRayQuery;
        public int maxBrickPrimitives;
        public int reserved;
    }

    /// <summary>场景统计（只读查询）。</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct Stats
    {
        public int   brickCount;
        public int   solidBrickCount;
        public int   chunkCount;
        public int   perCellBrickCount;
        public long  blasBytes;
        public long  tlasBytes;
        // ---- 动态岛（DETACH_ISLAND / UPDATE_DYNAMIC）----
        public int   dynamicInstanceCapacity;
        public int   dynamicInstanceUsed;
        public int   dynamicBrickCapacity;
        public int   dynamicBrickUsed;
    }

    // ========================================================================
    //  C 导出接口（插件固定为 VoxVkPlugin.dll）
    // ========================================================================
    [DllImport("VoxVkPlugin")] public static extern IntPtr RT_GetRenderEventFunc();
    [DllImport("VoxVkPlugin")] public static extern int    RT_GetState();
    [DllImport("VoxVkPlugin")] public static extern int    RT_GetCapability(out Capability outCapability);
    [DllImport("VoxVkPlugin")] public static extern IntPtr RT_GetLastMessage(); // const char*
    [DllImport("VoxVkPlugin")] public static extern void   RT_GetStats(out Stats outStats);

    /// <summary>读取插件最近诊断信息(ANSI)。</summary>
    public static string GetLastMessageManaged()
    {
        try
        {
            IntPtr p = RT_GetLastMessage();
            return (p != IntPtr.Zero) ? Marshal.PtrToStringAnsi(p) : "";
        }
        catch (Exception) { return ""; }
    }

    /// <summary>把渲染事件插入 Unity 命令流(渲染线程执行，与前后 dispatch 严格保序)。</summary>
    public static void IssuePluginEvent(CommandBuffer cb, int eventId, IntPtr data)
    {
        IntPtr fn = RT_GetRenderEventFunc();
        if (fn == IntPtr.Zero) return;   // 后端 DLL 未部署：静默丢弃，不打断命令流
        cb.IssuePluginEventAndData(fn, eventId, data);
    }

    /// <summary>
    /// 把 Unity Matrix4x4 按**列主序**（Unity 自身内存序）写入 16 float 持久块。
    /// 插件侧 HLSL 以默认 column_major 读取，与 Shader.SetMatrix 行为一致。
    /// </summary>
    public static void FlattenMatrixColumnMajor(Matrix4x4 m, float[] dst, int offset)
    {
        dst[offset + 0]  = m.m00; dst[offset + 1]  = m.m10; dst[offset + 2]  = m.m20; dst[offset + 3]  = m.m30;
        dst[offset + 4]  = m.m01; dst[offset + 5]  = m.m11; dst[offset + 6]  = m.m21; dst[offset + 7]  = m.m31;
        dst[offset + 8]  = m.m02; dst[offset + 9]  = m.m12; dst[offset + 10] = m.m22; dst[offset + 11] = m.m32;
        dst[offset + 12] = m.m03; dst[offset + 13] = m.m13; dst[offset + 14] = m.m23; dst[offset + 15] = m.m33;
    }
}
