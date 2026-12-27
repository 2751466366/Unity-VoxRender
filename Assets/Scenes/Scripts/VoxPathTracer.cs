using System;
using System.Collections.Generic;
using System.Linq;
using System.Runtime.InteropServices;
using UnityEngine;
using UnityEngine.Rendering;

/// <summary>
/// 体素路径追踪后端（VoxVkPlugin.dll）的托管侧：状态机 + 事件调度 + 资源生命周期。
///
/// 执行模型
///   - INIT / BUILD_SCENE / SHUTDOWN 这类低频、需要立即生效的操作各自发一条 CommandBuffer
///     并 ExecuteCommandBuffer（与 CameraRender.TryInitDLSS 同风格）；
///   - RENDER 只往调用方传入的 CommandBuffer 里**追加**事件，由 CameraRender 与 DLSS evaluate
///     合并到同一条 CB，保证「光追先于 evaluate」的时序；
///   - 所有交给插件的事件数据都放在**持久非托管块**里：渲染线程异步消费，事件返回后不得立即释放。
///     矩阵/向量/描述符走双缓冲轮转，编辑增量块延迟若干帧释放。
///
/// 失败策略
///   任何一步失败 → Phase.Unavailable + 单次 Debug.LogWarning；此后 TryInitialize / TryBuildScene /
///   SubmitRender 全部返回 false，CameraRender 本帧不输出 PT（显示 Unity 场景）。
/// </summary>
public sealed class VoxPathTracer
{
    // ============================================================
    //  常量
    // ============================================================

    /// <summary>矩阵块布局：invVP / curVP / prevVP 各 16 float。</summary>
    private const int MatrixFloats = 16 * 3;
    /// <summary>向量块布局：cameraPos / sunDir / sunColor / skyColor 各占 4 float（对齐用）。</summary>
    private const int VecFloats = 4 * 4;
    /// <summary>描述符双缓冲槽数（渲染线程异步消费，与下一帧主线程覆写错开）。</summary>
    private const int RenderSlotCount = 2;
    /// <summary>编辑增量块延迟释放帧数（远大于命令列表在飞行中的窗口）。</summary>
    private const int EditRetireFrames = 4;
    /// <summary>单次 UPDATE_VOXELS 事件最多携带的编辑条数（超出的留到下帧继续发：划线删穿可能一次几万条）。</summary>
    private const int MaxEditsPerUpdate = 1 << 14;
    /// <summary>待发编辑队列安全上限（防失控；超出丢弃并告警）。</summary>
    private const int MaxQueuedEdits = 1 << 21;
    /// <summary>Emissive 材质类型判别阈值（MaterialElement.type == 3）。</summary>
    private const float EmissiveTypeValue = 3f;

    // ============================================================
    //  状态
    // ============================================================

    /// <summary>后端状态机阶段（仅用于日志与调度；权威状态始终来自 RT_GetState）。</summary>
    public enum Phase
    {
        Idle,          // 尚未发 INIT
        InitPending,   // INIT 已发，等待 RT_GetState 转 INIT_SUCCEEDED
        ScenePending,  // Pipeline 就绪，等待 BUILD_SCENE
        Rendering,     // 场景就绪，可 SubmitRender
        Unavailable,   // 任意一步失败 → 永久不可用（不再输出光追画面）
    }

    /// <summary>单帧渲染参数（由 CameraRender 填充，避免超长参数表）。</summary>
    public struct RenderParams
    {
        public int   width;        // 内部渲染分辨率（DLSS 档位决定）
        public int   height;
        public int   maxDepth;     // 最大弹射次数
        public int   frameIndex;   // 外部帧号（仅用于日志；插件侧一律改用自有的 renderFrameCount）
        public bool  reset;        // 丢弃累积历史（与 renderFrameCount==0 取或）
        public int   guideMask;    // VoxRTInterop.GuideMotionDepth / GuideRR 的位或

        public Matrix4x4 invVP;    // 裁剪 → 世界（反投影主射线）
        public Matrix4x4 curVP;    // 当前帧 VP（含 jitter，用于 MV）
        public Matrix4x4 prevVP;   // 上一帧 VP（含 jitter，用于 MV）

        public Vector3 cameraPos;
        public Vector3 sunDir;     // 指向光源
        public Vector3 sunColor;   // 颜色 × 强度
        public bool    hasSun;
        public Vector3 skyColor;   // 无 Cubemap 时的回退天空色
        public Cubemap skyCubemap;

        public RenderTexture colorRT;           // HDR 颜色输出（必需）
        public RenderTexture mvRT;              // 像素空间 MV（SR/RR 需要）
        public RenderTexture depthRT;           // hardware depth（SR/RR 需要）
        public RenderTexture diffuseAlbedoRT;   // RR 引导面
        public RenderTexture specularAlbedoRT;  // RR 引导面
        public RenderTexture normalRoughnessRT; // RR 引导面

        public float jitterX;      // 渲染像素空间抖动
        public float jitterY;
        public float emissiveScale; // 自发光体素亮度增益（<=0 按 1.0）
    }

    /// <summary>
    /// 动态岛位姿条目（送插件 RT_EVENT_UPDATE_DYNAMIC）。
    /// row0..2 为岛在 **grid 空间** 的 3×4 行主序变换：p' = R·p + t。
    /// </summary>
    public struct DynamicIslandPose
    {
        public int slot;
        public bool active;
        public Vector4 row0;
        public Vector4 row1;
        public Vector4 row2;
    }

    private Phase phase = Phase.Idle;
    private int   lastState = VoxRTInterop.StateNotInitialized;
    private bool  initAttempted;
    private bool  sceneDirty = true;
    private bool  editOverflowLogged;
    private int   frameCounter;
    private int   lastReportedBrickCount = -1;
    // 光追后端**自有的**渲染帧序号（与 CameraRender.pathTracingFrameCount 无关）。
    // 原因：插件累积缓冲随 BUILD_SCENE 重建，若沿用“整个相机生命周期”的帧号，
    //       shader 里 totalSamples = frameIndex+1 会远大于实际样本数 → 画面被稀释成黑色。
    private int   renderFrameCount;

    // ---- 持久非托管块 ----
    private IntPtr initDataPtr  = IntPtr.Zero;
    private IntPtr sceneDescPtr = IntPtr.Zero;
    private readonly IntPtr[] dynamicDescPtrs = new IntPtr[2];
    private int dynamicDescIdx;
    private readonly List<DynamicIslandPose> pendingDynamicPoses = new List<DynamicIslandPose>(16);
    private readonly float[] dynamicFloatScratch = new float[12];

