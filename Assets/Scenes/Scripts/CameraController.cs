using System.Collections.Generic;
using UnityEngine;

/// <summary>
/// 第一人称摄像机控制器（P0 先行：物理驱动）。
///
/// 原版键位不变：WASD 移动、鼠标右键转向、Space 上升、LeftCtrl 下降、LeftShift 加速、Escape 解锁光标。
///
/// 物理改造（docs/体素破坏与物理掉落_实施方案.md §4.3）：
///   - 物理体（Rigidbody + CapsuleCollider，原点=脚底）是独立根对象，不随俯仰旋转；相机眼睛在脚底上方 eyeHeight；
///     相机作为子物体跟随它，视角旋转仍由脚本写 transform.rotation；
///   - 位置由 Rigidbody 驱动（FixedUpdate 里按目标速度 MoveTowards 逼近，Interpolate 平滑、CCD 防穿墙）；
///   - 是否受重力可切：false = 零重力飞行；true = 手动重力下落（按世界尺度调 gravityAcceleration）+ Space/Ctrl 竖直推力；
///   - P0 提供临时地面 + 边界盒碰撞环境（enableTestEnvironment）与相机周围流式体素碰撞体（enableVoxelColliders），
///     P3 接入体素静态碰撞体后可关闭；
///   - 相机球体碰撞体在默认层，后续可直接撞上/站上掉落的体素岛。
/// </summary>
[RequireComponent(typeof(Camera))]
public class CameraController : MonoBehaviour
{
    [Header("移动设置")]
    [Tooltip("移动速度（单位/秒）")]
    public float moveSpeed = 5f;

    [Tooltip("加速倍率（按住 Left Shift 时生效）")]
    public float sprintMultiplier = 2f;

    [Header("物理设置（P0 先行）")]
    [Tooltip("是否受重力：false = 零重力飞行；true = 受重力下落（Space/LeftCtrl 提供竖直推力）")]
    public bool enableGravity = false;

    [Tooltip("速度逼近加速度（单位/秒²）；越大起步/刹车越跟手（水平移动与 Space/Ctrl 竖直推力共性）")]
    public float moveAcceleration = 400f;

    [Tooltip("Rigidbody 线性阻尼（同时限制终端下落速度；0 = 不阻尼，越大下落越慢）")]
    public float drag = 0.5f;

    [Tooltip("Rigidbody 角阻尼（旋转由脚本冻结，仅保持一致）")]
    public float angularDrag = 0f;

    public float mass = 1f;

    [Tooltip("胶囊碰撞体半径（世界单位；城市里 1 体素 = 1 单位，默认 1.5 体素 ≈ 9cm 半宽，可过体素门洞）")]
    public float colliderRadius = 1.5f;

    [Tooltip("眼睛离脚底（碰撞体底部/地面）的高度（世界单位）；默认 12 ≈ 城市里车门高度；也是胶囊高度")]
    public float eyeHeight = 12f;

    [Tooltip("行走跨步最大高差（世界单位/体素格）；重力模式下遇到 ≤ 该高度的高差自动抬上去（默认 3 体素），0 = 关闭")]
    public float maxStepHeight = 3f;

    [Tooltip("重力加速度（世界单位/秒²，手动施加，不依赖 ProjectSettings 全局重力）；城市 1 体素=6.25cm 时地球重力≈157，调大下落更快")]
    public float gravityAcceleration = 150f;

    [Tooltip("重力模式下 Space/LeftCtrl 的目标竖直速度（不受 moveSpeed/冲刺影响）；调大上升/强制下降更快")]
    public float gravityVerticalSpeed = 120f;

    [Tooltip("自由下落最大速度（世界单位/秒）；限制坠落末速，避免高速下落穿透地面/超出碰撞体流式覆盖")]
    public float maxFallSpeed = 150f;

    [Header("P0 临时碰撞环境")]
    [Tooltip("运行时创建临时地面 + 边界盒，供相机物理测试；P3 接入体素静态碰撞体后可关闭")]
    public bool enableTestEnvironment = true;

    [Tooltip("没有 VoxelWorld 数据时的默认地面顶面高度（世界 Y）")]
    public float fallbackGroundTopY = 0f;

    [Header("P0 相机-体素碰撞（流式）")]
    [Tooltip("在相机周围生成静态体素 BoxCollider，让相机与体素场景真实碰撞（P3 接入 VoxelPhysicsBridge 后由正式方案替代）")]
    public bool enableVoxelColliders = true;

    [Tooltip("流式生成半径（体素格数；实际世界距离 = 半径 × voxelScale）")]
    public float voxelColliderRadius = 48f;

    [Tooltip("相机移动超过该世界距离后重建周围体素碰撞体（需明显小于半径，避免走到碰撞体覆盖边缘）")]
    public float voxelColliderRefreshDistance = 24f;

    [Header("自动落点（体素顶面）")]
    [Tooltip("VoxelWorld 首次就绪/重建后，自动把相机落到一处带净空的体素顶面上（每个 VoxelWorld 只执行一次）")]
    public bool autoSpawnOnVoxelTop = true;

    [Header("转向设置")]
    [Tooltip("鼠标灵敏度")]
    public float mouseSensitivity = 2f;

    [Header("输入设置")]
    [Tooltip("是否需要按住鼠标右键才能转向")]
    public bool requireRightClick = true;

    private float _rotationX = 0f;
    private float _rotationY = 0f;

    private GameObject _body;     // 独立物理体根对象（不随相机旋转）
    private Rigidbody _rb;
    private CapsuleCollider _collider;
    private PhysicMaterial _zeroFrictionMat; // 零摩擦材质：避免贴地/贴墙时摩擦抵消脚本给定的速度

    // P0 临时碰撞环境（不跟随相机移动，场景重建/禁用时销毁）
    private GameObject _testEnvRoot;
    private VoxelWorld _testEnvWorld;

    // P0 相机-体素碰撞体（流式，仅覆盖相机周围半径内的静态砖）
    private GameObject _voxelColliderRoot;
    private VoxelWorld _voxelColliderWorld;
    private Vector3 _voxelColliderCenter;
    private bool _voxelColliderBuilt;
    private int _voxelColliderBrickCount;
    private int _voxelColliderBoxCount;
    private float _lastLiftLogTime = -10f;
    private float _lastStepLogTime = -10f;
    private int _stepLogSuppressed;
    private Vector3 _lastSafeBodyPos;    // 上一次确认未嵌入体素的物理体位置（脚底）
    private bool _hasSafeBodyPos;
    private VoxelWorld _autoSpawnWorld;   // 已做过自动落点的 VoxelWorld（场景重建后重新执行）
    private bool _isQuitting;
    private readonly List<BoxData> _boxScratch = new List<BoxData>(8);
    private readonly byte[] _brickGridScratch = new byte[VoxelWorld.BrickCells];
    private readonly Dictionary<ulong, GameObject> _brickColliderObjects = new Dictionary<ulong, GameObject>(); // 砖 key → 碰撞体 GO（局部刷新用）
    private readonly HashSet<ulong> _dirtyBrickScratch = new HashSet<ulong>();

