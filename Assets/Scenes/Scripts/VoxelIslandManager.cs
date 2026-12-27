using System.Collections.Generic;
using UnityEngine;

/// <summary>
/// 失稳岛生命周期管理（方案 A / A′：动态岛实例 + PhysX 刚体），全流程**分帧摊销（时域预算）**：
///
///   切割（VoxelLineCutter）→ OnVoxelsRemoved（只做入队：删体素 + 标记脏碰撞体砖）
///     ↓ 每帧 LateUpdate 按预算推进：
///   1) TickAnalysis           连通性分析会话（AnalysisSession.Step，每帧 ≤ analysisBudgetMsPerFrame）；
///   2) ProcessAnalysisResults 过滤碎屑 → 占槽 → 排队 DETACH（插件在 RENDER 前 CB 内按砖预算发事件）→
///                             乐观清本地静态世界 + 标记相机/静态碰撞体脏砖 + 启动岛周围静态碰撞体区域扫描；
///   3) PollPendingDetaches    插件脱离完成（轮询 status）→ 建岛 GO/Rigidbody（先 kinematic）→ 加入装配队列；
///   4) TickBuilding           分帧装 BoxCollider（每帧 ≤ islandCollidersPerFrame）+ 分帧删岛自发光体素；
///                             装完才 isKinematic=false 开始受重力；就绪后才参与位姿同步/落定判定；
///   5) TickCameraColliderRefresh 分帧把脏砖（每帧 ≤ cameraColliderBricksPerFrame）交给 CameraController 重建流式碰撞体；
///   6) TickStaticColliders    岛周围静态体素碰撞体增量缓存：区域扫描 / 脏砖重建 / 新建 都按预算推进；
///   7) 位姿同步               awake 岛世界位姿 → grid 3×4 行变换 → VoxPathTracer.SetDynamicTransforms。
///
/// 动态实例槽 / 动态砖区容量固定预留在插件侧（见 VoxRTPluginAPI.h VOXRT_DYN_*），落定冻结后不回收。
/// </summary>
[DisallowMultipleComponent]
public class VoxelIslandManager : MonoBehaviour
{
    [Header("开关键")]
    [Tooltip("删除体素后是否做失稳岛掉落（悬空块自由落体 + 碰撞）")]
    public bool enableIslands = true;

    [Tooltip("接地判定：grid y <= 该值视为接地（默认 0 = 初始活跃体素最低层）")]
    public int groundLevelGridY = 0;

    [Header("过滤")]
    [Tooltip("小于该体素数的失稳岛视为切割碎屑：不脱离（保持静态，不消耗动态实例槽/砖容量）")]
    public int minIslandVoxels = 16;

    [Header("连通性分析预算")]
    [Tooltip("单个连通分量最多访问体素数（超出保守按有支撑处理，不产生岛）")]
    public int maxAnalysisVoxels = 2000000;

    [Tooltip("单次分析总处理耗时上限（毫秒，按纯处理时间累计，不含帧间等待）")]
    public int maxAnalysisMs = 500;

    [Header("分帧摊销（时域预算：把切割/下落的重活摊到多帧，降低单帧卡顿）")]
    [Tooltip("每帧用于连通性分析的最大毫秒")]
    public float analysisBudgetMsPerFrame = 3f;

    [Tooltip("每帧最多为岛刚体添加的 BoxCollider 数（装完前岛保持 kinematic，不参与物理也不参与位姿同步）")]
    public int islandCollidersPerFrame = 96;

    [Tooltip("每帧最多处理的岛自发光体素数量（NEE 光源簿记）")]
    public int emissiveVoxelsPerFrame = 8192;

    [Tooltip("每帧最多通知相机流式碰撞体重建的脏砖数")]
    public int cameraColliderBricksPerFrame = 24;

    [Tooltip("每帧最多构建/重建的静态体素碰撞体砖数（岛周围）")]
    public int staticColliderBricksPerFrame = 24;

    [Tooltip("每帧最多扫描的砖格数（岛周围静态碰撞体区域扫描）")]
    public int staticRegionScanBricksPerFrame = 4096;

    [Header("岛刚体物理")]
    [Tooltip("手动重力加速度（世界单位/秒²；与 CameraController.gravityAcceleration 同尺度）")]
    public float gravityAcceleration = 150f;

    [Tooltip("下落最大速度（世界单位/秒）")]
    public float maxFallSpeed = 200f;

    [Tooltip("线性阻尼")]
    public float linearDrag = 0.02f;

    [Tooltip("角阻尼")]
    public float angularDrag = 0.05f;

    [Tooltip("密度：质量 = 体素数 × density × voxelScale³（最小 0.01）")]
    public float density = 1f;

    [Header("碰撞体")]
    [Tooltip("单岛贪心盒上限（超出退化为逐砖包围盒）")]
    public int maxBoxesPerIsland = 1024;

    [Tooltip("岛周围静态碰撞体生成范围（体素格扩展）")]
    public int staticColliderMarginGrid = 16;

    [Header("落定冻结")]
    [Tooltip("判定静止的线速度阈值（世界单位/秒）")]
    public float settleLinearSpeed = 0.4f;

    [Tooltip("判定静止的角速度阈值（rad/s）")]
    public float settleAngularSpeed = 0.6f;

    [Tooltip("持续低于阈值多久后冻结（秒）")]
    public float settleTime = 0.6f;

    [Header("切割推力（让岛脱离切缝）")]
    [Tooltip("切割后给新脱离的岛一个垂直于切割面、指向岛一侧的初始速度（否则会落回切口正下方）")]
    public bool enableCutPush = true;

    [Tooltip("推离初始速度（世界单位/秒）")]
    public float cutPushSpeed = 3f;