    // ---- 失稳岛脱离请求队列（下一帧 RENDER 前的 CB 内发送；结果由调用方轮询）----
    private sealed class DetachRequest
    {
        public int id;
        public int slot;
        public int brickCount;
        public IntPtr bricksPtr;
        public IntPtr statusPtr;   // -1 = 未处理；插件写 0 失败 / 1 成功
        public IntPtr descPtr;
        public bool issued;
    }
    private readonly List<DetachRequest> detachRequests = new List<DetachRequest>();
    private readonly List<DetachRequest> zombieDetachRequests = new List<DetachRequest>();
    private int nextDetachRequestId = 1;
    private readonly IntPtr[] renderDescPtrs = new IntPtr[RenderSlotCount];
    private readonly IntPtr[] matrixPtrs     = new IntPtr[RenderSlotCount];
    private readonly IntPtr[] vecPtrs        = new IntPtr[RenderSlotCount];
    private readonly IntPtr[] voxelDeltaPtrs = new IntPtr[2];
    private readonly IntPtr[] postDescPtrs   = new IntPtr[RenderSlotCount];
    private int renderSlotIdx;
    private int voxelDeltaIdx;
    private int postDescIdx;

    // ---- 托管暂存缓冲（避免每帧 GC）----
    private readonly float[] matrixScratch = new float[MatrixFloats];
    private readonly float[] vecScratch    = new float[VecFloats];
    private readonly List<int> pendingEdits = new List<int>(256);   // x,y,z,mat 连续存放
    private readonly List<KeyValuePair<int, IntPtr>> retiredEditBlocks = new List<KeyValuePair<int, IntPtr>>();
    private readonly List<int> emissiveIdx = new List<int>();

    // ---- 运行期自发光光源表（删除发光体素后重建 NEE 表）----
    private MaterialElement[] sceneMaterials;       // BUILD_SCENE 时的材质副本（重建光源表用）
    private Vector3Int sceneRootMin;                // BUILD_SCENE 推导的 rootMin（光源 grid 坐标 = scenePos - rootMin）
    private int emissiveCapacity;                   // BUILD_SCENE 分配的 GPU 光源表容量（删除只减不增）
    private readonly Dictionary<Vector3Int, int> emissiveVoxels = new Dictionary<Vector3Int, int>(); // 运行期仍存在的发光体素：scenePos → matIndex
    private bool emissiveDirty;                     // 有发光体素被删 → 下一帧 SubmitRender 重建并更新 GPU 光源表

    // ---- BUILD_SCENE 的 pin / HGlobal：跨帧释放（渲染线程可能仍在读）----
    private GCHandle buildVoxelPin;
    private GCHandle buildMaterialPin;
    private IntPtr   buildEmissiveLightsPtr = IntPtr.Zero;
    private IntPtr   buildEmissiveAliasPtr  = IntPtr.Zero;

    /// <summary>当前阶段（只读，供 CameraRender 打日志/调试）。</summary>
    public Phase CurrentPhase => phase;

    /// <summary>是否已彻底不可用（此后恒不输出光追画面）。</summary>
    public bool IsUnavailable => phase == Phase.Unavailable;

    /// <summary>最近一次读取到的插件状态码（调试用）。</summary>
    public int LastPluginState => lastState;

    // ============================================================
    //  对外入口
    // ============================================================

    /// <summary>
    /// 推进 INIT 状态机。首次调用只发事件并返回 false（状态下一帧可见，与 DLSS 集成同一约定）。
    /// 返回 true 表示插件已过 INIT（可继续 TryBuildScene）。
    /// </summary>
    public bool TryInitialize(int outW, int outH)
    {
        if (phase == Phase.Unavailable) return false;

        if (!initAttempted)
        {
            initAttempted = true;
            SetPhase(Phase.InitPending);
            IssueInit(outW, outH);
            return false;
        }

        if (!RefreshState()) return false;

        if (lastState < 0)
        {
            Fail($"INIT 失败(state={lastState}): {VoxRTInterop.GetLastMessageManaged()}");
            return false;
        }

        if (lastState == VoxRTInterop.StateReady) return true;

        // INIT_SUCCEEDED：Pipeline 就绪，等 BUILD_SCENE
        if (lastState == VoxRTInterop.StateInitSucceeded && phase == Phase.InitPending)
        {
            SetPhase(Phase.ScenePending);
            LogCapability();
        }

        return lastState >= VoxRTInterop.StateInitSucceeded;
    }

    /// <summary>
    /// 需要时发起 BUILD_SCENE（纯 CPU 砖化 + BLAS/TLAS 构建，VoxScene 重新 Bake 后执行一次）。
    /// 返回值 = 插件是否已 READY **且**场景已构建；发起构建的这一帧返回 false，
    /// CameraRender 当帧不输出 PT，下一帧再开始光追渲染。
    ///
    /// 说明：rootMin 由本方法按「活跃体素最小角」自算，与插件内部的自算结果完全一致。
    /// </summary>
    public bool TryBuildScene(IReadOnlyList<VoxelElement> voxels,
                              IReadOnlyList<MaterialElement> materials,
                              float voxelScale)
    {
        if (phase == Phase.Unavailable) return false;
        if (!RefreshState()) return false;

        if (lastState < 0)
        {
            Fail($"插件状态异常(state={lastState}): {VoxRTInterop.GetLastMessageManaged()}");
            return false;
        }

        if (lastState == VoxRTInterop.StateReady && !sceneDirty)
        {
            // READY 说明 BUILD_SCENE 已在渲染线程执行完毕，pin/HGlobal 可以放掉。
            // 启动序列（CameraRender.RunStartupSequence）构建完到第一次 SubmitRender 之间可能隔很久，
            // 若只在 SubmitRender 里释放，pinned 的整份体素数组会长期阻止 GC 压缩。
            ReleaseBuildPins();
            if (phase != Phase.Rendering)
            {
                SetPhase(Phase.Rendering);
                LogStats();
            }
            return true;
        }

        if (!sceneDirty) return false;                                  // INIT 尚未完成
        // INIT_SUCCEEDED = 首次构建；READY = 场景重建后重新构建（插件内部会先释放旧场景）
        if (lastState != VoxRTInterop.StateInitSucceeded &&
            lastState != VoxRTInterop.StateReady) return false;

        if (voxels == null || voxels.Count == 0) return false;
        if (materials == null || materials.Count == 0) return false;

        // 本次无论成败都不再重试：失败会通过 Unavailable 兜住，避免每帧刷屏
        sceneDirty = false;
        IssueBuildScene(voxels, materials, voxelScale);
        return false;
    }

    /// <summary>
    /// 往调用方传入的 CommandBuffer 追加 [UPDATE_VOXELS]（若有累积编辑）+ [RENDER]。
    /// **不自己 Execute**：由 CameraRender 与 DLSS evaluate 合并到同一条 CB 后统一提交。
    /// 返回 false 时本帧不输出 PT（调用方回退 Unity 场景显示）。
    /// </summary>
    public bool SubmitRender(CommandBuffer cb, in RenderParams p)
    {
        if (cb == null || phase == Phase.Unavailable) return false;
        if (!RefreshState()) return false;
        if (lastState != VoxRTInterop.StateReady) return false;

        frameCounter++;
        renderFrameCount++;

        // BUILD_SCENE 已跨帧执行完毕，pin/HGlobal 可以安全释放（22M 体素约 352MB，尽早还回去）
        ReleaseBuildPins();
        RetireEditBlocks();

        // 已废弃的脱离请求（上一帧已发出的事件已执行完）→ 回收
        for (int i = 0; i < zombieDetachRequests.Count; i++) FreeDetachRequest(zombieDetachRequests[i]);
        zombieDetachRequests.Clear();

        // 0. 失稳岛脱离（必须先于 UPDATE_VOXELS / RENDER；插件侧静态清岛位 + 岛 BLAS + TLAS UPDATE）
        if (detachRequests.Count > 0) IssuePendingDetaches(cb);

        // 1. 编辑增量必须严格先于 RENDER（同一 CB 内自然有序，且不重建 BLAS）
        if (pendingEdits.Count >= 4) IssueUpdateVoxels(cb);

        // 2. 自发光光源表（删除发光体素后重建）同样先于 RENDER
        if (emissiveDirty) IssueUpdateEmissive(cb);

        // 2.5 动态岛位姿（失稳岛刚体运动；每帧仅当有 awake 岛时发送）同样先于 RENDER
        if (pendingDynamicPoses.Count > 0) IssueUpdateDynamic(cb);

        // 3. 渲染
        IntPtr descPtr = WriteRenderDesc(p);
        VoxRTInterop.IssuePluginEvent(cb, VoxRTInterop.EventRender, descPtr);
        return true;
    }