    private void Awake()
    {
        // 旧版本可能把 Rigidbody / Collider 挂在相机本体上：清掉，物理统一交给独立的碰撞体对象
        var legacyRb = GetComponent<Rigidbody>();
        if (legacyRb != null) Destroy(legacyRb);
        var legacySphere = GetComponent<SphereCollider>();
        if (legacySphere != null) { legacySphere.enabled = false; Destroy(legacySphere); }
        var legacyCapsule = GetComponent<CapsuleCollider>();
        if (legacyCapsule != null) { legacyCapsule.enabled = false; Destroy(legacyCapsule); }

        // 物理体独立成根对象（不随相机俯仰旋转）：原点 = 脚底；胶囊从脚底立到眼睛高度，碰撞与可见身体一致
        float radius = Mathf.Max(0.05f, colliderRadius);
        float height = CapsuleHeight();

        _body = new GameObject("[CameraPhysicsBody]");
        _body.transform.position = transform.position - Vector3.up * Mathf.Max(0f, eyeHeight);
        _body.transform.rotation = Quaternion.identity;

        _rb = _body.AddComponent<Rigidbody>();
        _collider = _body.AddComponent<CapsuleCollider>();
        _collider.direction = 1; // Y 轴
        _collider.radius = radius;
        _collider.height = height;
        _collider.center = new Vector3(0f, height * 0.5f, 0f); // 胶囊底部落在 body 原点（脚底）

        // 零摩擦物理材质：贴地时默认材质摩擦（0.6）会把每帧脚本给的水平/竖直速度抵掉，导致 WASD 推不动
        _zeroFrictionMat = new PhysicMaterial("CameraZeroFriction")
        {
            dynamicFriction = 0f,
            staticFriction = 0f,
            bounciness = 0f,
            frictionCombine = PhysicMaterialCombine.Minimum,
            bounceCombine = PhysicMaterialCombine.Minimum,
        };
        _collider.sharedMaterial = _zeroFrictionMat;

        // 相机不挂到物理体下（避免退出 Play 时 OnDestroy 改父级报错）：在 LateUpdate 里跟随物理体位置
        transform.position = _body.transform.position + Vector3.up * Mathf.Max(0f, eyeHeight);
        ApplyRigidbodySettings();
    }

    private void Start()
    {
        // 初始化旋转角度为当前摄像机的欧拉角
        Vector3 euler = transform.eulerAngles;
        _rotationX = euler.y;
        _rotationY = euler.x;

        // 如果不需要右键按住，则锁定并隐藏光标
        if (!requireRightClick)
        {
            Cursor.lockState = CursorLockMode.Locked;
            Cursor.visible = false;
        }

        RefreshTestEnvironment(force: true);
    }

    private void OnApplicationQuit()
    {
        _isQuitting = true;
    }

    private void OnDisable()
    {
        // 退出 Play / 关闭编辑器时让 Unity 统一销毁运行时对象；在 teardown 阶段再 Destroy 可能干扰编辑器退出/域卸载
        if (_isQuitting) return;

        if (_rb != null)
        {
            _rb.velocity = Vector3.zero;
            _rb.isKinematic = true;
        }
        DestroyTestEnvironment();
        DestroyVoxelColliders();
    }

    private void OnDestroy()
    {
        if (_isQuitting)
        {
            _body = null;
            _rb = null;
            _collider = null;
            _zeroFrictionMat = null;
            _testEnvRoot = null;
            _voxelColliderRoot = null;
            return;
        }

        DestroyTestEnvironment();
        DestroyVoxelColliders();

        if (_body != null)
        {
            Destroy(_body);
            _body = null;
            _rb = null;
            _collider = null;
        }
        if (_zeroFrictionMat != null)
        {
            Destroy(_zeroFrictionMat);
            _zeroFrictionMat = null;
        }
    }

    private void Update()
    {
        HandleRotation();

        // 按 Escape 键退出光标锁定
        if (Input.GetKeyDown(KeyCode.Escape))
        {
            Cursor.lockState = CursorLockMode.None;
            Cursor.visible = true;
        }

        // VoxelWorld 首次就绪/重建后：自动落到体素顶面
        TryAutoSpawnOnVoxel(VoxelWorld.Active);

        // VoxelWorld 就绪/重建后（或开关变化）同步临时碰撞环境与周围体素碰撞体
        RefreshTestEnvironment(force: false);
        RefreshVoxelColliders(force: false);
    }

    /// <summary>相机（眼睛）跟随物理体：物理体原点 = 脚底，眼睛在脚底上方 eyeHeight。</summary>
    private void LateUpdate()
    {
        if (_body == null) return;
        transform.position = _body.transform.position + Vector3.up * Mathf.Max(0f, eyeHeight);
    }