    [Tooltip("附加的轻微翻滚角速度（rad/s；0 = 不旋转）")]
    public float cutPushSpin = 0f;

    [Header("时域累积配合")]
    [Tooltip("落定时重置非 DLSS 时域累积（消除非 DLSS 回退路径残影）")]
    public bool resetAccumOnDetach = true;

    [Tooltip("岛运动期间每帧重置非 DLSS 时域累积（无 DLSS 回退路径消拖影，噪声上升）")]
    public bool resetAccumDuringDynamic = false;

    [Tooltip("是否连 DLSS 历史一起重置（会丢历史 → 整体闪烁/噪点；默认 false = 不 resetDLSS）")]
    public bool resetDlssOnIslandEvents = false;

    [Tooltip("打印详细日志")]
    public bool verboseLogging = true;

    // ============================================================
    //  运行时状态
    // ============================================================

    private sealed class Island
    {
        public int id;
        public int slot;
        public GameObject go;
        public Rigidbody rb;
        public Vector3 originGrid;          // 岛参考点（体素质心，grid 浮点）
        public Vector3Int gridMin, gridMax; // grid 整数包围盒（含）
        public bool ready;                  // 碰撞体装完、物理已启用后才为 true
        public bool frozen;
        public float settleTimer;
        public Vector3 pushDir;             // 切割推力方向（垂直于切割面、指向岛一侧；零=不推）
    }

    private struct PendingDetach
    {
        public int requestId;
        public int slot;
        public IslandResult res;
        public Vector3 originGrid;          // 岛质心（grid 浮点）
        public Vector3 pushDir;
    }

    /// <summary>正在分帧装配碰撞体的岛（GO/RB 已建，先 kinematic；碰撞体逐帧 AddComponent）。</summary>
    private sealed class BuildingIsland
    {
        public Island island;
        public IslandResult res;
        public List<VoxelPhysicsBridge.BoxData> boxes;
        public int nextBox;
    }

    /// <summary>岛自发光体素（NEE 光源簿记）分帧删除任务；与岛物理就绪解耦（不阻塞下落）。</summary>
    private sealed class EmissiveBookkeepingJob
    {
        public List<Vector3Int> voxels;
        public int cursor;
    }

    private struct RegionScanJob
    {
        public int bx0, by0, bz0, bx1, by1, bz1;
        public int cx, cy, cz;
    }

    private readonly List<Island> _islands = new List<Island>();
    private readonly List<VoxPathTracer.DynamicIslandPose> _poseScratch =
        new List<VoxPathTracer.DynamicIslandPose>(64);

    // 切割输入（等下一帧开始分析）
    private readonly List<Vector3Int> _pendingDeletedVoxels = new List<Vector3Int>();
    private ConnectivityAnalyzer.AnalysisSession _analysisSession;

    // 切割推力信息：待处理 / 当前分析会话快照
    private Vector3 _pendingCutOrigin;
    private Vector3 _pendingCutNormal;
    private Vector3 _sessionCutOrigin;
    private Vector3 _sessionCutNormal;
    private Vector3 _sessionDeletedCentroid;

    private readonly List<PendingDetach> _pendingDetaches = new List<PendingDetach>();
    private readonly List<BuildingIsland> _building = new List<BuildingIsland>();
    private readonly List<EmissiveBookkeepingJob> _emissiveJobs = new List<EmissiveBookkeepingJob>();

    // 相机流式碰撞体脏砖（预算刷新；存 grid 砖 key）
    private readonly HashSet<ulong> _cameraDirtySet = new HashSet<ulong>();
    private readonly List<ulong> _cameraDirtyList = new List<ulong>();
    private readonly List<Vector3Int> _cameraDirtyBatch = new List<Vector3Int>(32);

    // 岛周围静态碰撞体增量缓存
    private readonly Dictionary<ulong, GameObject> _staticBrickGOs = new Dictionary<ulong, GameObject>();
    private readonly List<ulong> _staticDirtyList = new List<ulong>();
    private readonly HashSet<ulong> _staticDirtySet = new HashSet<ulong>();
    private readonly List<ulong> _staticBuildList = new List<ulong>();
    private readonly HashSet<ulong> _staticBuildSet = new HashSet<ulong>();
    private readonly List<RegionScanJob> _regionScans = new List<RegionScanJob>();
    private byte[] _brickGridScratch;
    private readonly List<VoxelPhysicsBridge.BoxData> _boxScratch = new List<VoxelPhysicsBridge.BoxData>(32);

    private VoxelWorld _world;
    private CameraRender _cameraRender;
    private CameraController _cameraController;
    private GameObject _islandRoot;
    private GameObject _staticRoot;
    private bool _groundBuilt;
    private bool[] _slotUsed;
    private int _nextIslandId;

    public int IslandCount => _islands.Count;

    private void Awake()
    {
        _cameraRender = GetComponent<CameraRender>();
        _cameraController = GetComponent<CameraController>();
    }

    private void OnDisable()
    {
        ClearAll();
        _world = null;
    }

    // ============================================================
    //  外部入口：一次划线删除完成（VoxelWorld 已清掉被删体素）
    //  本方法只做轻量入队，重活全部交给 LateUpdate 的时域预算任务。
    // ============================================================

    public void OnVoxelsRemoved(IReadOnlyList<Vector3Int> removedSceneVoxels)
    {
        OnVoxelsRemoved(removedSceneVoxels, Vector3.zero, Vector3.zero);
    }