    /// <summary>
    /// 往调用方 CommandBuffer 追加 RT_EVENT_POST（Vulkan Bloom）事件。
    /// 必须在 RENDER / DLSS evaluate **之后** 追加：colorRT 传本帧最终颜色图
    /// （DLSS 就绪时 dlssOutputRT，否则 pathTracingRT）；结果原地写回，不新增 Unity RT。
    /// 返回 false 时跳过（未传图或后端已不可用），不打断主流程。
    /// </summary>
    public bool SubmitPost(CommandBuffer cb, RenderTexture colorRT,
                           float threshold, float intensity, float softKnee, bool enabled)
    {
        if (cb == null || colorRT == null || phase == Phase.Unavailable) return false;
        if (phase != Phase.Rendering) return false;

        int slot = 1 - postDescIdx;
        postDescIdx = slot;
        if (postDescPtrs[slot] == IntPtr.Zero)
            postDescPtrs[slot] = Marshal.AllocHGlobal(Marshal.SizeOf<VoxRTInterop.PostDesc>());

        var desc = new VoxRTInterop.PostDesc
        {
            colorRT   = colorRT.GetNativeTexturePtr(),
            width     = colorRT.width,
            height    = colorRT.height,
            threshold = threshold,
            intensity = intensity,
            softKnee  = softKnee,
            enabled   = enabled ? 1 : 0,
            reserved  = 0,
        };
        DLSSInterop.WriteStruct(postDescPtrs[slot], ref desc);
        VoxRTInterop.IssuePluginEvent(cb, VoxRTInterop.EventPost, postDescPtrs[slot]);
        return true;
    }

    /// <summary>
    /// 累积一条体素编辑，下一帧 RENDER 前一次性随 RT_EVENT_UPDATE_VOXELS 发出。
    /// scenePos 是**场景空间绝对整数体素坐标**（= VoxelElement.worldPos，与 gridCoord + rootMinInt 等价）。
    /// matIndex &lt; 0 表示删除。
    /// </summary>
    public void NotifyVoxelRemoved(Vector3Int scenePos, int matIndex = -1)
    {
        if (phase == Phase.Unavailable) return;

        // 删到自发光体素 → 标记 NEE 光源表需要重建（下一帧 SubmitRender 里随 UPDATE_EMISSIVE 发出）
        if (emissiveVoxels.Count > 0 && emissiveVoxels.Remove(scenePos))
            emissiveDirty = true;

        if (pendingEdits.Count / 4 >= MaxQueuedEdits)
        {
            if (!editOverflowLogged)
            {
                editOverflowLogged = true;
                Debug.LogWarning($"[VoxPathTracer] 待发编辑超过安全上限 {MaxQueuedEdits} 条 → 超出的编辑本次丢弃" +
                                 "（修改会在下次 BUILD_SCENE 生效）");
            }
            return;
        }

        pendingEdits.Add(scenePos.x);
        pendingEdits.Add(scenePos.y);
        pendingEdits.Add(scenePos.z);
        pendingEdits.Add(matIndex);
    }

    /// <summary>标记场景需要重建（VoxScene 重新 Bake 后调用）。下次 TryBuildScene 会重发 BUILD_SCENE。</summary>
    public void RequestSceneRebuild()
    {
        sceneDirty = true;
        if (phase == Phase.Rendering) SetPhase(Phase.ScenePending);
    }

    // ============================================================
    //  动态岛（失稳岛脱离 / 每帧位姿同步）
    // ============================================================

    /// <summary>
    /// 排队一个失败的脱离开销：构建非托管 DetachBrick 数组 + status 指针（-1 哨兵）。
    /// 实际事件在下一帧 SubmitRender 的 CB 内（RENDER 之前）随 UPDATE_VOXELS 同模式发出，
    /// 结果由调用方用 <see cref="TryPollDetachResult"/> 轮询（插件写 0=失败 / 1=成功）。
    /// 返回请求 id（>=1）；失败返回 -1。
    /// </summary>
    public int RequestDetachIsland(int slot, IReadOnlyList<IslandBrickMask> bricks)
    {
        if (phase == Phase.Unavailable) return -1;
        if (bricks == null || bricks.Count == 0) return -1;
        if (slot < 0 || slot >= VoxRTInterop.DynInstCapacity) return -1;
        if (!RefreshState()) return -1;
        if (lastState != VoxRTInterop.StateReady) return -1;

        int count = bricks.Count;
        int stride = VoxRTInterop.DetachBrickBytes;
        IntPtr buf = Marshal.AllocHGlobal(stride * count);
        for (int i = 0; i < count; i++)
        {
            IslandBrickMask b = bricks[i];
            int off = i * stride;
            Marshal.WriteInt32(buf, off + 0, b.bx);
            Marshal.WriteInt32(buf, off + 4, b.by);
            Marshal.WriteInt32(buf, off + 8, b.bz);
            uint[] occ = b.occ;
            for (int w = 0; w < VoxRTInterop.BrickOccU32; w++)
            {
                uint v = (occ != null && w < occ.Length) ? occ[w] : 0u;
                Marshal.WriteInt32(buf, off + 12 + w * 4, unchecked((int)v));
            }
        }

        IntPtr statusPtr = Marshal.AllocHGlobal(4);
        Marshal.WriteInt32(statusPtr, -1);
        IntPtr descPtr = Marshal.AllocHGlobal(Marshal.SizeOf<VoxRTInterop.DetachIslandDesc>());

        var req = new DetachRequest
        {
            id = nextDetachRequestId++,
            slot = slot,
            brickCount = count,
            bricksPtr = buf,
            statusPtr = statusPtr,
            descPtr = descPtr,
            issued = false,
        };
        detachRequests.Add(req);
        return req.id;
    }