    private void FixedUpdate()
    {
        if (_rb == null) return;

        ApplyRigidbodySettings();

        // 碰撞体流式刷新放到 FixedUpdate（每个物理步）：低帧率/卡顿时也不会出现“一帧下坠太远掉出碰撞体覆盖”
        RefreshVoxelColliders(force: false);

        float speed = moveSpeed;
        if (Input.GetKey(KeyCode.LeftShift))
            speed *= sprintMultiplier;

        Vector3 forward = transform.forward;
        Vector3 right   = transform.right;

        Vector3 moveDir = Vector3.zero;
        if (Input.GetKey(KeyCode.W)) moveDir += forward;
        if (Input.GetKey(KeyCode.S)) moveDir -= forward;
        if (Input.GetKey(KeyCode.D)) moveDir += right;
        if (Input.GetKey(KeyCode.A)) moveDir -= right;

        // 嵌入检测/恢复放在拿到输入方向之后：嵌入时先尝试沿移动方向跨台阶（楼梯/体素斜坡），
        // 跨不上去（高墙/天花板/非重力飞行）才回退到上一安全位置
        if (enableVoxelColliders)
        {
            VoxelWorld w = VoxelWorld.Active;
            if (w != null)
            {
                Vector3 hDir = moveDir;
                hDir.y = 0f;
                if (hDir.sqrMagnitude > 1e-6f) hDir.Normalize();
                PlaceBodyClearOfVoxels(w, enableGravity ? hDir : Vector3.zero);
            }
        }

        float dv = moveAcceleration * Time.fixedDeltaTime;

        if (!enableGravity)
        {
            // 零重力飞行：WASD 跟随相机朝向（含俯仰，与原版一致）+ 世界上下
            Vector3 dir = moveDir;
            if (Input.GetKey(KeyCode.Space))      dir += Vector3.up;
            if (Input.GetKey(KeyCode.LeftControl)) dir += Vector3.down;

            if (dir.sqrMagnitude > 1e-6f) dir.Normalize();
            Vector3 targetVel = dir * speed;
            _rb.velocity = Vector3.MoveTowards(_rb.velocity, targetVel, dv);
        }
        else
        {
            // 重力模式：WASD 只驱动水平（XZ）速度；竖直由重力 + Space/LeftCtrl 推力控制
            moveDir.y = 0f;
            if (moveDir.sqrMagnitude > 1e-6f) moveDir.Normalize();

            // 跨台阶：贴着地面顶到低矮障碍（门槛/花台）时自动抬上去（用 VoxelWorld 体素数据判定）
            if (moveDir.sqrMagnitude > 1e-6f && enableVoxelColliders && maxStepHeight > 0f)
            {
                VoxelWorld world = VoxelWorld.Active;
                if (world != null) TryStepUp(world, moveDir);
            }

            Vector3 curH = new Vector3(_rb.velocity.x, 0f, _rb.velocity.z);
            Vector3 targetH = moveDir * speed;
            curH = Vector3.MoveTowards(curH, targetH, dv);

            float vy = _rb.velocity.y;
            if (Input.GetKey(KeyCode.Space))
                vy = Mathf.MoveTowards(vy, gravityVerticalSpeed, dv); // 按住 Space 时本帧不加下坠，净加速度 = MoveTowards 速率
            else if (Input.GetKey(KeyCode.LeftControl))
                vy = Mathf.MoveTowards(vy, -gravityVerticalSpeed, dv);
            else
                vy -= gravityAcceleration * Time.fixedDeltaTime; // 手动重力（世界单位，不受 ProjectSettings -9.81 限制）

            float maxFall = Mathf.Max(0.01f, maxFallSpeed);
            if (vy < -maxFall) vy = -maxFall; // 限制坠落末速，防止高速穿透/流式碰撞体跟不上

            _rb.velocity = new Vector3(curH.x, vy, curH.z);
        }
    }

    /// <summary>物理体当前权威位置（物理步内用 Rigidbody.position，避免插值 Transform 滞后）。</summary>
    private Vector3 BodyPosition
    {
        get
        {
            if (_rb != null) return _rb.position;
            return (_body != null) ? _body.transform.position : transform.position;
        }
    }

    private void ApplyRigidbodySettings()
    {
        if (_rb == null) return;

        // 只在值变化时才写：每帧重设 interpolation / collisionDetectionMode 会干扰插值与 CCD
        if (_rb.useGravity) _rb.useGravity = false; // 重力在 FixedUpdate 手动施加（gravityAcceleration）
        if (!Mathf.Approximately(_rb.drag, drag)) _rb.drag = drag;
        if (!Mathf.Approximately(_rb.angularDrag, angularDrag)) _rb.angularDrag = angularDrag;
        if (!Mathf.Approximately(_rb.mass, mass)) _rb.mass = mass;
        if (_rb.constraints != RigidbodyConstraints.FreezeRotation) _rb.constraints = RigidbodyConstraints.FreezeRotation; // 物理体恒为单位旋转
        if (_rb.interpolation != RigidbodyInterpolation.Interpolate) _rb.interpolation = RigidbodyInterpolation.Interpolate; // FixedUpdate 50Hz → 渲染帧平滑
        if (_rb.collisionDetectionMode != CollisionDetectionMode.ContinuousDynamic) _rb.collisionDetectionMode = CollisionDetectionMode.ContinuousDynamic; // 防高速穿墙
        if (_rb.isKinematic) _rb.isKinematic = false;

        float r = Mathf.Max(0.05f, colliderRadius);
        float h = CapsuleHeight();
        if (_collider != null)
        {
            if (!Mathf.Approximately(_collider.radius, r)) _collider.radius = r;
            if (!Mathf.Approximately(_collider.height, h)) _collider.height = h;
            _collider.direction = 1;
            _collider.center = new Vector3(0f, h * 0.5f, 0f);
        }
    }

    /// <summary>胶囊高度（脚底 → 眼睛），至少 2×半径。</summary>
    private float CapsuleHeight()
    {
        float r = Mathf.Max(0.05f, colliderRadius);
        return Mathf.Max(Mathf.Max(0.01f, eyeHeight), r * 2f);
    }

    /// <summary>
    /// 处理鼠标转向（视角由脚本控制，物理只负责位置）
    /// </summary>
    private void HandleRotation()
    {
        // 如果使用右键模式，点击右键时锁定光标
        if (requireRightClick)
        {
            if (Input.GetMouseButtonDown(1))
            {
                Cursor.lockState = CursorLockMode.Locked;
                Cursor.visible = false;
            }
            if (Input.GetMouseButtonUp(1))
            {
                Cursor.lockState = CursorLockMode.None;
                Cursor.visible = true;
            }

            // 只有在光标锁定时才处理转向
            if (Cursor.lockState != CursorLockMode.Locked)
                return;
        }

        float mouseX = Input.GetAxis("Mouse X") * mouseSensitivity;
        float mouseY = Input.GetAxis("Mouse Y") * mouseSensitivity;

        // 水平旋转（绕 Y 轴）
        _rotationX += mouseX;
        // 垂直旋转（绕 X 轴），限制在 -90 ~ 90 度之间防止翻转
        _rotationY -= mouseY;
        _rotationY = Mathf.Clamp(_rotationY, -90f, 90f);

        transform.rotation = Quaternion.Euler(_rotationY, _rotationX, 0f);
    }

    // ============================================================
    //  自动落点：在体素顶面找一处可站立的位置
    // ============================================================

    private struct SpawnBrickColumn
    {
        public int bx, bz;
        public float distSq;
    }

    /// <summary>
    /// 首次拿到 VoxelWorld（或场景重建后）把相机落到体素顶面上。
    /// 每个 VoxelWorld 实例只执行一次，之后交给玩家自由移动。
    /// </summary>
    private void TryAutoSpawnOnVoxel(VoxelWorld world)
    {
        if (!autoSpawnOnVoxelTop) return;
        if (world == null || ReferenceEquals(world, _autoSpawnWorld)) return;
        _autoSpawnWorld = world;

        if (!TryFindVoxelTopSpawn(world, out Vector3 feetWorld, out Vector3Int sceneCell))
        {
            Debug.LogWarning("[CameraController] 自动落点：未找到带净空的体素顶面，保留当前位置");
            return;
        }

        if (_rb != null)
        {
            _rb.velocity = Vector3.zero;
            _rb.position = feetWorld;
        }
        if (_body != null) _body.transform.position = feetWorld;
        transform.position = feetWorld + Vector3.up * Mathf.Max(0f, eyeHeight);

        // 立即在落点周围生成体素碰撞体，避免落点处首帧无碰撞
        if (enableVoxelColliders) RefreshVoxelColliders(force: true);

        Debug.Log($"[CameraController] 自动落点：体素顶面格=({sceneCell.x},{sceneCell.y},{sceneCell.z})，" +
                  $"脚底=({feetWorld.x:0.##},{feetWorld.y:0.##},{feetWorld.z:0.##})，" +
                  $"眼高={transform.position.y:0.##}");
    }