    /// <param name="cutOriginWorld">切割平面世界点（相机位置；切割是穿过相机的屏空间直线扫掠成的平面）</param>
    /// <param name="cutNormalWorld">切割平面法线（垂直于切割线方向；零则退化用岛质心-被删质心水平方向）</param>
    public void OnVoxelsRemoved(IReadOnlyList<Vector3Int> removedSceneVoxels,
                                Vector3 cutOriginWorld, Vector3 cutNormalWorld)
    {
        VoxelWorld world = VoxelWorld.Active;
        if (world == null || removedSceneVoxels == null || removedSceneVoxels.Count == 0) return;

        if (!ReferenceEquals(world, _world))
        {
            ClearAll();
            _world = world;
        }

        // 被删体素所在砖：标记相机流式碰撞体 & 岛静态碰撞体（预算队列，不当场重建）
        Vector3Int rootMin = world.RootMin;
        for (int i = 0; i < removedSceneVoxels.Count; i++)
        {
            Vector3Int s = removedSceneVoxels[i];
            ulong key = VoxelWorld.PackKey3((s.x - rootMin.x) >> 3, (s.y - rootMin.y) >> 3, (s.z - rootMin.z) >> 3);
            MarkCameraBrickDirty(key);
            MarkStaticBrickDirty(key);
        }

        if (!enableIslands) return;

        // 失稳岛分析入队：等 LateUpdate 分帧跑
        _pendingDeletedVoxels.AddRange(removedSceneVoxels);
        _pendingCutOrigin = cutOriginWorld;
        _pendingCutNormal = cutNormalWorld;
    }

    // ============================================================
    //  Unity 物理回调
    // ============================================================

    private void FixedUpdate()
    {
        if (_islands.Count == 0) return;

        float dt = Time.fixedDeltaTime;
        float dv = gravityAcceleration * dt;
        float maxFall = Mathf.Max(0.01f, maxFallSpeed);

        for (int i = 0; i < _islands.Count; i++)
        {
            Island island = _islands[i];
            if (!island.ready || island.frozen || island.rb == null || island.rb.isKinematic) continue;
            if (island.rb.IsSleeping()) continue;   // 已静止贴地（等 LateUpdate 落定冻结）

            Vector3 v = island.rb.velocity;
            v.y -= dv;
            if (v.y < -maxFall) v.y = -maxFall;
            island.rb.velocity = v;
        }
    }

    private void LateUpdate()
    {
        VoxelWorld world = VoxelWorld.Active;
        if (world == null || !ReferenceEquals(world, _world))
        {
            bool hadState = _world != null || _islands.Count > 0 || _building.Count > 0 ||
                            _pendingDetaches.Count > 0 || _analysisSession != null ||
                            _pendingDeletedVoxels.Count > 0 || _staticRoot != null;
            if (hadState) ClearAll();
            _world = world;
            return;
        }

        // ---- 分帧摊销任务（每帧按预算推进）----
        TickAnalysis(world);
        if (_pendingDetaches.Count > 0) PollPendingDetaches(world);
        if (_building.Count > 0) TickBuilding(world);
        if (_emissiveJobs.Count > 0) TickEmissiveBookkeeping();
        TickCameraColliderRefresh(world);
        TickStaticColliders(world);

        if (_islands.Count == 0) return;

        // ---- 位姿同步（仅就绪且未冻结的岛）----
        _poseScratch.Clear();
        float scale = world.VoxelScale;
        Vector3 rootMin = world.RootMin;
        bool anyAwake = false;
        bool anyFroze = false;

        float linThresh2 = settleLinearSpeed * settleLinearSpeed;
        float angThresh2 = settleAngularSpeed * settleAngularSpeed;

        for (int i = 0; i < _islands.Count; i++)
        {
            Island island = _islands[i];
            if (!island.ready || island.frozen || island.go == null || island.rb == null) continue;

            Transform tr = island.go.transform;
            VoxelPhysicsBridge.WorldPoseToGridRows(
                tr.position, tr.rotation, island.originGrid, rootMin, scale,
                out Vector4 r0, out Vector4 r1, out Vector4 r2);

            anyAwake = true;
            _poseScratch.Add(new VoxPathTracer.DynamicIslandPose
            {
                slot = island.slot,
                active = true,
                row0 = r0,
                row1 = r1,
                row2 = r2,
            });

            // 落定判定：本帧位姿先入同步列表（冻结前最后姿态会发出去），通过后置 kinematic
            Rigidbody rb = island.rb;
            if (rb.velocity.sqrMagnitude < linThresh2 && rb.angularVelocity.sqrMagnitude < angThresh2)
            {
                island.settleTimer += Time.deltaTime;
                if (island.settleTimer >= settleTime)
                {
                    island.frozen = true;
                    rb.isKinematic = true;
                    anyFroze = true;
                    if (verboseLogging)
                        Debug.Log($"[VoxelIslandManager] 岛#{island.id} 落定冻结（slot={island.slot}，" +
                                  $"pos=({tr.position.x:0.##},{tr.position.y:0.##},{tr.position.z:0.##})）");
                }
            }
            else
            {
                island.settleTimer = 0f;
            }
        }

        if (anyAwake)
        {
            VoxPathTracer tracer = _cameraRender != null ? _cameraRender.PathTracer : null;
            if (tracer != null) tracer.SetDynamicTransforms(_poseScratch);
            // 只重置非 DLSS 累积路径（默认不动 DLSS 历史，避免下落期间反复重置/闪烁）
            if (resetAccumDuringDynamic && _cameraRender != null)
                _cameraRender.ResetAccumulation(resetDlssOnIslandEvents);
        }
        if (anyFroze && resetAccumOnDetach && _cameraRender != null)
            _cameraRender.ResetAccumulation(resetDlssOnIslandEvents);
    }

    // ============================================================
    //  分帧任务 1：连通性分析
    // ============================================================