    /// <summary>
    /// 轮询脱离结果。返回 true = 已完成（success 有效），并回收请求非托管内存；
    /// 返回 false = 尚未发出或插件尚未处理完。
    /// </summary>
    public bool TryPollDetachResult(int requestId, out bool success)
    {
        success = false;
        for (int i = 0; i < detachRequests.Count; i++)
        {
            DetachRequest req = detachRequests[i];
            if (req.id != requestId) continue;
            if (!req.issued) return false;
            int st = Marshal.ReadInt32(req.statusPtr);
            if (st < 0) return false;
            success = (st == 1);
            FreeDetachRequest(req);
            detachRequests.RemoveAt(i);
            return true;
        }
        return true;   // 请求不存在（已被丢弃）→ 视为失败完成
    }

    /// <summary>丢弃全部未完成脱离请求（场景重建 / 世界失效时调用）。已发出的事件保留到下一帧回收。</summary>
    public void DropDetachRequests()
    {
        for (int i = 0; i < detachRequests.Count; i++)
        {
            DetachRequest req = detachRequests[i];
            if (req.issued) zombieDetachRequests.Add(req);
            else FreeDetachRequest(req);
        }
        detachRequests.Clear();
    }

    /// <summary>单帧最多送出去的 DETACH 砖数（超出的请求留到下帧，摊开 GPU 建岛 BLAS/TLAS UPDATE 的尖峰）。</summary>
    private const int DetachBricksPerRenderFrame = 8192;

    private void IssuePendingDetaches(CommandBuffer cb)
    {
        int bricksBudget = DetachBricksPerRenderFrame;
        bool anyIssued = false;
        for (int i = 0; i < detachRequests.Count; i++)
        {
            DetachRequest req = detachRequests[i];
            if (req.issued) continue;
            // 每帧砖预算：保证至少发 1 个（即便单岛超过预算），其余顺延到下一帧
            if (anyIssued && req.brickCount > bricksBudget) break;
            var desc = new VoxRTInterop.DetachIslandDesc
            {
                instanceSlot = req.slot,
                brickCount = req.brickCount,
                bricks = req.bricksPtr,
                outStatus = req.statusPtr,
            };
            DLSSInterop.WriteStruct(req.descPtr, ref desc);
            VoxRTInterop.IssuePluginEvent(cb, VoxRTInterop.EventDetachIsland, req.descPtr);
            req.issued = true;
            anyIssued = true;
            bricksBudget -= req.brickCount;
        }
    }

    private static void FreeDetachRequest(DetachRequest req)
    {
        if (req == null) return;
        if (req.bricksPtr != IntPtr.Zero) { Marshal.FreeHGlobal(req.bricksPtr); req.bricksPtr = IntPtr.Zero; }
        if (req.statusPtr != IntPtr.Zero) { Marshal.FreeHGlobal(req.statusPtr); req.statusPtr = IntPtr.Zero; }
        if (req.descPtr != IntPtr.Zero) { Marshal.FreeHGlobal(req.descPtr); req.descPtr = IntPtr.Zero; }
    }

    /// <summary>
    /// 暂存本帧动态岛位姿（下一帧 SubmitRender 时随 UPDATE_DYNAMIC 事件在 RENDER 前发出）。
    /// 调用方（VoxelIslandManager.LateUpdate）每帧传当前 awake 岛集合；下一次调用会整体替换。
    /// </summary>
    public void SetDynamicTransforms(IReadOnlyList<DynamicIslandPose> poses)
    {
        pendingDynamicPoses.Clear();
        if (poses == null) return;
        for (int i = 0; i < poses.Count; i++) pendingDynamicPoses.Add(poses[i]);
    }

    /// <summary>当前场景是否还有自发光体素（无则岛自发光簿记可整段跳过）。</summary>
    public bool HasEmissiveVoxels => emissiveVoxels.Count > 0;

    /// <summary>
    /// 岛体素脱离静态世界后的自发光簿记：从 NEE 光源表移除这些体素（不加 pendingEdits，
    /// 因为静态侧的删除已由插件的 DETACH_ISLAND 完成）。
    /// </summary>
    public void NotifyIslandDetachedEmissive(IReadOnlyList<Vector3Int> voxels)
    {
        if (phase == Phase.Unavailable || voxels == null || emissiveVoxels.Count == 0) return;
        for (int i = 0; i < voxels.Count; i++)
            if (emissiveVoxels.Remove(voxels[i])) emissiveDirty = true;
    }

    /// <summary>分帧切片版本：只处理 voxels[start..start+count) 一段（大岛的自发光簿记按帧预算摊销）。</summary>
    public void NotifyIslandDetachedEmissive(List<Vector3Int> voxels, int start, int count)
    {
        if (phase == Phase.Unavailable || voxels == null || emissiveVoxels.Count == 0) return;
        int end = Mathf.Min(voxels.Count, start + count);
        for (int i = start; i < end; i++)
            if (emissiveVoxels.Remove(voxels[i])) emissiveDirty = true;
    }

    private void IssueUpdateDynamic(CommandBuffer cb)
    {
        int count = pendingDynamicPoses.Count;
        if (count <= 0) { pendingDynamicPoses.Clear(); return; }

        int stride = VoxRTInterop.DynamicTransformBytes;
        IntPtr block = Marshal.AllocHGlobal(stride * count);
        for (int i = 0; i < count; i++)
        {
            DynamicIslandPose p = pendingDynamicPoses[i];
            int off = i * stride;
            Marshal.WriteInt32(block, off + 0, p.slot);
            Marshal.WriteInt32(block, off + 4, p.active ? 1 : 0);
            float[] f = dynamicFloatScratch;
            f[0] = p.row0.x; f[1] = p.row0.y; f[2] = p.row0.z; f[3] = p.row0.w;
            f[4] = p.row1.x; f[5] = p.row1.y; f[6] = p.row1.z; f[7] = p.row1.w;
            f[8] = p.row2.x; f[9] = p.row2.y; f[10] = p.row2.z; f[11] = p.row2.w;
            Marshal.Copy(f, 0, IntPtr.Add(block, off + 8), 12);
        }
        // 渲染线程异步消费 → 延迟释放（与编辑块同一回收队列）
        retiredEditBlocks.Add(new KeyValuePair<int, IntPtr>(frameCounter, block));

        int slot = 1 - dynamicDescIdx;
        dynamicDescIdx = slot;
        if (dynamicDescPtrs[slot] == IntPtr.Zero)
            dynamicDescPtrs[slot] = Marshal.AllocHGlobal(Marshal.SizeOf<VoxRTInterop.SetDynamicDesc>());
        var desc = new VoxRTInterop.SetDynamicDesc { items = block, count = count, reserved = 0 };
        DLSSInterop.WriteStruct(dynamicDescPtrs[slot], ref desc);
        VoxRTInterop.IssuePluginEvent(cb, VoxRTInterop.EventUpdateDynamic, dynamicDescPtrs[slot]);
        pendingDynamicPoses.Clear();
    }