    /// <summary>
    /// 以活跃体素包围盒的水平中心为起点，按砖列由近到远搜索一列「顶面可站立」的体素：
    ///   1) 取该列最高占据体素的顶面（gyTop + 1）；
    ///   2) 顶面水平 4 邻列在 2 格内有体素（排除 1 格细柱子）；
    ///   3) 胶囊碰撞体在该点无重叠（净空足够，不站进墙体/屋檐里）。
    /// 输出脚底世界坐标与对应体素格坐标（scene-space）。
    /// </summary>
    private bool TryFindVoxelTopSpawn(VoxelWorld world, out Vector3 feetWorld, out Vector3Int sceneCell)
    {
        feetWorld = default;
        sceneCell = default;
        if (world == null || world.BrickCount == 0) return false;

        float scale = Mathf.Max(1e-4f, world.VoxelScale);
        Vector3Int gMin = world.ActiveMin - world.RootMin;   // grid 空间整数包围盒（含）
        Vector3Int gMax = world.ActiveMax - world.RootMin;
        if (gMax.x < gMin.x || gMax.y < gMin.y || gMax.z < gMin.z) return false;

        // 以包围盒水平中心为基准，收集去重后的砖 XZ 列并按距离排序（砖只存在于有几何的地方）
        float centerX = (gMin.x + gMax.x + 1) * 0.5f;
        float centerZ = (gMin.z + gMax.z + 1) * 0.5f;
        var columns = new List<SpawnBrickColumn>(256);
        var seen = new HashSet<ulong>();
        foreach (var kv in world.EnumerateBricks())
        {
            ulong key = kv.Key;
            int bx = VoxelWorld.KeyAxisX(key);
            int bz = VoxelWorld.KeyAxisZ(key);
            ulong colKey = ((ulong)(uint)bx) | ((ulong)(uint)bz << 32);
            if (!seen.Add(colKey)) continue;

            float ccx = bx * VoxelWorld.BrickSize + VoxelWorld.BrickSize * 0.5f;
            float ccz = bz * VoxelWorld.BrickSize + VoxelWorld.BrickSize * 0.5f;
            float dx = ccx - centerX, dz = ccz - centerZ;
            columns.Add(new SpawnBrickColumn { bx = bx, bz = bz, distSq = dx * dx + dz * dz });
        }
        if (columns.Count == 0) return false;
        columns.Sort((a, b) => a.distSq.CompareTo(b.distSq));

        for (int ci = 0; ci < columns.Count; ci++)
        {
            int x0 = columns[ci].bx * VoxelWorld.BrickSize;
            int z0 = columns[ci].bz * VoxelWorld.BrickSize;
            for (int lz = 0; lz < VoxelWorld.BrickSize; lz++)
            {
                for (int lx = 0; lx < VoxelWorld.BrickSize; lx++)
                {
                    int gx = x0 + lx, gz = z0 + lz;
                    if (gx < gMin.x || gx > gMax.x || gz < gMin.z || gz > gMax.z) continue;
                    if (!TryMakeSpawnAtColumn(world, gx, gz, gMin, gMax, scale, out feetWorld, out int gyTop))
                        continue;

                    sceneCell = new Vector3Int(gx + world.RootMin.x,
                                               gyTop + world.RootMin.y,
                                               gz + world.RootMin.z);
                    return true;
                }
            }
        }
        return false;
    }

    /// <summary>评估单列 (gx,gz)：最高体素顶面是否可作为站立落点。</summary>
    private bool TryMakeSpawnAtColumn(VoxelWorld world, int gx, int gz,
                                      Vector3Int gMin, Vector3Int gMax, float scale,
                                      out Vector3 feetWorld, out int gyTop)
    {
        feetWorld = default;
        gyTop = int.MinValue;

        // 1) 该列最高占据体素（按砖从高到低查，空砖直接跳过）
        int bx = gx >> 3, bz = gz >> 3;
        int lx = gx & 7, lz = gz & 7;
        int byTop = gMax.y >> 3;
        int byBot = gMin.y >> 3;
        for (int by = byTop; by >= byBot; by--)
        {
            if (!world.TryGetBrickAt(bx, by, bz, out VoxelWorld.Brick brick)) continue;
            int lyTop = (by == byTop) ? Mathf.Min(7, gMax.y & 7) : 7;
            int lyBot = (by == byBot) ? Mathf.Max(0, gMin.y & 7) : 0;
            for (int ly = lyTop; ly >= lyBot; ly--)
            {
                int bit = (lz << 6) | (ly << 3) | lx;
                if ((brick.occ[bit >> 5] & (1u << (bit & 31))) == 0u) continue;
                gyTop = (by << 3) + ly;
                break;
            }
            if (gyTop != int.MinValue) break;
        }
        if (gyTop == int.MinValue) return false;

        // 2) 支撑检查：水平 4 邻列在 [gyTop-2, gyTop] 内有体素（排除 1 格细柱子/悬崖尖）
        int support = 0;
        for (int s = 0; s < 4; s++)
        {
            int nx = gx + (s == 0 ? 1 : (s == 1 ? -1 : 0));
            int nz = gz + (s == 2 ? 1 : (s == 3 ? -1 : 0));
            for (int d = 0; d <= 2; d++)
            {
                if (world.IsOccupiedGrid(nx, gyTop - d, nz)) { support++; break; }
            }
        }
        if (support < 3) return false;

        // 3) 净空检查：胶囊在该点不得与体素重叠（半径/高度与物理体一致）
        Vector3 feet = world.GridToWorld(new Vector3(gx + 0.5f, gyTop + 1, gz + 0.5f));
        feet.y += 0.05f * scale;   // 避免首帧微小穿透
        if (CapsuleOverlapsVoxels(world, feet, colliderRadius, CapsuleHeight())) return false;

        feetWorld = feet;
        return true;
    }

    // ============================================================
    //  P0 临时碰撞环境：地面 + 四周边界盒（静态 BoxCollider，无渲染器）
    // ============================================================

    private void RefreshTestEnvironment(bool force)
    {
        if (!enableTestEnvironment)
        {
            if (_testEnvRoot != null) DestroyTestEnvironment();
            return;
        }

        VoxelWorld world = VoxelWorld.Active;
        if (!force && _testEnvRoot != null && ReferenceEquals(world, _testEnvWorld)) return;

        BuildTestEnvironment(world);
    }

    private void DestroyTestEnvironment()
    {
        if (_testEnvRoot != null)
        {
            Destroy(_testEnvRoot);
            _testEnvRoot = null;
        }
        _testEnvWorld = null;
    }