    private void TickAnalysis(VoxelWorld world)
    {
        if (!enableIslands) return;

        if (_analysisSession == null)
        {
            if (_pendingDeletedVoxels.Count == 0) return;

            // 快照本次切割的推力信息与被删体素质心（给岛推离方向用）
            Vector3 sum = Vector3.zero;
            Vector3Int rootMin = world.RootMin;
            for (int i = 0; i < _pendingDeletedVoxels.Count; i++)
            {
                Vector3Int s = _pendingDeletedVoxels[i];
                sum += world.GridToWorld(new Vector3(s.x - rootMin.x + 0.5f, s.y - rootMin.y + 0.5f, s.z - rootMin.z + 0.5f));
            }
            _sessionDeletedCentroid = sum / Mathf.Max(1, _pendingDeletedVoxels.Count);
            _sessionCutOrigin = _pendingCutOrigin;
            _sessionCutNormal = _pendingCutNormal;
            _pendingCutNormal = Vector3.zero;

            _analysisSession = new ConnectivityAnalyzer.AnalysisSession(
                world, _pendingDeletedVoxels, groundLevelGridY, maxAnalysisVoxels, maxAnalysisMs);
            _pendingDeletedVoxels.Clear();
        }

        bool done = _analysisSession.Step(analysisBudgetMsPerFrame);
        if (!done) return;

        List<IslandResult> results = _analysisSession.Results;
        _analysisSession = null;
        if (results == null || results.Count == 0)
        {
            if (verboseLogging)
                Debug.Log("[VoxelIslandManager] 连通性分析完成：无失稳岛");
            return;
        }
        ProcessAnalysisResults(world, results);
    }

    private void ProcessAnalysisResults(VoxelWorld world, List<IslandResult> results)
    {
        if (_cameraRender == null) _cameraRender = GetComponent<CameraRender>();
        VoxPathTracer tracer = _cameraRender != null ? _cameraRender.PathTracer : null;
        if (tracer == null || tracer.CurrentPhase != VoxPathTracer.Phase.Rendering)
        {
            if (verboseLogging)
                Debug.LogWarning("[VoxelIslandManager] 光追未就绪，丢弃本次失稳岛结果");
            return;
        }

        int created = 0, skippedSmall = 0, noSlot = 0;
        for (int i = 0; i < results.Count; i++)
        {
            IslandResult res = results[i];

            if (res.voxels.Count < minIslandVoxels)
            {
                skippedSmall++;
                continue;
            }

            int slot = AllocateSlot();
            if (slot < 0)
            {
                noSlot++;
                continue;
            }

            int reqId = tracer.RequestDetachIsland(slot, res.bricks);
            if (reqId < 0)
            {
                FreeSlot(slot);
                Debug.LogWarning($"[VoxelIslandManager] 脱离请求排队失败（体素={res.voxels.Count}）");
                continue;
            }

            // 岛质心（grid）与切割推力方向（垂直于切割面、指向岛一侧）
            Vector3 originGrid = ComputeOriginGrid(world, res);
            Vector3 pushDir = enableCutPush ? ComputeCutPushDir(world, originGrid) : Vector3.zero;

            // 乐观提交本地静态世界：立即清岛位（若插件 detach 失败则在轮询中回滚）
            CommitIslandToLocalWorld(world, res);

            // 岛砖已从静态世界移除：相机碰撞体 & 岛静态碰撞体标脏；启动岛周围静态碰撞体区域扫描
            for (int k = 0; k < res.bricks.Count; k++)
            {
                IslandBrickMask m = res.bricks[k];
                ulong key = VoxelWorld.PackKey3(m.bx, m.by, m.bz);
                MarkCameraBrickDirty(key);
                MarkStaticBrickDirty(key);
            }
            EnqueueRegionScan(world, res.gridMin, res.gridMax, staticColliderMarginGrid);

            _pendingDetaches.Add(new PendingDetach
            {
                requestId = reqId,
                slot = slot,
                res = res,
                originGrid = originGrid,
                pushDir = pushDir,
            });
            created++;
        }

        if (verboseLogging)
        {
            string extra = noSlot > 0 ? $"，槽满跳过={noSlot}" : "";
            Debug.Log($"[VoxelIslandManager] 失稳岛脱离已排队：岛数={results.Count}，排队={created}，" +
                      $"过滤碎屑={skippedSmall}{extra}");
        }
    }

    // ============================================================
    //  分帧任务 2：轮询 detach 结果 → 开始装配岛
    // ============================================================

    private void PollPendingDetaches(VoxelWorld world)
    {
        VoxPathTracer tracer = _cameraRender != null ? _cameraRender.PathTracer : null;
        if (tracer == null) return;

        for (int i = _pendingDetaches.Count - 1; i >= 0; i--)
        {
            PendingDetach pd = _pendingDetaches[i];
            if (!tracer.TryPollDetachResult(pd.requestId, out bool ok)) continue;
            _pendingDetaches.RemoveAt(i);

            IslandResult res = pd.res;
            if (!ok)
            {
                // 插件拒绝（容量不足 / 校验失败）→ 回滚本地静态世界 + 恢复碰撞体脏标记
                RestoreIslandToLocalWorld(world, res);
                for (int k = 0; k < res.bricks.Count; k++)
                {
                    IslandBrickMask m = res.bricks[k];
                    ulong key = VoxelWorld.PackKey3(m.bx, m.by, m.bz);
                    MarkCameraBrickDirty(key);
                    MarkStaticBrickDirty(key);
                    EnqueueStaticBuild(key);
                }
                FreeSlot(pd.slot);
                Debug.LogWarning($"[VoxelIslandManager] 插件 detach 失败（砖={res.bricks.Count}，体素={res.voxels.Count}）：" +
                                 $"{VoxRTInterop.GetLastMessageManaged()} → 已回滚静态世界");
                continue;
            }

            BeginIslandAssembly(world, res, pd.slot, pd.originGrid, pd.pushDir);
        }
    }