    /// <summary>释放插件资源与全部持久非托管块；可重复调用（OnEnable 会重新走 INIT）。</summary>
    public void Shutdown()
    {
        if (initAttempted && phase != Phase.Unavailable)
        {
            try
            {
                var cb = new CommandBuffer { name = "VoxRT Shutdown" };
                VoxRTInterop.IssuePluginEvent(cb, VoxRTInterop.EventShutdown, IntPtr.Zero);
                Graphics.ExecuteCommandBuffer(cb);
                cb.Dispose();
            }
            catch (Exception) { /* 卸载阶段尽力而为 */ }
        }

        ReleaseBuildPins();
        for (int i = 0; i < retiredEditBlocks.Count; i++)
            Marshal.FreeHGlobal(retiredEditBlocks[i].Value);
        retiredEditBlocks.Clear();

        FreeHGlobal(ref initDataPtr);
        FreeHGlobal(ref sceneDescPtr);
        for (int i = 0; i < detachRequests.Count; i++) FreeDetachRequest(detachRequests[i]);
        detachRequests.Clear();
        for (int i = 0; i < zombieDetachRequests.Count; i++) FreeDetachRequest(zombieDetachRequests[i]);
        zombieDetachRequests.Clear();
        for (int i = 0; i < dynamicDescPtrs.Length; i++)
            FreeHGlobal(ref dynamicDescPtrs[i]);
        pendingDynamicPoses.Clear();
        dynamicDescIdx = 0;
        for (int i = 0; i < RenderSlotCount; i++)
        {
            FreeHGlobal(ref renderDescPtrs[i]);
            FreeHGlobal(ref matrixPtrs[i]);
            FreeHGlobal(ref vecPtrs[i]);
            FreeHGlobal(ref postDescPtrs[i]);
        }
        for (int i = 0; i < voxelDeltaPtrs.Length; i++)
            FreeHGlobal(ref voxelDeltaPtrs[i]);

        pendingEdits.Clear();
        emissiveIdx.Clear();
        emissiveVoxels.Clear();
        sceneMaterials = null;
        emissiveCapacity = 0;
        emissiveDirty = false;
        renderSlotIdx = 0;
        voxelDeltaIdx = 0;
        postDescIdx = 0;
        frameCounter = 0;
        renderFrameCount = 0;
        lastReportedBrickCount = -1;
        editOverflowLogged = false;
        initAttempted = false;
        sceneDirty = true;
        lastState = VoxRTInterop.StateNotInitialized;
        phase = Phase.Idle;
    }

    // ============================================================
    //  INIT / 状态
    // ============================================================

    private void IssueInit(int outW, int outH)
    {
        try
        {
            if (VoxRTInterop.RT_GetRenderEventFunc() == IntPtr.Zero)
            {
                lastState = VoxRTInterop.StateInitFailed;
                Fail("RT_GetRenderEventFunc 返回空（插件未编译或导出名不匹配）");
                return;
            }

            // shaderPath = null → 插件用 GetModuleFileName 定位 DLL 同目录下的 voxel_pathtracing.spv
            var init = new VoxRTInterop.InitData { shaderPath = IntPtr.Zero, reserved = 0 };
            initDataPtr = DLSSInterop.AllocStruct(ref init);

            Debug.Log($"[VoxPathTracer] 发起 INIT（输出 {outW}x{outH}，" +
                      $"DLL 目录 {Application.dataPath}/Plugins/x86_64）");

            var cb = new CommandBuffer { name = "VoxRT Init" };
            VoxRTInterop.IssuePluginEvent(cb, VoxRTInterop.EventInit, initDataPtr);
            // 插件在渲染线程上同步建 pipeline（SPIR-V 解析 + RTPSO + SBT）→ 这段就是真实耗时
            var swInit = System.Diagnostics.Stopwatch.StartNew();
            Graphics.ExecuteCommandBuffer(cb);
            cb.Dispose();
            Debug.Log($"[VoxPathTracer] INIT 完成：{swInit.ElapsedMilliseconds} ms（输出 {outW}x{outH}）");
        }
        catch (DllNotFoundException)
        {
            lastState = VoxRTInterop.StateInitFailed;
            Fail("VoxVkPlugin.dll 未找到（先构建插件并拷到 Assets/Plugins/x86_64）");
        }
        catch (EntryPointNotFoundException)
        {
            lastState = VoxRTInterop.StateInitFailed;
            Fail("VoxVkPlugin 导出符号不匹配（插件版本过旧）");
        }
        catch (Exception ex)
        {
            lastState = VoxRTInterop.StateInitFailed;
            Fail("INIT 异常: " + ex.Message);
        }
    }

    /// <summary>读取插件状态；DLL 缺失/符号不匹配时直接置 Unavailable。</summary>
    private bool RefreshState()
    {
        try
        {
            lastState = VoxRTInterop.RT_GetState();
            return true;
        }
        catch (DllNotFoundException)
        {
            lastState = VoxRTInterop.StateInitFailed;
            Fail("VoxVkPlugin.dll 未找到（先构建插件并拷到 Assets/Plugins/x86_64）");
            return false;
        }
        catch (EntryPointNotFoundException)
        {
            lastState = VoxRTInterop.StateInitFailed;
            Fail("VoxVkPlugin 导出符号不匹配（插件版本过旧）");
            return false;
        }
        catch (Exception ex)
        {
            lastState = VoxRTInterop.StateInitFailed;
            Fail("RT_GetState 异常: " + ex.Message);
            return false;
        }
    }

    private void Fail(string reason)
    {
        if (phase == Phase.Unavailable) return;   // 只记一次，避免拖垮帧率
        phase = Phase.Unavailable;
        Debug.LogWarning($"[VoxPathTracer] {reason} → 光追不可用（显示 Unity 场景）");
    }

    private void SetPhase(Phase next)
    {
        if (phase == next) return;
        Debug.Log($"[VoxPathTracer] 阶段 {phase} → {next}");
        phase = next;
    }

    /// <summary>插件能力日志（Play 模式下不必再跑编辑器探针也能看到光追是否真在跑）。</summary>
    private void LogCapability()
    {
        try
        {
            if (VoxRTInterop.RT_GetCapability(out var cap) != 0) return;
            Debug.Log($"[VoxPathTracer] 插件能力：RaytracingTier={cap.raytracingTier}" +
                      $"（10=1.0，11=1.1），hasRayQuery={cap.hasRayQuery}，" +
                      $"maxBrickPrimitives={cap.maxBrickPrimitives:N0}");
        }
        catch (Exception) { /* 纯诊断 */ }
    }

    private void LogStats()
    {
        try
        {
            VoxRTInterop.RT_GetStats(out var st);
            if (st.brickCount == lastReportedBrickCount) return;
            lastReportedBrickCount = st.brickCount;
            Debug.Log($"[VoxPathTracer] 场景就绪：砖={st.brickCount}" +
                      $"（实心 {st.solidBrickCount}，per-cell {st.perCellBrickCount}），" +
                      $"chunk={st.chunkCount}，BLAS={st.blasBytes / 1048576.0:F1}MB，" +
                      $"TLAS={st.tlasBytes / 1048576.0:F1}MB");
            // 插件侧 BUILD_SCENE 的完整诊断（含砖坐标范围自检）——
            // 排查 DISPATCHRAYS 挂死时必须看到砖坐标是否落在 grid 空间（0 起点）
            Debug.Log($"[VoxPathTracer] 插件消息：{VoxRTInterop.GetLastMessageManaged()}");
        }
        catch (Exception) { /* 纯诊断，失败忽略 */ }
    }

    // ============================================================
    //  BUILD_SCENE
    // ============================================================