    private void BuildTestEnvironment(VoxelWorld world)
    {
        DestroyTestEnvironment();
        _testEnvWorld = world;

        float groundTopY;
        Vector3 min, max;

        if (world != null)
        {
            // 地面顶面 = 活跃最底层体素的顶面（scene y = ActiveMin.y + 1）
            Vector3 wmin = world.WorldMin;
            Vector3 wmax = world.WorldMax;
            int topGridY = world.ActiveMin.y + 1 - world.RootMin.y;
            groundTopY = world.GridToWorld(new Vector3(0f, topGridY, 0f)).y;
            min = new Vector3(wmin.x, groundTopY, wmin.z);
            max = new Vector3(wmax.x, Mathf.Max(wmax.y, groundTopY), wmax.z);
        }
        else
        {
            // 尚无 VoxelWorld 数据：退回到默认范围
            groundTopY = fallbackGroundTopY;
            min = new Vector3(-256f, groundTopY, -256f);
            max = new Vector3( 256f, groundTopY + 512f,  256f);
        }

        // 把相机当前位置纳入范围，避免出生在边界盒外
        const float margin = 4f;
        Vector3 camPos = transform.position;
        min.x = Mathf.Min(min.x, camPos.x - margin);
        min.y = Mathf.Min(min.y, groundTopY);
        min.z = Mathf.Min(min.z, camPos.z - margin);
        max.x = Mathf.Max(max.x, camPos.x + margin);
        max.y = Mathf.Max(max.y, camPos.y + margin);
        max.z = Mathf.Max(max.z, camPos.z + margin);

        min.x -= margin; max.x += margin;
        min.z -= margin; max.z += margin;
        max.y += 64f;

        var root = new GameObject("[CameraPhysicsTestEnv]");
        _testEnvRoot = root;

        // 地面：顶面 = groundTopY，向下 4 单位厚
        const float groundThickness = 4f;
        AddBox(root.transform, "Ground",
            new Vector3((min.x + max.x) * 0.5f, groundTopY - groundThickness * 0.5f, (min.z + max.z) * 0.5f),
            new Vector3(max.x - min.x, groundThickness, max.z - min.z));

        // 四周边界墙
        const float wallThickness = 2f;
        float wallBottom = groundTopY - groundThickness;
        float wallHeight = Mathf.Max(1f, max.y - wallBottom);
        float wallCenterY = wallBottom + wallHeight * 0.5f;
        float widthX = max.x - min.x + wallThickness * 2f;
        float widthZ = max.z - min.z + wallThickness * 2f;
        float centerX = (min.x + max.x) * 0.5f;
        float centerZ = (min.z + max.z) * 0.5f;

        AddBox(root.transform, "WallMinX",
            new Vector3(min.x - wallThickness * 0.5f, wallCenterY, centerZ),
            new Vector3(wallThickness, wallHeight, widthZ));
        AddBox(root.transform, "WallMaxX",
            new Vector3(max.x + wallThickness * 0.5f, wallCenterY, centerZ),
            new Vector3(wallThickness, wallHeight, widthZ));
        AddBox(root.transform, "WallMinZ",
            new Vector3(centerX, wallCenterY, min.z - wallThickness * 0.5f),
            new Vector3(widthX, wallHeight, wallThickness));
        AddBox(root.transform, "WallMaxZ",
            new Vector3(centerX, wallCenterY, max.z + wallThickness * 0.5f),
            new Vector3(widthX, wallHeight, wallThickness));

        Debug.Log($"[CameraController] P0 测试碰撞环境：groundTopY={groundTopY:0.##}，" +
                  $"x[{min.x:0.#},{max.x:0.#}] z[{min.z:0.#},{max.z:0.#}] wallTop={wallBottom + wallHeight:0.#}" +
                  $"（{(world != null ? "按 VoxelWorld 活跃范围" : "无 VoxelWorld，用默认范围")}）");
    }

    // ============================================================
    //  P0 相机-体素碰撞体（流式）：相机周围半径内的静态砖 → 贪心盒 BoxCollider
    // ============================================================

    private struct BoxData
    {
        public Vector3 center; // 砖局部（体素格坐标，相对砖原点）
        public Vector3 size;   // 体素格尺寸
    }

    private void RefreshVoxelColliders(bool force)
    {
        if (!enableVoxelColliders)
        {
            if (_voxelColliderRoot != null) DestroyVoxelColliders();
            return;
        }

        VoxelWorld world = VoxelWorld.Active;
        if (world == null)
        {
            if (_voxelColliderRoot != null) DestroyVoxelColliders();
            return;
        }

        // 以物理体（脚底）而不是眼睛为中心：保证下坠/移动时碰撞体覆盖始终包住身体
        Vector3 centerWorld = BodyPosition;
        float refresh = Mathf.Max(0.01f, voxelColliderRefreshDistance);
        if (!force && _voxelColliderBuilt && _voxelColliderRoot != null &&
            ReferenceEquals(world, _voxelColliderWorld) &&
            (centerWorld - _voxelColliderCenter).sqrMagnitude < refresh * refresh)
            return;

        BuildVoxelColliders(world, centerWorld);
    }

    private void DestroyVoxelColliders()
    {
        if (_voxelColliderRoot != null)
        {
            Destroy(_voxelColliderRoot);
            _voxelColliderRoot = null;
        }
        _brickColliderObjects.Clear();
        _voxelColliderWorld = null;
        _voxelColliderBuilt = false;
    }