    /// <summary>岛的参考点 L = 体素质心（体素中心平均，grid 浮点坐标）。</summary>
    private static Vector3 ComputeOriginGrid(VoxelWorld world, IslandResult res)
    {
        Vector3Int rootMinI = world.RootMin;
        int n = res.voxels.Count;
        Vector3 sum = Vector3.zero;
        for (int i = 0; i < n; i++)
        {
            Vector3Int s = res.voxels[i];
            sum += new Vector3(s.x - rootMinI.x + 0.5f, s.y - rootMinI.y + 0.5f, s.z - rootMinI.z + 0.5f);
        }
        return sum / Mathf.Max(1, n);
    }

    /// <summary>
    /// 切割推力方向：垂直于切割平面（屏空间切割线扫掠成的平面）、并指向岛所在一侧。
    /// 无切割平面法线（单击/极短线退化）时，退化为「岛质心 − 被删体素质心」的水平方向。
    /// </summary>
    private Vector3 ComputeCutPushDir(VoxelWorld world, Vector3 originGrid)
    {
        Vector3 cWorld = world.GridToWorld(originGrid);
        Vector3 n = _sessionCutNormal;
        if (n.sqrMagnitude > 1e-8f)
        {
            float sgn = Vector3.Dot(cWorld - _sessionCutOrigin, n);
            n.Normalize();
            return (sgn >= 0f) ? n : -n;
        }
        Vector3 d = cWorld - _sessionDeletedCentroid;
        d.y = 0f;
        return (d.sqrMagnitude > 1e-8f) ? d.normalized : Vector3.zero;
    }

    /// <summary>
    /// 开始装配一个已脱离的岛：建 GO + Rigidbody（先 kinematic）+ 计算贪心盒列表；
    /// 碰撞体与自发光簿记在 TickBuilding 里逐帧分摊。
    /// </summary>
    private void BeginIslandAssembly(VoxelWorld world, IslandResult res, int slot, Vector3 originGrid, Vector3 pushDir)
    {
        float scale = world.VoxelScale;
        int voxelCount = res.voxels.Count;

        if (_islandRoot == null) _islandRoot = new GameObject("[VoxIslands]");
        var go = new GameObject($"Island_{_nextIslandId}");
        go.transform.SetParent(_islandRoot.transform, false);
        go.transform.position = world.GridToWorld(originGrid);
        go.transform.rotation = Quaternion.identity;

        var rb = go.AddComponent<Rigidbody>();
        float mass = voxelCount * density * scale * scale * scale;
        rb.mass = Mathf.Max(0.01f, mass);
        rb.useGravity = false;   // 重力在 FixedUpdate 手动施加（与相机同尺度）
        rb.drag = linearDrag;
        rb.angularDrag = angularDrag;
        rb.interpolation = RigidbodyInterpolation.Interpolate;
        rb.collisionDetectionMode = CollisionDetectionMode.ContinuousDynamic;
        rb.constraints = RigidbodyConstraints.None;
        rb.isKinematic = true;   // 碰撞体装完前不参与物理
        rb.velocity = Vector3.zero;
        rb.angularVelocity = Vector3.zero;

        var island = new Island
        {
            id = _nextIslandId,
            slot = slot,
            go = go,
            rb = rb,
            originGrid = originGrid,
            gridMin = res.gridMin,
            gridMax = res.gridMax,
            ready = false,
            frozen = false,
            settleTimer = 0f,
            pushDir = pushDir,
        };
        _islands.Add(island);
        _nextIslandId++;

        // 贪心盒列表（碰撞体数量/生成在 TickBuilding 逐帧做）
        List<VoxelPhysicsBridge.BoxData> boxes = VoxelPhysicsBridge.BuildIslandBoxes(res.bricks, maxBoxesPerIsland);
        if (boxes.Count == 0)
        {
            // 兜底：整岛 AABB 单盒
            Vector3 bmin = new Vector3(res.gridMin.x, res.gridMin.y, res.gridMin.z);
            Vector3 bmax = new Vector3(res.gridMax.x + 1, res.gridMax.y + 1, res.gridMax.z + 1);
            boxes.Add(new VoxelPhysicsBridge.BoxData { center = (bmin + bmax) * 0.5f, size = bmax - bmin });
        }

        _building.Add(new BuildingIsland
        {
            island = island,
            res = res,
            boxes = boxes,
            nextBox = 0,
        });

        // 自发光簿记分帧任务（与物理就绪解耦；场景无自发光体素时直接跳过）
        VoxPathTracer tracer = _cameraRender != null ? _cameraRender.PathTracer : null;
        if (tracer != null && tracer.HasEmissiveVoxels)
            _emissiveJobs.Add(new EmissiveBookkeepingJob { voxels = res.voxels, cursor = 0 });

        if (verboseLogging)
            Debug.Log($"[VoxelIslandManager] 岛#{island.id} 开始装配：槽={slot}，体素={voxelCount}，砖={res.bricks.Count}，" +
                      $"待装碰撞盒={boxes.Count}，质量={rb.mass:0.##}，worldPos=({go.transform.position.x:0.##},{go.transform.position.y:0.##},{go.transform.position.z:0.##})");
    }

    // ============================================================
    //  分帧任务 3：装配碰撞体（共享每帧预算）
    // ============================================================