    private void IssueBuildScene(IReadOnlyList<VoxelElement> voxels,
                                 IReadOnlyList<MaterialElement> materials,
                                 float voxelScale)
    {
        var sw = System.Diagnostics.Stopwatch.StartNew();
        renderFrameCount = 0;   // 新场景 = 新累积，帧号从 0 重新开始

        // ---- 1. 一次遍历：求活跃体素包围盒（rootMin=最小角，m* = 最大角，均含）+ 收集发光体素索引 ----
        int mnx = 0, mny = 0, mnz = 0;
        int mxx = 0, mxy = 0, mxz = 0;
        bool anyActive = false;
        emissiveIdx.Clear();
        emissiveVoxels.Clear();
        emissiveDirty = false;

        int n = voxels.Count;
        for (int i = 0; i < n; i++)
        {
            var v = voxels[i];
            if (v.materialIndex < 0) continue;    // 墓碑
            Vector3Int c = v.worldPos;
            if (!anyActive)
            {
                mnx = mxx = c.x; mny = mxy = c.y; mnz = mxz = c.z;
                anyActive = true;
            }
            else
            {
                if (c.x < mnx) mnx = c.x; if (c.x > mxx) mxx = c.x;
                if (c.y < mny) mny = c.y; if (c.y > mxy) mxy = c.y;
                if (c.z < mnz) mnz = c.z; if (c.z > mxz) mxz = c.z;
            }
            if (IsEmissive(materials, v.materialIndex))
            {
                emissiveIdx.Add(i);
                emissiveVoxels[c] = v.materialIndex;   // 运行期删除时据此维护光源表
            }
        }

        if (!anyActive)
        {
            Fail("BUILD_SCENE: 无活跃体素（全部为墓碑）");
            return;
        }

        sceneRootMin = new Vector3Int(mnx, mny, mnz);

        // ---- 2. 自发光 NEE 光源表（alias method，按功率加权采样）----
        int emissiveCount = emissiveIdx.Count;
        float emissivePower = 0f;
        double powerSum = 0.0;
        float[] lightFlat = null;
        float[] aliasFlat = null;

        if (emissiveCount > 0)
        {
            var probs = new float[emissiveCount];
            for (int k = 0; k < emissiveCount; k++)
            {
                var v = voxels[emissiveIdx[k]];
                var m = materials[v.materialIndex];
                double lum = 0.2126 * m.color.r + 0.7152 * m.color.g + 0.0722 * m.color.b;
                double p = Math.Pow(2.0, m.flux) * lum;
                probs[k] = (float)p;
                powerSum += p;
            }

            if (powerSum <= 0.0)
            {
                emissiveCount = 0;   // 全部零功率 → 视为无光源（避免除零）
            }
            else
            {
                var aliases = new int[emissiveCount];
                for (int k = 0; k < emissiveCount; k++) probs[k] = (float)(probs[k] / powerSum);
                BuildAliasTable(probs, aliases);

                emissivePower = (float)powerSum;
                lightFlat = new float[emissiveCount * 4];
                aliasFlat = new float[emissiveCount * 2];
                for (int k = 0; k < emissiveCount; k++)
                {
                    Vector3Int c = voxels[emissiveIdx[k]].worldPos;
                    lightFlat[k * 4 + 0] = c.x - mnx;   // 与 shader 的 grid 空间一致
                    lightFlat[k * 4 + 1] = c.y - mny;
                    lightFlat[k * 4 + 2] = c.z - mnz;
                    // ⚠ w 写 (float)materialIndex，
                    //   shader 侧必须用 (int)(w+0.5) 取索引，不能用 asint 按位重解释
                    lightFlat[k * 4 + 3] = voxels[emissiveIdx[k]].materialIndex;
                    aliasFlat[k * 2 + 0] = probs[k];
                    aliasFlat[k * 2 + 1] = aliases[k];
                }
            }
        }

        // GPU 光源表容量 = 本次 BUILD 分配的大小（后续只删不增，重建 count 不会超）
        emissiveCapacity = Mathf.Max(1, emissiveCount);

        if (lightFlat != null)
        {
            buildEmissiveLightsPtr = Marshal.AllocHGlobal(lightFlat.Length * sizeof(float));
            Marshal.Copy(lightFlat, 0, buildEmissiveLightsPtr, lightFlat.Length);
            buildEmissiveAliasPtr = Marshal.AllocHGlobal(aliasFlat.Length * sizeof(float));
            Marshal.Copy(aliasFlat, 0, buildEmissiveAliasPtr, aliasFlat.Length);
        }

        // ---- 3. pin 体素/材质数组（插件只读不持有；本方法返回后跨帧释放）----
        VoxelElement[] voxArray = voxels.ToArray();
        MaterialElement[] matArray = materials.ToArray();
        sceneMaterials = matArray;
        buildVoxelPin = GCHandle.Alloc(voxArray, GCHandleType.Pinned);
        buildMaterialPin = GCHandle.Alloc(matArray, GCHandleType.Pinned);

        // ---- 4. 发事件 ----
        try
        {
            if (sceneDescPtr == IntPtr.Zero)
                sceneDescPtr = Marshal.AllocHGlobal(Marshal.SizeOf<VoxRTInterop.SceneDesc>());

            var desc = new VoxRTInterop.SceneDesc
            {
                voxels = buildVoxelPin.AddrOfPinnedObject(),
                voxelCount = voxArray.Length,
                materials = buildMaterialPin.AddrOfPinnedObject(),
                materialCount = matArray.Length,
                emissiveLights = buildEmissiveLightsPtr,
                emissiveAlias = buildEmissiveAliasPtr,
                emissiveCount = emissiveCount,
                emissiveTotalPower = emissivePower,
                rootMinX = mnx,
                rootMinY = mny,
                rootMinZ = mnz,
                voxelScale = (voxelScale > 0f) ? voxelScale : 1f,
                svoDepth = 0,
            };
            DLSSInterop.WriteStruct(sceneDescPtr, ref desc);

            Debug.Log($"[VoxPathTracer] BUILD_SCENE：体素={voxArray.Length}（含墓碑），材质={matArray.Length}，" +
                      $"自发光={emissiveCount}，rootMin=({mnx},{mny},{mnz})，max=({mxx},{mxy},{mxz})，" +
                      $"尺寸=({mxx - mnx + 1},{mxy - mny + 1},{mxz - mnz + 1})，scale={desc.voxelScale}，" +
                      $"pin 内存≈{(voxArray.Length * 16L + matArray.Length * 48L) / 1048576.0:F1}MB，" +
                      $"遍历耗时={sw.ElapsedMilliseconds}ms");

            var cb = new CommandBuffer { name = "VoxRT BuildScene" };
            VoxRTInterop.IssuePluginEvent(cb, VoxRTInterop.EventBuildScene, sceneDescPtr);
            // 插件侧：砖化 + BLAS/TLAS 构建 + 等围栏，返回时 GPU 已建完 → 这段就是真实耗时
            var swSubmit = System.Diagnostics.Stopwatch.StartNew();
            Graphics.ExecuteCommandBuffer(cb);
            cb.Dispose();
            Debug.Log($"[VoxPathTracer] BUILD_SCENE 提交完成：{swSubmit.ElapsedMilliseconds} ms" +
                      $"（本方法总共 {sw.ElapsedMilliseconds} ms，含 CPU 侧遍历/光源表/pin）");
        }
        catch (Exception ex)
        {
            ReleaseBuildPins();
            Fail("BUILD_SCENE 提交异常: " + ex.Message);
        }
    }