    private void BuildVoxelColliders(VoxelWorld world, Vector3 camWorld)
    {
        bool worldChanged = !ReferenceEquals(world, _voxelColliderWorld);
        DestroyVoxelColliders();
        if (worldChanged) _hasSafeBodyPos = false;
        _voxelColliderWorld = world;
        _voxelColliderCenter = camWorld;
        _voxelColliderBuilt = true;

        var root = new GameObject("[CameraVoxelColliders]");
        _voxelColliderRoot = root;

        Vector3 cg = world.WorldToGrid(camWorld);
        float radiusGrid = Mathf.Max(VoxelWorld.BrickSize, voxelColliderRadius);
        int bs = VoxelWorld.BrickSize;
        int bx0 = Mathf.FloorToInt((cg.x - radiusGrid) / bs);
        int bx1 = Mathf.FloorToInt((cg.x + radiusGrid) / bs);
        int by0 = Mathf.FloorToInt((cg.y - radiusGrid) / bs);
        int by1 = Mathf.FloorToInt((cg.y + radiusGrid) / bs);
        int bz0 = Mathf.FloorToInt((cg.z - radiusGrid) / bs);
        int bz1 = Mathf.FloorToInt((cg.z + radiusGrid) / bs);

        float scale = world.VoxelScale;
        int brickCount = 0, boxCount = 0;

        for (int bz = bz0; bz <= bz1; bz++)
        {
            for (int by = by0; by <= by1; by++)
            {
                for (int bx = bx0; bx <= bx1; bx++)
                {
                    if (!world.TryGetBrickAt(bx, by, bz, out VoxelWorld.Brick brick)) continue;

                    _boxScratch.Clear();
                    DecomposeBrick(brick.occ, _brickGridScratch, _boxScratch);
                    if (_boxScratch.Count == 0) continue;
                    brickCount++;

                    Vector3 brickOriginWorld = world.GridToWorld(new Vector3(bx * bs, by * bs, bz * bs));
                    var go = CreateBrickColliderObject(bx, by, bz, brickOriginWorld, root.transform, scale, _boxScratch, out int brickBoxes);
                    boxCount += brickBoxes;
                    _brickColliderObjects[VoxelWorld.PackKey3(bx, by, bz)] = go;
                }
            }
        }

        Physics.SyncTransforms();
        _voxelColliderBrickCount = brickCount;
        _voxelColliderBoxCount = boxCount;

        // 每次重建后都校验：若物理体当前嵌在体素里（出生离地不足 / 异常穿透），立即恢复
        PlaceBodyClearOfVoxels(world, Vector3.zero);

        Debug.Log($"[CameraController] 体素碰撞体流式生成：砖={brickCount}，盒={boxCount}，" +
                  $"半径={radiusGrid}格，中心=({cg.x:0.#},{cg.y:0.#},{cg.z:0.#})");
    }

    /// <summary>按给定贪心盒列表创建一块砖的碰撞体 GO（不登记字典，由调用方决定）。</summary>
    private static GameObject CreateBrickColliderObject(int bx, int by, int bz, Vector3 originWorld, Transform parent,
                                                        float scale, List<BoxData> boxes, out int boxCount)
    {
        var go = new GameObject("Brick_" + bx + "_" + by + "_" + bz);
        go.transform.SetParent(parent, false);
        go.transform.position = originWorld;

        boxCount = 0;
        for (int i = 0; i < boxes.Count; i++)
        {
            BoxData bd = boxes[i];
            var col = go.AddComponent<BoxCollider>();
            col.center = bd.center * scale;
            col.size   = bd.size * scale;
            boxCount++;
        }
        return go;
    }

    /// <summary>
    /// 外部删除体素后调用：只重建被删体素所在砖的流式 BoxCollider（局部脏砖刷新）。
    /// 不在当前流式覆盖内的砖不处理（原本无 GO）；被删空的砖移除 GO 与全部盒。
    /// </summary>
    public void NotifyVoxelsChanged(IReadOnlyList<Vector3Int> sceneVoxels)
    {
        if (sceneVoxels == null || sceneVoxels.Count == 0) return;
        if (!enableVoxelColliders || !_voxelColliderBuilt || _voxelColliderRoot == null) return;

        VoxelWorld world = _voxelColliderWorld;
        if (world == null || !ReferenceEquals(world, VoxelWorld.Active)) return;

        _dirtyBrickScratch.Clear();
        for (int i = 0; i < sceneVoxels.Count; i++)
        {
            Vector3Int g = world.SceneToGrid(sceneVoxels[i]);
            _dirtyBrickScratch.Add(VoxelWorld.PackKey3(g.x >> 3, g.y >> 3, g.z >> 3));
        }

        const int bs = VoxelWorld.BrickSize;
        float scale = world.VoxelScale;
        int rebuilt = 0, cleared = 0, newBoxes = 0;

        foreach (ulong key in _dirtyBrickScratch)
        {
            // 只处理当前流式覆盖内、原本有碰撞体 GO 的砖（原本空砖不会因删除变非空）
            if (!_brickColliderObjects.TryGetValue(key, out GameObject oldGo)) continue;
            _brickColliderObjects.Remove(key);
            if (oldGo != null)
            {
                oldGo.SetActive(false);   // 立即禁用碰撞体，Destroy 帧末回收
                Destroy(oldGo);
            }

            int bx = VoxelWorld.KeyAxisX(key);
            int by = VoxelWorld.KeyAxisY(key);
            int bz = VoxelWorld.KeyAxisZ(key);
            if (!world.TryGetBrickAt(bx, by, bz, out VoxelWorld.Brick brick)) { cleared++; continue; }

            _boxScratch.Clear();
            DecomposeBrick(brick.occ, _brickGridScratch, _boxScratch);
            if (_boxScratch.Count == 0) { cleared++; continue; }

            Vector3 originWorld = world.GridToWorld(new Vector3(bx * bs, by * bs, bz * bs));
            var go = CreateBrickColliderObject(bx, by, bz, originWorld, _voxelColliderRoot.transform, scale, _boxScratch, out int brickBoxes);
            _brickColliderObjects[key] = go;
            rebuilt++;
            newBoxes += brickBoxes;
        }

        if (rebuilt > 0 || cleared > 0)
        {
            Physics.SyncTransforms();
            Debug.Log($"[CameraController] 碰撞体局部刷新：脏砖={_dirtyBrickScratch.Count}，重建砖={rebuilt}（{newBoxes} 盒），删空移除砖={cleared}");
        }
    }