    private void TickBuilding(VoxelWorld world)
    {
        float scale = world.VoxelScale;
        int budget = Mathf.Max(1, islandCollidersPerFrame);

        for (int b = _building.Count - 1; b >= 0; b--)
        {
            BuildingIsland bj = _building[b];

            while (budget > 0 && bj.nextBox < bj.boxes.Count)
            {
                VoxelPhysicsBridge.BoxData box = bj.boxes[bj.nextBox++];
                budget--;
                if (!IsFinite(box.center) || !IsFinite(box.size) ||
                    box.size.x <= 0f || box.size.y <= 0f || box.size.z <= 0f) continue;
                var col = bj.island.go.AddComponent<BoxCollider>();
                col.center = (box.center - bj.island.originGrid) * scale;
                col.size   = box.size * scale;
            }

            // 碰撞体装完 → 启用物理（之后参与重力/位姿同步/落定判定）
            if (bj.nextBox >= bj.boxes.Count)
            {
                Rigidbody rb = bj.island.rb;
                rb.isKinematic = false;
                bj.island.ready = true;

                // 切割推力：垂直于切割面、指向岛一侧的初始速度（让岛脱离切缝，不落回原位置正下方）
                if (enableCutPush && bj.island.pushDir.sqrMagnitude > 1e-6f)
                {
                    rb.velocity = bj.island.pushDir * cutPushSpeed;
                    if (cutPushSpin > 0f)
                    {
                        Vector3 axis = Vector3.Cross(Vector3.up, bj.island.pushDir);
                        if (axis.sqrMagnitude > 1e-6f) rb.angularVelocity = axis.normalized * cutPushSpin;
                    }
                }

                _building.RemoveAt(b);
                if (verboseLogging)
                    Debug.Log($"[VoxelIslandManager] 岛#{bj.island.id} 就绪（槽={bj.island.slot}，碰撞盒={bj.boxes.Count}，体素={bj.res.voxels.Count}，" +
                              $"推力方向=({bj.island.pushDir.x:0.##},{bj.island.pushDir.y:0.##},{bj.island.pushDir.z:0.##})×{cutPushSpeed:0.##}）");
            }
        }
    }

    // ============================================================
    //  分帧任务 3.5：岛自发光簿记（NEE 光源表移除，按体素预算切片）
    // ============================================================

    private void TickEmissiveBookkeeping()
    {
        VoxPathTracer tracer = _cameraRender != null ? _cameraRender.PathTracer : null;
        if (tracer == null) { _emissiveJobs.Clear(); return; }

        int budget = Mathf.Max(1, emissiveVoxelsPerFrame);
        for (int i = _emissiveJobs.Count - 1; i >= 0 && budget > 0; i--)
        {
            EmissiveBookkeepingJob job = _emissiveJobs[i];
            int remain = job.voxels.Count - job.cursor;
            if (remain <= 0)
            {
                _emissiveJobs.RemoveAt(i);
                continue;
            }
            if (!tracer.HasEmissiveVoxels)
            {
                _emissiveJobs.RemoveAt(i);
                continue;
            }
            int n = Mathf.Min(budget, remain);
            tracer.NotifyIslandDetachedEmissive(job.voxels, job.cursor, n);
            job.cursor += n;
            budget -= n;
            if (job.cursor >= job.voxels.Count) _emissiveJobs.RemoveAt(i);
        }
    }

    // ============================================================
    //  分帧任务 4：相机流式碰撞体脏砖刷新（交给 CameraController，每次传每砖一个代表体素）
    // ============================================================

    private void MarkCameraBrickDirty(ulong brickKey)
    {
        if (_cameraDirtySet.Add(brickKey)) _cameraDirtyList.Add(brickKey);
    }

    private void TickCameraColliderRefresh(VoxelWorld world)
    {
        if (_cameraDirtyList.Count == 0) return;
        if (_cameraController == null) { _cameraDirtyList.Clear(); _cameraDirtySet.Clear(); return; }

        int n = Mathf.Min(Mathf.Max(1, cameraColliderBricksPerFrame), _cameraDirtyList.Count);
        _cameraDirtyBatch.Clear();
        Vector3Int rootMin = world.RootMin;
        for (int i = 0; i < n; i++)
        {
            int last = _cameraDirtyList.Count - 1;
            ulong key = _cameraDirtyList[last];
            _cameraDirtyList.RemoveAt(last);
            _cameraDirtySet.Remove(key);
            int bx = VoxelWorld.KeyAxisX(key), by = VoxelWorld.KeyAxisY(key), bz = VoxelWorld.KeyAxisZ(key);
            // 传砖内任意一格（砖最小角）即可：CameraController 只取砖 key 重建整砖碰撞体
            _cameraDirtyBatch.Add(new Vector3Int(bx * 8 + rootMin.x, by * 8 + rootMin.y, bz * 8 + rootMin.z));
        }
        _cameraController.NotifyVoxelsChanged(_cameraDirtyBatch);
    }

    // ============================================================
    //  分帧任务 5：岛周围静态体素碰撞体（增量缓存 + 区域扫描 + 脏砖重建，全部按预算）
    // ============================================================

    private void MarkStaticBrickDirty(ulong brickKey)
    {
        // 只对「当前存在静态碰撞体 GO」的砖入队（切割远处空砖无需重建）
        if (!_staticBrickGOs.ContainsKey(brickKey)) return;
        if (_staticDirtySet.Add(brickKey)) _staticDirtyList.Add(brickKey);
    }

    private void EnqueueStaticBuild(ulong brickKey)
    {
        if (_staticBrickGOs.ContainsKey(brickKey)) return;
        if (_staticBuildSet.Add(brickKey)) _staticBuildList.Add(brickKey);
    }