    /// <summary>释放 BUILD_SCENE 的 pin / 自发光 HGlobal（跨帧调用，渲染线程此时已消费完）。</summary>
    private void ReleaseBuildPins()
    {
        if (buildVoxelPin.IsAllocated) buildVoxelPin.Free();
        if (buildMaterialPin.IsAllocated) buildMaterialPin.Free();
        FreeHGlobal(ref buildEmissiveLightsPtr);
        FreeHGlobal(ref buildEmissiveAliasPtr);
    }

    /// <summary>索引是否为有效发光材质（非墓碑、材质 Emissive）。</summary>
    private static bool IsEmissive(IReadOnlyList<MaterialElement> materials, int matIndex)
    {
        if (matIndex < 0 || matIndex >= materials.Count) return false;
        return Mathf.Abs(materials[matIndex].type - EmissiveTypeValue) < 0.5f;
    }

    /// <summary>
    /// 构建 alias method 采样表（Vose's alias method）。
    /// 输入 probs[] 为归一化概率（和为 1），aliases[] 输出别名索引。
    /// </summary>
    private static void BuildAliasTable(float[] probs, int[] aliases)
    {
        int n = probs.Length;
        if (n <= 0) return;

        var scaled = new float[n];
        for (int i = 0; i < n; i++) scaled[i] = probs[i] * n;

        var small = new Stack<int>();
        var large = new Stack<int>();
        for (int i = 0; i < n; i++)
        {
            if (scaled[i] < 1.0f) small.Push(i);
            else large.Push(i);
        }

        while (small.Count > 0 && large.Count > 0)
        {
            int s = small.Pop();
            int l = large.Pop();
            probs[s] = scaled[s];
            aliases[s] = l;
            scaled[l] = (scaled[l] + scaled[s]) - 1.0f;
            if (scaled[l] < 1.0f) small.Push(l);
            else large.Push(l);
        }

        while (large.Count > 0) { int l = large.Pop(); probs[l] = 1.0f; }
        while (small.Count > 0) { int s = small.Pop(); probs[s] = 1.0f; }
    }

    // ============================================================
    //  UPDATE_VOXELS / RENDER
    // ============================================================

    private void IssueUpdateVoxels(CommandBuffer cb)
    {
        int avail = pendingEdits.Count / 4;
        if (avail <= 0) { pendingEdits.Clear(); return; }

        // 单次事件限量：剩下的留到下帧继续发（一次划线删穿可能产生几万条编辑）
        int count = Mathf.Min(avail, MaxEditsPerUpdate);
        int flatCount = count * 4;
        int[] flat = new int[flatCount];
        pendingEdits.CopyTo(0, flat, 0, flatCount);
        pendingEdits.RemoveRange(0, flatCount);

        IntPtr block = Marshal.AllocHGlobal(flat.Length * sizeof(int));
        Marshal.Copy(flat, 0, block, flat.Length);
        // 渲染线程异步消费 → 不能立即释放；记录发起帧号，延迟 EditRetireFrames 帧回收
        retiredEditBlocks.Add(new KeyValuePair<int, IntPtr>(frameCounter, block));

        int slot = 1 - voxelDeltaIdx;
        voxelDeltaIdx = slot;
        if (voxelDeltaPtrs[slot] == IntPtr.Zero)
            voxelDeltaPtrs[slot] = Marshal.AllocHGlobal(Marshal.SizeOf<VoxRTInterop.VoxelDelta>());

        var delta = new VoxRTInterop.VoxelDelta { edits = block, editCount = count };
        DLSSInterop.WriteStruct(voxelDeltaPtrs[slot], ref delta);
        VoxRTInterop.IssuePluginEvent(cb, VoxRTInterop.EventUpdateVoxels, voxelDeltaPtrs[slot]);
    }

    /// <summary>
    /// 运行期重建并上传 NEE 自发光光源表（删除了自发光体素）。
    /// 格式与 IssueBuildScene 一致：lights = float4(xyz=grid coord, w=matIndex)，alias = float2(prob, alias)。
    /// GPU buffer 容量按 BUILD_SCENE 时分配（删除只减不增）；数据块延迟 EditRetireFrames 帧释放。
    /// </summary>
    private void IssueUpdateEmissive(CommandBuffer cb)
    {
        emissiveDirty = false;
        if (sceneMaterials == null) return;

        int count = 0;
        float power = 0f;
        float[] lightFlat = null;
        float[] aliasFlat = null;

        if (emissiveVoxels.Count > 0)
            BuildRuntimeEmissiveTable(out lightFlat, out aliasFlat, out count, out power);

        if (count > emissiveCapacity)
        {
            // 只删不增，理论上不可能超出 BUILD 容量；真出现说明状态异常，跳过本次更新保持旧表
            Debug.LogWarning($"[VoxPathTracer] UPDATE_EMISSIVE：重建光源数 {count} 超出容量 {emissiveCapacity} → 跳过");
            return;
        }

        IntPtr lightsPtr = IntPtr.Zero;
        IntPtr aliasPtr = IntPtr.Zero;
        if (count > 0)
        {
            lightsPtr = Marshal.AllocHGlobal(lightFlat.Length * sizeof(float));
            Marshal.Copy(lightFlat, 0, lightsPtr, lightFlat.Length);
            aliasPtr = Marshal.AllocHGlobal(aliasFlat.Length * sizeof(float));
            Marshal.Copy(aliasFlat, 0, aliasPtr, aliasFlat.Length);
            retiredEditBlocks.Add(new KeyValuePair<int, IntPtr>(frameCounter, lightsPtr));
            retiredEditBlocks.Add(new KeyValuePair<int, IntPtr>(frameCounter, aliasPtr));
        }

        IntPtr descPtr = Marshal.AllocHGlobal(Marshal.SizeOf<VoxRTInterop.EmissiveUpdate>());
        var desc = new VoxRTInterop.EmissiveUpdate
        {
            lights = lightsPtr,
            alias = aliasPtr,
            count = count,
            totalPower = power,
        };
        DLSSInterop.WriteStruct(descPtr, ref desc);
        retiredEditBlocks.Add(new KeyValuePair<int, IntPtr>(frameCounter, descPtr));

        VoxRTInterop.IssuePluginEvent(cb, VoxRTInterop.EventUpdateEmissive, descPtr);
        Debug.Log($"[VoxPathTracer] UPDATE_EMISSIVE：剩余自发光体素={count}，总功率={power:0.##}");
    }