    /// <summary>重力行走跨步：前方当前高度被体素挡住时，尝试抬升 ≤ maxStepHeight 的整数体素层，直到前后都无重叠。返回是否发生了跨步。</summary>
    private bool TryStepUp(VoxelWorld world, Vector3 dir)
    {
        if (_body == null || _rb == null) return false;

        float scale = Mathf.Max(1e-4f, world.VoxelScale);
        float vy = _rb.velocity.y;

        float r = Mathf.Max(0.05f, colliderRadius);
        float h = CapsuleHeight();
        float rProbe = Mathf.Max(0.05f, r - 0.1f);
        // 探针胶囊上下也内缩 clearance：忽略贴地/贴顶的微小接触穿透，只在真正嵌入时触发跨步
        float clearance = Mathf.Max(0.25f, 0.3f * scale);
        float probeH = Mathf.Max(rProbe * 2f, h - 2f * clearance);

        Vector3 feet = _rb.position;
        Vector3 raisedFeet = feet + Vector3.up * clearance;
        float probeDist = Mathf.Max(0.2f, r * 0.5f);
        bool aheadBlocked = CapsuleOverlapsVoxels(world, raisedFeet + dir * probeDist, rProbe, probeH);

        // 上升中（跳/起飞）不跨步；下坡/跨步后自然下坠时（速度可能在 -3~-35）仍允许跨步，
        // 否则体素斜坡上每次跨完一步重力下坠后就被 vy 阈值拦住，导致“有的位置很难爬上去”
        float upLimit = 2f * scale;
        float downLimit = Mathf.Sqrt(2f * Mathf.Max(1f, gravityAcceleration) * Mathf.Max(0.5f, maxStepHeight)) + 5f;
        if (vy > upLimit || vy < -downLimit)
        {
            if (aheadBlocked)
                LogStepThrottled($"不跨步（vy 超限）：vy={vy:0.##}，允许范围=[-{downLimit:0.##},{upLimit:0.##}]，feet={FmtVec(feet)}，dir={FmtVec(dir)}");
            return false;
        }

        if (!aheadBlocked) return false;

        int maxSteps = Mathf.Max(1, Mathf.FloorToInt((maxStepHeight + 0.001f) / scale));
        // 目标高度吸附到体素格顶面（整数格边界）+ 微小抬升：
        // 脚底因物理接触误差常在格顶下方一点点（如 111.95 而非 112），直接用 feet + k*scale 会落在下一级台阶顶面下方，
        // 胶囊底部被台阶边缘挡住 → 反复摔回、需要反复尝试才能上去
        float baseGridY = Mathf.Round(world.WorldToGrid(feet).y);
        string trace = "";
        for (int k = 1; k <= maxSteps; k++)
        {
            Vector3 lifted = feet;
            lifted.y = world.GridToWorld(new Vector3(0f, baseGridY + k, 0f)).y + 0.12f * scale; // 精确落在第 k 层格顶上方（留出下一步重力下坠量，避免还被台阶边沿挡住）
            Vector3 liftedRaised = lifted + Vector3.up * clearance;
            bool posBlocked = CapsuleOverlapsVoxels(world, liftedRaised, rProbe, probeH);
            bool fwdBlocked = !posBlocked && CapsuleOverlapsVoxels(world, liftedRaised + dir * probeDist, rProbe, probeH);
            if (k <= 6) trace += $" k{k}:{(posBlocked ? "原位挡" : (fwdBlocked ? "前方挡" : "通过"))}";
            if (posBlocked || fwdBlocked) continue;

            _rb.position = lifted;
            _body.transform.position = lifted;
            Physics.SyncTransforms();
            _lastSafeBodyPos = lifted;
            _hasSafeBodyPos = true;
            Vector3 v = _rb.velocity;
            // 撞台阶时水平速度已被物理接触归零；跨步后重新给足沿 dir 的水平速度，
            // 否则重力在速度重建前就把人拉回台阶下面，表现为“反复尝试才能上去”
            float wishSpeed = moveSpeed * (Input.GetKey(KeyCode.LeftShift) ? sprintMultiplier : 1f);
            float along = v.x * dir.x + v.z * dir.z;
            if (along < wishSpeed)
            {
                float add = wishSpeed - along;
                v.x += dir.x * add;
                v.z += dir.z * add;
            }
            if (v.y < 0f) v.y = 0f;
            _rb.velocity = v;
            LogStepThrottled($"跨步成功：+{k * scale:0.##}（k={k}/{maxSteps}），feetY {feet.y:0.##}→{lifted.y:0.##}（格顶吸附+推速{wishSpeed:0.#}），" +
                             $"feet={FmtVec(feet)}，dir={FmtVec(dir)}，vy={vy:0.##}");
            return true;
        }

        LogStepThrottled($"跨步失败：maxSteps={maxSteps}（maxStepHeight={maxStepHeight}，voxelScale={scale:0.###}），" +
                         $"feet={FmtVec(feet)}，dir={FmtVec(dir)}，vy={vy:0.##}，" +
                         $"探针(r={rProbe:0.##},h={probeH:0.##},footClear={clearance:0.##},dist={probeDist:0.##})，结果:{trace}");
        return false;
    }

    private void LogStepThrottled(string msg)
    {
        float now = Time.unscaledTime;
        if (now - _lastStepLogTime < 0.5f)
        {
            _stepLogSuppressed++;
            return;
        }
        string suffix = _stepLogSuppressed > 0 ? $"（同类日志抑制 {_stepLogSuppressed} 次）" : "";
        _stepLogSuppressed = 0;
        _lastStepLogTime = now;
        Debug.Log("[CameraController][Step] " + msg + suffix);
    }

    private static string FmtVec(Vector3 v) => $"({v.x:0.##},{v.y:0.##},{v.z:0.##})";

    /// <summary>
    /// 嵌入检测与恢复：
    ///   · 正常时记录当前物理体位置为安全位置；
    ///   · 真嵌入体素时优先回退到上一次安全位置（沿移动反方向退出），不再无条件向上抬——
    ///     否则贴墙/顶天花板时的微小穿透会被误判并直接把相机顶穿天花板/抬到高处；
    ///   · 仅当没有历史安全位置（出生/重建/世界变化）时才向上搜索脱困。
    /// </summary>
    private void PlaceBodyClearOfVoxels(VoxelWorld world, Vector3 stepDir)
    {
        if (_rb == null || _body == null) return;

        float radius = Mathf.Max(0.05f, colliderRadius);
        float height = CapsuleHeight();
        float scale = Mathf.Max(1e-4f, world.VoxelScale);
        // 容差探针：上下各内缩 clearance、侧向内缩 0.1，忽略贴地/贴顶/贴墙的微小接触穿透
        float clearance = Mathf.Max(0.25f, 0.3f * scale);
        float rProbe = Mathf.Max(0.05f, radius - 0.1f);
        float probeH = Mathf.Max(rProbe * 2f, height - 2f * clearance);

        Vector3 pos = _rb.position;
        if (!CapsuleOverlapsVoxels(world, pos + Vector3.up * clearance, rProbe, probeH))
        {
            _lastSafeBodyPos = pos;
            _hasSafeBodyPos = true;
            return;
        }

        // 真嵌入：先尝试沿当前移动方向跨台阶（楼梯/体素斜坡），跨不上去再回退安全位置
        if (enableGravity && maxStepHeight > 0f && stepDir.sqrMagnitude > 1e-6f &&
            TryStepUp(world, stepDir.normalized))
            return;

        // 仍无法跨过去（高墙/天花板/非重力飞行）：回退到上一安全位置（沿移动反方向退出）
        if (_hasSafeBodyPos &&
            !CapsuleOverlapsVoxels(world, _lastSafeBodyPos + Vector3.up * clearance, rProbe, probeH))
        {
            _rb.position = _lastSafeBodyPos;
            _body.transform.position = _lastSafeBodyPos;
            _rb.velocity = Vector3.zero;
            Physics.SyncTransforms();
            if (Time.unscaledTime - _lastLiftLogTime > 1f)
            {
                _lastLiftLogTime = Time.unscaledTime;
                float eyeY = _lastSafeBodyPos.y + Mathf.Max(0f, eyeHeight);
                Debug.Log($"[CameraController] 物理体嵌入且无法跨步，已回退到上一安全位置：" +
                          $"feet={FmtVec(pos)} -> {FmtVec(_lastSafeBodyPos)}，stepDir={FmtVec(stepDir)}，" +
                          $"gravity={enableGravity}，eyeY={eyeY:0.##}");
            }
            return;
        }

        // 无安全位置（出生/重建）：才做向上搜索脱困（上限 256 步，不会单帧卡死也不算改向）
        float step = Mathf.Max(0.25f, 0.5f * scale);
        int steps = 0;
        Vector3 p = pos;
        while (steps < 256 && CapsuleOverlapsVoxels(world, p + Vector3.up * clearance, rProbe, probeH))
        {
            p += Vector3.up * step;
            steps++;
        }
        if (steps == 0 || CapsuleOverlapsVoxels(world, p + Vector3.up * clearance, rProbe, probeH)) return;

        p += Vector3.up * (clearance + 0.01f);
        _rb.position = p;
        _body.transform.position = p;
        _rb.velocity = Vector3.zero;
        Physics.SyncTransforms();
        _lastSafeBodyPos = p;
        _hasSafeBodyPos = true;

        // 日志限流（1 秒一次）
        if (Time.unscaledTime - _lastLiftLogTime > 1f)
        {
            _lastLiftLogTime = Time.unscaledTime;
            Debug.Log($"[CameraController] 物理体初始嵌在体素中，已上移 {steps * step + clearance:0.#} 到安全位置" +
                      $"（eyeY={p.y + Mathf.Max(0f, eyeHeight):0.##}，周围碰撞体砖={_voxelColliderBrickCount}盒={_voxelColliderBoxCount}" +
                      $"，碰撞体中心=({_voxelColliderCenter.x:0.#},{_voxelColliderCenter.y:0.#},{_voxelColliderCenter.z:0.#})）");
        }
    }