    private void EnqueueRegionScan(VoxelWorld world, Vector3Int gridMin, Vector3Int gridMax, int margin)
    {
        int m = Mathf.Max(0, margin);
        Vector3Int gMinA = world.ActiveMin - world.RootMin;
        Vector3Int gMaxA = world.ActiveMax - world.RootMin; // 含
        int x0 = Mathf.Max(gMinA.x, gridMin.x - m), x1 = Mathf.Min(gMaxA.x, gridMax.x + m);
        int y0 = Mathf.Max(gMinA.y, gridMin.y - m), y1 = Mathf.Min(gMaxA.y, gridMax.y + m);
        int z0 = Mathf.Max(gMinA.z, gridMin.z - m), z1 = Mathf.Min(gMaxA.z, gridMax.z + m);
        int bx0 = x0 >> 3, bx1 = x1 >> 3;
        int by0 = y0 >> 3, by1 = y1 >> 3;
        int bz0 = z0 >> 3, bz1 = z1 >> 3;
        if (bx0 > bx1 || by0 > by1 || bz0 > bz1) return;
        _regionScans.Add(new RegionScanJob
        {
            bx0 = bx0, by0 = by0, bz0 = bz0,
            bx1 = bx1, by1 = by1, bz1 = bz1,
            cx = bx0, cy = by0, cz = bz0,
        });
    }

    private void EnsureStaticRoot(VoxelWorld world)
    {
        if (_staticRoot == null)
        {
            _staticRoot = new GameObject("[IslandStaticColliders]");
            _groundBuilt = false;
        }
        if (_groundBuilt) return;

        float scale = world.VoxelScale;
        Vector3 activeMinW = world.WorldMin;
        Vector3 activeMaxW = world.WorldMax;
        Vector3 pad = new Vector3(200f, 0f, 200f) * scale;
        float topY = world.GridToWorld(new Vector3(0f, groundLevelGridY + 1, 0f)).y;
        float thick = Mathf.Max(1f, 8f * scale);

        var ground = new GameObject("Ground");
        ground.transform.SetParent(_staticRoot.transform, false);
        ground.transform.position = new Vector3(
            (activeMinW.x + activeMaxW.x) * 0.5f,
            topY - thick * 0.5f,
            (activeMinW.z + activeMaxW.z) * 0.5f);
        var gcol = ground.AddComponent<BoxCollider>();
        gcol.size = new Vector3(activeMaxW.x - activeMinW.x + pad.x * 2f, thick, activeMaxW.z - activeMinW.z + pad.z * 2f);
        _groundBuilt = true;
    }

    private void TickStaticColliders(VoxelWorld world)
    {
        if (_staticDirtyList.Count == 0 && _regionScans.Count == 0 && _staticBuildList.Count == 0) return;

        EnsureStaticRoot(world);
        bool changed = false;

        // (a) 区域扫描（岛周围砖格）：按迭代预算推进游标，发现非空静态砖入 build 队列
        int scanIters = Mathf.Max(0, staticRegionScanBricksPerFrame);
        while (scanIters > 0 && _regionScans.Count > 0)
        {
            int idx = _regionScans.Count - 1;
            RegionScanJob job = _regionScans[idx];
            bool done = false;
            while (scanIters > 0 && !done)
            {
                int bx = job.cx, by = job.cy, bz = job.cz;
                scanIters--;
                if (world.TryGetBrickAt(bx, by, bz, out VoxelWorld.Brick b) && !IsOccEmpty(b.occ))
                    EnqueueStaticBuild(VoxelWorld.PackKey3(bx, by, bz));
                job.cx++;
                if (job.cx > job.bx1)
                {
                    job.cx = job.bx0; job.cy++;
                    if (job.cy > job.by1)
                    {
                        job.cy = job.by0; job.cz++;
                        if (job.cz > job.bz1) done = true;
                    }
                }
            }
            if (done) _regionScans.RemoveAt(idx);
            else _regionScans[idx] = job;
        }

        // (b) 脏砖重建（先于 build，保证移除/更新的砖状态最新）
        int brickBudget = Mathf.Max(1, staticColliderBricksPerFrame);
        while (brickBudget > 0 && _staticDirtyList.Count > 0)
        {
            int last = _staticDirtyList.Count - 1;
            ulong key = _staticDirtyList[last];
            _staticDirtyList.RemoveAt(last);
            _staticDirtySet.Remove(key);
            RebuildStaticBrick(world, key);
            brickBudget--;
            changed = true;
        }

        // (c) 新砖构建（区域扫描产物 / 回滚恢复）
        while (brickBudget > 0 && _staticBuildList.Count > 0)
        {
            int last = _staticBuildList.Count - 1;
            ulong key = _staticBuildList[last];
            _staticBuildList.RemoveAt(last);
            _staticBuildSet.Remove(key);
            if (_staticBrickGOs.ContainsKey(key)) continue;
            int bx = VoxelWorld.KeyAxisX(key), by = VoxelWorld.KeyAxisY(key), bz = VoxelWorld.KeyAxisZ(key);
            if (!world.TryGetBrickAt(bx, by, bz, out VoxelWorld.Brick brick)) continue;
            if (IsOccEmpty(brick.occ)) continue;
            BuildStaticBrick(world, key, bx, by, bz, brick);
            brickBudget--;
            changed = true;
        }

        if (changed) Physics.SyncTransforms();
    }

    private void RebuildStaticBrick(VoxelWorld world, ulong key)
    {
        if (_staticBrickGOs.TryGetValue(key, out GameObject oldGo))
        {
            _staticBrickGOs.Remove(key);
            if (oldGo != null)
            {
                oldGo.SetActive(false);
                Destroy(oldGo);
            }
        }
        int bx = VoxelWorld.KeyAxisX(key), by = VoxelWorld.KeyAxisY(key), bz = VoxelWorld.KeyAxisZ(key);
        if (!world.TryGetBrickAt(bx, by, bz, out VoxelWorld.Brick brick)) return;
        if (IsOccEmpty(brick.occ)) return;
        BuildStaticBrick(world, key, bx, by, bz, brick);
    }