    /// <summary>按当前剩余的 emissiveVoxels 重建 alias 光源表（功率加权；规则与 IssueBuildScene 一致）。</summary>
    private void BuildRuntimeEmissiveTable(out float[] lightFlat, out float[] aliasFlat,
                                          out int emissiveCount, out float emissivePower)
    {
        lightFlat = null;
        aliasFlat = null;
        emissiveCount = 0;
        emissivePower = 0f;

        int n = emissiveVoxels.Count;
        if (n <= 0) return;

        var positions = new Vector3Int[n];
        var mats = new int[n];
        var probs = new float[n];
        double powerSum = 0.0;

        int k = 0;
        foreach (var kv in emissiveVoxels)
        {
            int matIdx = kv.Value;
            if (matIdx < 0 || matIdx >= sceneMaterials.Length) continue;
            var m = sceneMaterials[matIdx];
            double lum = 0.2126 * m.color.r + 0.7152 * m.color.g + 0.0722 * m.color.b;
            double p = Math.Pow(2.0, m.flux) * lum;
            positions[k] = kv.Key;
            mats[k] = matIdx;
            probs[k] = (float)p;
            powerSum += p;
            k++;
        }
        if (k == 0 || powerSum <= 0.0) return;   // 全部零功率 → 视为无光源（避免除零）

        n = k;
        var aliases = new int[n];
        for (int i = 0; i < n; i++) probs[i] = (float)(probs[i] / powerSum);
        BuildAliasTable(probs, aliases);

        emissiveCount = n;
        emissivePower = (float)powerSum;
        lightFlat = new float[n * 4];
        aliasFlat = new float[n * 2];
        for (int i = 0; i < n; i++)
        {
            Vector3Int c = positions[i];
            lightFlat[i * 4 + 0] = c.x - sceneRootMin.x;   // 与 shader 的 grid 空间一致
            lightFlat[i * 4 + 1] = c.y - sceneRootMin.y;
            lightFlat[i * 4 + 2] = c.z - sceneRootMin.z;
            lightFlat[i * 4 + 3] = mats[i];                // shader 用 (int)(w+0.5) 取索引
            aliasFlat[i * 2 + 0] = probs[i];
            aliasFlat[i * 2 + 1] = aliases[i];
        }
    }

    private void RetireEditBlocks()
    {
        for (int i = retiredEditBlocks.Count - 1; i >= 0; i--)
        {
            if (frameCounter - retiredEditBlocks[i].Key < EditRetireFrames) continue;
            Marshal.FreeHGlobal(retiredEditBlocks[i].Value);
            retiredEditBlocks.RemoveAt(i);
        }
    }

    /// <summary>把参数写进持久块（双缓冲轮转）并返回 RTRenderDesc 指针。</summary>
    private IntPtr WriteRenderDesc(in RenderParams p)
    {
        int slot = 1 - renderSlotIdx;
        renderSlotIdx = slot;

        if (matrixPtrs[slot] == IntPtr.Zero)
            matrixPtrs[slot] = Marshal.AllocHGlobal(MatrixFloats * sizeof(float));
        if (vecPtrs[slot] == IntPtr.Zero)
            vecPtrs[slot] = Marshal.AllocHGlobal(VecFloats * sizeof(float));
        if (renderDescPtrs[slot] == IntPtr.Zero)
            renderDescPtrs[slot] = Marshal.AllocHGlobal(Marshal.SizeOf<VoxRTInterop.RenderDesc>());

        // 矩阵：列主序（Unity 内存序），插件侧 memcpy 进 cbuffer，HLSL 按 column_major 读
        VoxRTInterop.FlattenMatrixColumnMajor(p.invVP, matrixScratch, 0);
        VoxRTInterop.FlattenMatrixColumnMajor(p.curVP, matrixScratch, 16);
        VoxRTInterop.FlattenMatrixColumnMajor(p.prevVP, matrixScratch, 32);
        Marshal.Copy(matrixScratch, 0, matrixPtrs[slot], MatrixFloats);

        // 向量：每个占 4 float（插件只读前 3 个分量）
        vecScratch[0] = p.cameraPos.x; vecScratch[1] = p.cameraPos.y; vecScratch[2] = p.cameraPos.z; vecScratch[3] = 0f;
        vecScratch[4] = p.sunDir.x;    vecScratch[5] = p.sunDir.y;    vecScratch[6] = p.sunDir.z;    vecScratch[7] = 0f;
        vecScratch[8] = p.sunColor.x;  vecScratch[9] = p.sunColor.y;  vecScratch[10] = p.sunColor.z; vecScratch[11] = 0f;
        vecScratch[12] = p.skyColor.x; vecScratch[13] = p.skyColor.y; vecScratch[14] = p.skyColor.z; vecScratch[15] = 0f;
        Marshal.Copy(vecScratch, 0, vecPtrs[slot], VecFloats);

        IntPtr matBase = matrixPtrs[slot];
        IntPtr vecBase = vecPtrs[slot];
        IntPtr skyPtr = (p.skyCubemap != null) ? p.skyCubemap.GetNativeTexturePtr() : IntPtr.Zero;

        var desc = new VoxRTInterop.RenderDesc
        {
            invVP = matBase,
            curVP = OffsetFloats(matBase, 16),
            prevVP = OffsetFloats(matBase, 32),
            cameraPos = vecBase,
            sunDir = OffsetFloats(vecBase, 4),
            sunColor = OffsetFloats(vecBase, 8),
            skyColor = OffsetFloats(vecBase, 12),
            hasSun = p.hasSun ? 1 : 0,
            hasSkyCube = (skyPtr != IntPtr.Zero) ? 1 : 0,
            skyCubemap = skyPtr,
            colorRT = TexPtr(p.colorRT),
            mvRT = TexPtr(p.mvRT),
            depthRT = TexPtr(p.depthRT),
            diffuseAlbedoRT = TexPtr(p.diffuseAlbedoRT),
            specularAlbedoRT = TexPtr(p.specularAlbedoRT),
            normalRoughnessRT = TexPtr(p.normalRoughnessRT),
            jitterX = p.jitterX,
            jitterY = p.jitterY,
            width = Mathf.Max(p.width, 1),
            height = Mathf.Max(p.height, 1),
            maxDepth = Mathf.Clamp(p.maxDepth, 1, 16),
            // frameIndex/reset 一律用光追自有序号：接管的那一帧必然 reset，
            // 之后逐帧递增，保证 shader 的累积分母与实际样本数一致
            frameIndex = Mathf.Max(renderFrameCount, 0),
            reset = (p.reset || renderFrameCount == 0) ? 1 : 0,
            writeGuides = p.guideMask,
            emissiveScale = (p.emissiveScale > 0f) ? p.emissiveScale : 1f,
        };
        DLSSInterop.WriteStruct(renderDescPtrs[slot], ref desc);
        return renderDescPtrs[slot];
    }

    // ============================================================
    //  小工具
    // ============================================================

    private static IntPtr TexPtr(RenderTexture rt) => (rt != null) ? rt.GetNativeTexturePtr() : IntPtr.Zero;

    private static IntPtr OffsetFloats(IntPtr basePtr, int floatCount) =>
        new IntPtr(basePtr.ToInt64() + floatCount * sizeof(float));

    private static void FreeHGlobal(ref IntPtr p)
    {
        if (p != IntPtr.Zero) { Marshal.FreeHGlobal(p); p = IntPtr.Zero; }
    }
}