    /// <summary>竖直胶囊（脚底在 feetWorld）是否与占据体素重叠：沿轴分多个球采样。</summary>
    private static bool CapsuleOverlapsVoxels(VoxelWorld world, Vector3 feetWorld, float radiusWorld, float heightWorld)
    {
        float r = Mathf.Max(0.05f, radiusWorld);
        float h = Mathf.Max(heightWorld, r * 2f);
        float y0 = r;
        float y1 = h - r;
        int n = Mathf.Max(2, Mathf.CeilToInt((y1 - y0) / Mathf.Max(0.25f, r)) + 1);
        for (int i = 0; i < n; i++)
        {
            float t = (float)i / (n - 1);
            Vector3 c = feetWorld + Vector3.up * Mathf.Lerp(y0, y1, t);
            if (SphereOverlapsVoxels(world, c, r)) return true;
        }
        return false;
    }

    /// <summary>球体（世界坐标）是否与任意占据体素重叠（体素格 AABB 最近点距离 &lt; 半径）。</summary>
    private static bool SphereOverlapsVoxels(VoxelWorld world, Vector3 bodyWorld, float radiusWorld)
    {
        Vector3 g = world.WorldToGrid(bodyWorld);
        float rg = radiusWorld / Mathf.Max(1e-6f, world.VoxelScale);
        int x0 = Mathf.FloorToInt(g.x - rg), x1 = Mathf.FloorToInt(g.x + rg);
        int y0 = Mathf.FloorToInt(g.y - rg), y1 = Mathf.FloorToInt(g.y + rg);
        int z0 = Mathf.FloorToInt(g.z - rg), z1 = Mathf.FloorToInt(g.z + rg);
        float r2 = rg * rg;

        for (int z = z0; z <= z1; z++)
        {
            for (int y = y0; y <= y1; y++)
            {
                for (int x = x0; x <= x1; x++)
                {
                    if (!world.IsOccupiedGrid(x, y, z)) continue;
                    float cx = Mathf.Clamp(g.x, x, x + 1f);
                    float cy = Mathf.Clamp(g.y, y, y + 1f);
                    float cz = Mathf.Clamp(g.z, z, z + 1f);
                    float dx = g.x - cx, dy = g.y - cy, dz = g.z - cz;
                    if (dx * dx + dy * dy + dz * dz < r2) return true;
                }
            }
        }
        return false;
    }

    /// <summary>把一块 8³ 砖的 occ 掩码拆成尽量少的贪心盒（x→y→z 扩展），坐标相对砖原点、单位=体素格。</summary>
    private static void DecomposeBrick(uint[] occ, byte[] grid, List<BoxData> boxes)
    {
        // 展开 512 位到可清除的 0/1 网格（下标与 bit 布局一致：(z<<6)|(y<<3)|x）
        for (int w = 0; w < VoxelWorld.BrickOccU32; w++)
        {
            uint bits = occ[w];
            int baseIdx = w * 32;
            for (int b = 0; b < 32; b++)
                grid[baseIdx + b] = (byte)((bits >> b) & 1u);
        }

        for (int z = 0; z < 8; z++)
        {
            for (int y = 0; y < 8; y++)
            {
                for (int x = 0; x < 8; x++)
                {
                    if (grid[(z << 6) | (y << 3) | x] == 0) continue;

                    // 沿 X 扩展
                    int x1 = x;
                    while (x1 + 1 < 8 && grid[(z << 6) | (y << 3) | (x1 + 1)] != 0) x1++;

                    // 沿 Y 扩展（整段 x..x1 都已占据）
                    int y1 = y;
                    while (y1 + 1 < 8 && RowFilled(grid, x, x1, y1 + 1, z)) y1++;

                    // 沿 Z 扩展（整块 x..x1 × y..y1 都已占据）
                    int z1 = z;
                    while (z1 + 1 < 8 && SliceFilled(grid, x, x1, y, y1, z1 + 1)) z1++;

                    // 清除已覆盖体素
                    for (int zz = z; zz <= z1; zz++)
                        for (int yy = y; yy <= y1; yy++)
                            for (int xx = x; xx <= x1; xx++)
                                grid[(zz << 6) | (yy << 3) | xx] = 0;

                    boxes.Add(new BoxData
                    {
                        center = new Vector3((x + x1 + 1) * 0.5f, (y + y1 + 1) * 0.5f, (z + z1 + 1) * 0.5f),
                        size   = new Vector3(x1 - x + 1, y1 - y + 1, z1 - z + 1),
                    });
                }
            }
        }
    }

    private static bool RowFilled(byte[] grid, int x0, int x1, int y, int z)
    {
        int rowBase = (z << 6) | (y << 3);
        for (int x = x0; x <= x1; x++)
            if (grid[rowBase | x] == 0) return false;
        return true;
    }

    private static bool SliceFilled(byte[] grid, int x0, int x1, int y0, int y1, int z)
    {
        for (int y = y0; y <= y1; y++)
            if (!RowFilled(grid, x0, x1, y, z)) return false;
        return true;
    }

    private static void AddBox(Transform parent, string name, Vector3 center, Vector3 size)
    {
        var go = new GameObject(name);
        go.transform.SetParent(parent, false);
        go.transform.position = center;
        var box = go.AddComponent<BoxCollider>();
        box.center = Vector3.zero;
        box.size = size;
    }
}