    private void BuildStaticBrick(VoxelWorld world, ulong key, int bx, int by, int bz, VoxelWorld.Brick brick)
    {
        if (_brickGridScratch == null) _brickGridScratch = new byte[VoxelWorld.BrickCells];
        _boxScratch.Clear();
        VoxelPhysicsBridge.GreedyDecomposeBrick(brick.occ, _brickGridScratch, _boxScratch);
        if (_boxScratch.Count == 0) return;

        float scale = world.VoxelScale;
        var go = new GameObject($"SB_{bx}_{by}_{bz}");
        go.transform.SetParent(_staticRoot.transform, false);
        go.transform.position = world.GridToWorld(new Vector3(bx * 8f, by * 8f, bz * 8f));

        for (int k = 0; k < _boxScratch.Count; k++)
        {
            var col = go.AddComponent<BoxCollider>();
            col.center = _boxScratch[k].center * scale;
            col.size   = _boxScratch[k].size * scale;
        }
        _staticBrickGOs[key] = go;
    }

    // ============================================================
    //  槽位 / 本地世界提交 / 清理
    // ============================================================

    private int AllocateSlot()
    {
        if (_slotUsed == null || _slotUsed.Length != VoxRTInterop.DynInstCapacity)
            _slotUsed = new bool[VoxRTInterop.DynInstCapacity];
        for (int i = 0; i < _slotUsed.Length; i++)
        {
            if (!_slotUsed[i]) { _slotUsed[i] = true; return i; }
        }
        return -1;
    }

    private void FreeSlot(int slot)
    {
        if (_slotUsed != null && slot >= 0 && slot < _slotUsed.Length) _slotUsed[slot] = false;
    }

    private static void CommitIslandToLocalWorld(VoxelWorld world, IslandResult res)
    {
        for (int i = 0; i < res.bricks.Count; i++)
        {
            IslandBrickMask m = res.bricks[i];
            if (!world.TryGetBrickAt(m.bx, m.by, m.bz, out VoxelWorld.Brick brick)) continue;
            uint[] occ = m.occ;
            for (int w = 0; w < VoxelWorld.BrickOccU32; w++)
                brick.occ[w] &= ~occ[w];
        }
    }

    private static void RestoreIslandToLocalWorld(VoxelWorld world, IslandResult res)
    {
        for (int i = 0; i < res.bricks.Count; i++)
        {
            IslandBrickMask m = res.bricks[i];
            if (!world.TryGetBrickAt(m.bx, m.by, m.bz, out VoxelWorld.Brick brick)) continue;
            uint[] occ = m.occ;
            for (int w = 0; w < VoxelWorld.BrickOccU32; w++)
                brick.occ[w] |= occ[w];
        }
    }

    private static bool IsOccEmpty(uint[] occ)
    {
        for (int w = 0; w < VoxelWorld.BrickOccU32; w++)
            if (occ[w] != 0u) return false;
        return true;
    }

    private static bool IsFinite(Vector3 v)
    {
        return !(float.IsNaN(v.x) || float.IsNaN(v.y) || float.IsNaN(v.z) ||
                 float.IsInfinity(v.x) || float.IsInfinity(v.y) || float.IsInfinity(v.z));
    }

    /// <summary>销毁全部岛、碰撞体与队列（场景重建 / 禁用 / 退出时调用）。</summary>
    public void ClearAll()
    {
        _pendingDeletedVoxels.Clear();
        _analysisSession = null;
        _pendingDetaches.Clear();
        _building.Clear();
        _emissiveJobs.Clear();

        VoxPathTracer tracer = _cameraRender != null ? _cameraRender.PathTracer : null;
        if (tracer != null) tracer.DropDetachRequests();

        // 先通知 GPU 隐藏这些动态槽（若光追仍在运行；场景重建时 BUILD_SCENE 也会整体归零）
        if (tracer != null && _islands.Count > 0)
        {
            _poseScratch.Clear();
            for (int i = 0; i < _islands.Count; i++)
            {
                if (_islands[i].slot < 0) continue;
                _poseScratch.Add(new VoxPathTracer.DynamicIslandPose
                {
                    slot = _islands[i].slot,
                    active = false,
                    row0 = new Vector4(1, 0, 0, 0),
                    row1 = new Vector4(0, 1, 0, 0),
                    row2 = new Vector4(0, 0, 1, 0),
                });
            }
            if (_poseScratch.Count > 0) tracer.SetDynamicTransforms(_poseScratch);
        }

        for (int i = 0; i < _islands.Count; i++)
        {
            GameObject go = _islands[i].go;
            if (go != null)
            {
                go.SetActive(false);
                Destroy(go);
            }
        }
        _islands.Clear();

        if (_islandRoot != null)
        {
            _islandRoot.SetActive(false);
            Destroy(_islandRoot);
            _islandRoot = null;
        }
        if (_staticRoot != null)
        {
            _staticRoot.SetActive(false);
            Destroy(_staticRoot);
            _staticRoot = null;
        }
        _groundBuilt = false;

        _cameraDirtySet.Clear();
        _cameraDirtyList.Clear();
        _cameraDirtyBatch.Clear();

        _staticBrickGOs.Clear();
        _staticDirtySet.Clear();
        _staticDirtyList.Clear();
        _staticBuildSet.Clear();
        _staticBuildList.Clear();
        _regionScans.Clear();
        _boxScratch.Clear();

        if (_slotUsed != null)
        {
            for (int i = 0; i < _slotUsed.Length; i++) _slotUsed[i] = false;
        }
        _nextIslandId = 0;
    }
}
