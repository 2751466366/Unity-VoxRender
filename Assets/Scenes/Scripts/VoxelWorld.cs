using System;
using System.Collections.Generic;
using UnityEngine;

/// <summary>
/// 运行时稀疏体素世界（C# 侧静态网格的权威数据）。
///
/// 方案见 docs/体素破坏与物理掉落_实施方案.md §3：
///   - 整数体素坐标只用于**初始静态网格**（与插件 VoxSceneBricker 的砖化/位布局严格一致）
///   - 砖 8³：bit = ((gz&7)<<6)|((gy&7)<<3)|(gx&7)，砖 key = PackKey3(gx>>3, gy>>3, gz>>3)（3×21bit）
///   - rootMin = 活跃体素最小角（跳过 materialIndex &lt; 0 墓碑），与插件 BUILD_SCENE 推导规则一致
///   - 运行期脱离的岛 / 刚体 / 相机为连续浮点世界坐标，不受整数格约束
///   - v1 破坏只清砖 occ 位；不改变 rootMin，不写材质表
/// </summary>
public sealed class VoxelWorld
{
    public const int BrickSize   = 8;
    public const int BrickCells  = BrickSize * BrickSize * BrickSize; // 512
    public const int BrickOccU32 = BrickCells / 32;                  // 16

    /// <summary>当前生效的运行时体素世界（未构建或已清理时为 null）。</summary>
    public static VoxelWorld Active { get; private set; }

    /// <summary>砖：occ / meta / uniform / cells 语义与插件 BrickRecord 一致。</summary>
    public sealed class Brick
    {
        public readonly uint[] occ = new uint[BrickOccU32]; // 与 GPU BrickRecord 同布局
        public uint meta;                                   // uniform 时的单材质索引
        public bool uniform = true;                         // true = 单材质；false = 查调色板
        public byte[] cellPalette;                          // 多材质砖：每格调色板下标（512B，取代 2KB 的 uint[512]）
        public uint[] palette;                              // 多材质砖：唯一材质表（≤256 项）
        public uint[] cellsFull;                            // 罕见：单砖 >256 种材质时退化回完整 uint[512]
        public bool isStatic = true;                        // false = 已脱离到动态岛
        public int islandId;                                // 0 = 静态；>0 = 所属岛

        /// <summary>求砖内第 bit 格的材质索引（bit 为 0..511 位置序号）。</summary>
        public int GetCellMaterial(int bit)
        {
            if (uniform) return (int)meta;
            if (cellsFull != null) return (int)cellsFull[bit];
            return (int)palette[cellPalette[bit]];
        }

        /// <summary>写入多材质砖第 bit 格的材质（自动维护调色板；>256 种时退化）。</summary>
        public void SetMixedCell(int bit, uint mat)
        {
            if (cellsFull != null) { cellsFull[bit] = mat; return; }

            uint[] pal = palette;
            for (int i = 0; i < pal.Length; i++)
            {
                if (pal[i] == mat) { cellPalette[bit] = (byte)i; return; }
            }

            if (pal.Length < 256)
            {
                int idx = pal.Length;
                Array.Resize(ref palette, idx + 1);
                palette[idx] = mat;
                cellPalette[bit] = (byte)idx;
                return;
            }

            // 极端情况：超过 256 种唯一材质 → 退化回完整 uint[512]
            var full = new uint[BrickCells];
            for (int i = 0; i < BrickCells; i++) full[i] = palette[cellPalette[i]];
            cellsFull = full;
            palette = null;
            cellPalette = null;
            cellsFull[bit] = mat;
        }
    }

    readonly Dictionary<ulong, Brick> bricks;

    /// <summary>初始静态网格原点（scene-space，与插件 BUILD_SCENE 推导的 rootMin 一致；运行期不变）。</summary>
    public Vector3Int RootMin { get; private set; }
    /// <summary>初始活跃体素包围盒最小角（scene-space，含）。</summary>
    public Vector3Int ActiveMin { get; private set; }
    /// <summary>初始活跃体素包围盒最大角（scene-space，含）。</summary>
    public Vector3Int ActiveMax { get; private set; }
    /// <summary>体素世界缩放（与 shader g_Params2.x 同源）。</summary>
    public float VoxelScale { get; private set; } = 1f;
    public int ActiveVoxelCount { get; private set; }
    public int BrickCount => bricks.Count;

    VoxelWorld(int capacity)
    {
        bricks = new Dictionary<ulong, Brick>(capacity);
    }

    // ============================================================
    //  构建 / 生命周期
    // ============================================================

    /// <summary>
    /// 从初始体素数据构建运行时体素世界（跳过 materialIndex &lt; 0 的墓碑）。
    /// 结果同时写入 <see cref="Active"/>；无活跃体素时 Active 置空并返回 null。
    /// 语义与插件 VoxSceneBricker_Build 阶段 1-2 保持一致。
    /// </summary>
    public static VoxelWorld Build(IReadOnlyList<VoxelElement> voxels, float voxelScale = 1f)
    {
        if (voxels == null || voxels.Count == 0)
        {
            Active = null;
            return null;
        }

        var sw = System.Diagnostics.Stopwatch.StartNew();

        // ---- 阶段 1：rootMin（活跃体素最小角）+ 活跃包围盒（与插件同规则）----
        int mnx = 0, mny = 0, mnz = 0;
        int boxMinX = int.MaxValue, boxMinY = int.MaxValue, boxMinZ = int.MaxValue;
        int boxMaxX = int.MinValue, boxMaxY = int.MinValue, boxMaxZ = int.MinValue;
        bool any = false;
        int activeCount = 0;

        for (int i = 0; i < voxels.Count; i++)
        {
            var v = voxels[i];
            if (v.materialIndex < 0) continue;    // 墓碑
            Vector3Int c = v.worldPos;
            if (!any)
            {
                mnx = c.x; mny = c.y; mnz = c.z;
                any = true;
            }
            else
            {
                if (c.x < mnx) mnx = c.x;
                if (c.y < mny) mny = c.y;
                if (c.z < mnz) mnz = c.z;
            }
            if (c.x < boxMinX) boxMinX = c.x;
            if (c.y < boxMinY) boxMinY = c.y;
            if (c.z < boxMinZ) boxMinZ = c.z;
            if (c.x > boxMaxX) boxMaxX = c.x;
            if (c.y > boxMaxY) boxMaxY = c.y;
            if (c.z > boxMaxZ) boxMaxZ = c.z;
            activeCount++;
        }

        if (!any || activeCount == 0)
        {
            Active = null;
            return null;
        }

        int estBricks = Mathf.Max(16, activeCount / 128 + 16);
        var w = new VoxelWorld(estBricks)
        {
            RootMin         = new Vector3Int(mnx, mny, mnz),
            VoxelScale      = (voxelScale > 0f) ? voxelScale : 1f,
            ActiveMin       = new Vector3Int(boxMinX, boxMinY, boxMinZ),
            ActiveMax       = new Vector3Int(boxMaxX, boxMaxY, boxMaxZ),
            ActiveVoxelCount = activeCount,
        };

        // ---- 阶段 2：按砖聚合 occ 与材质 ----
        for (int i = 0; i < voxels.Count; i++)
        {
            var v = voxels[i];
            if (v.materialIndex < 0) continue;

            // 相对 rootMin 后必为非负 → 砖坐标与格内偏移都可用移位/掩码
            int gx = v.worldPos.x - mnx;
            int gy = v.worldPos.y - mny;
            int gz = v.worldPos.z - mnz;

            ulong key = PackKey3(gx >> 3, gy >> 3, gz >> 3);
            if (!w.bricks.TryGetValue(key, out Brick b))
            {
                b = new Brick { meta = (uint)v.materialIndex, uniform = true };
                w.bricks.Add(key, b);
            }

            uint bit = (uint)(((gz & 7) << 6) | ((gy & 7) << 3) | (gx & 7));
            b.occ[bit >> 5] |= 1u << (int)(bit & 31u);

            uint mat = (uint)v.materialIndex;
            if (b.uniform)
            {
                if (b.meta != mat)
                {
                    // 材质不唯一 → 转逐格调色板（先按首材质铺满，再逐格覆盖）
                    b.uniform = false;
                    b.palette = new uint[] { b.meta };
                    b.cellPalette = new byte[BrickCells]; // 默认 0 = 首材质
                    b.SetMixedCell((int)bit, mat);
                }
            }
            else
            {
                b.SetMixedCell((int)bit, mat);
            }
        }

        Active = w;
        Debug.Log($"[VoxelWorld] Build 完成：活跃体素={activeCount}，砖={w.bricks.Count}，" +
                  $"rootMin=({mnx},{mny},{mnz})，" +
                  $"bounds=({boxMinX},{boxMinY},{boxMinZ})..({boxMaxX},{boxMaxY},{boxMaxZ})，" +
                  $"voxelScale={w.VoxelScale}，耗时={sw.ElapsedMilliseconds} ms");
        return w;
    }

    /// <summary>丢弃当前活跃世界（场景重建前调用）。</summary>
    public static void ClearActive()
    {
        Active = null;
    }

    // ============================================================
    //  坐标 / key 工具（与插件 VoxSceneBricker 一致）
    // ============================================================

    public static ulong PackKey3(int x, int y, int z)
    {
        return ((ulong)(uint)x & 0x1FFFFFUL)
             | (((ulong)(uint)y & 0x1FFFFFUL) << 21)
             | (((ulong)(uint)z & 0x1FFFFFUL) << 42);
    }

    public static int KeyAxisX(ulong k) => (int)(k & 0x1FFFFFUL);
    public static int KeyAxisY(ulong k) => (int)((k >> 21) & 0x1FFFFFUL);
    public static int KeyAxisZ(ulong k) => (int)((k >> 42) & 0x1FFFFFUL);

    /// <summary>scene-space 整数体素坐标 → grid 整数坐标（= scenePos - rootMin）。</summary>
    public Vector3Int SceneToGrid(Vector3Int scenePos) =>
        new Vector3Int(scenePos.x - RootMin.x, scenePos.y - RootMin.y, scenePos.z - RootMin.z);

    /// <summary>grid 整数坐标 → scene-space 整数体素坐标（= grid + rootMin）。</summary>
    public Vector3Int GridToScene(int gx, int gy, int gz) =>
        new Vector3Int(gx + RootMin.x, gy + RootMin.y, gz + RootMin.z);

    /// <summary>grid 浮点坐标 → 世界坐标（与 shader g_ToGrid / g_Params2.x 一致：world = grid * scale + rootMin）。</summary>
    public Vector3 GridToWorld(Vector3 grid) => grid * VoxelScale + (Vector3)RootMin;

    /// <summary>世界坐标 → grid 浮点坐标（grid = (world - rootMin) / scale）。</summary>
    public Vector3 WorldToGrid(Vector3 world) => (world - (Vector3)RootMin) / VoxelScale;

    /// <summary>初始活跃体素包围盒的世界空间最小角。</summary>
    public Vector3 WorldMin => GridToWorld((Vector3)(ActiveMin - RootMin));

    /// <summary>初始活跃体素包围盒的世界空间最大角（体素占据 [min, min+1)）。</summary>
    public Vector3 WorldMax => GridToWorld((Vector3)(ActiveMax - RootMin + Vector3Int.one));

    // ============================================================
    //  查询
    // ============================================================

    /// <summary>查找 scenePos 所在砖；localBit 为该格在砖内的 0..511 位序号。砖不存在返回 false（不判占据）。</summary>
    public bool TryGetBrick(Vector3Int scenePos, out Brick brick, out int localBit)
    {
        int gx = scenePos.x - RootMin.x;
        int gy = scenePos.y - RootMin.y;
        int gz = scenePos.z - RootMin.z;
        return TryGetBrickGrid(gx, gy, gz, out brick, out localBit);
    }

    /// <summary>按 grid 整数坐标查找砖（供连通性分析内部使用，省去 rootMin 减法）。</summary>
    public bool TryGetBrickGrid(int gx, int gy, int gz, out Brick brick, out int localBit)
    {
        brick = null;
        localBit = 0;
        if (!bricks.TryGetValue(PackKey3(gx >> 3, gy >> 3, gz >> 3), out brick)) return false;
        localBit = ((gz & 7) << 6) | ((gy & 7) << 3) | (gx & 7);
        return true;
    }

    /// <summary>按 grid 空间砖坐标（gx>>3, gy>>3, gz>>3）直接查砖（供碰撞体流式生成等按砖遍历使用）。</summary>
    public bool TryGetBrickAt(int bx, int by, int bz, out Brick brick)
    {
        return bricks.TryGetValue(PackKey3(bx, by, bz), out brick);
    }

    /// <summary>按 grid 整数坐标查占据（O(1)）。</summary>
    public bool IsOccupiedGrid(int gx, int gy, int gz)
    {
        if (!bricks.TryGetValue(PackKey3(gx >> 3, gy >> 3, gz >> 3), out Brick b)) return false;
        int bit = ((gz & 7) << 6) | ((gy & 7) << 3) | (gx & 7);
        return (b.occ[bit >> 5] & (1u << (bit & 31))) != 0u;
    }

    /// <summary>scene-space 整数体素坐标查占据（O(1)）。</summary>
    public bool IsOccupied(Vector3Int scenePos)
    {
        return IsOccupiedGrid(scenePos.x - RootMin.x, scenePos.y - RootMin.y, scenePos.z - RootMin.z);
    }

    /// <summary>查询体素材质索引；空格或砖不存在返回 -1。</summary>
    public int GetMaterial(Vector3Int scenePos)
    {
        int gx = scenePos.x - RootMin.x;
        int gy = scenePos.y - RootMin.y;
        int gz = scenePos.z - RootMin.z;
        if (!bricks.TryGetValue(PackKey3(gx >> 3, gy >> 3, gz >> 3), out Brick b)) return -1;
        int bit = ((gz & 7) << 6) | ((gy & 7) << 3) | (gx & 7);
        if ((b.occ[bit >> 5] & (1u << (bit & 31))) == 0u) return -1;
        return b.GetCellMaterial(bit);
    }

    // ============================================================
    //  编辑（v1 仅删除）
    // ============================================================

    /// <summary>删除单个体素；返回是否原本占据。</summary>
    public bool RemoveVoxel(Vector3Int scenePos)
    {
        return RemoveSingle(scenePos, null);
    }

    /// <summary>
    /// 删除以 center 为球心、radius 为半径（体素格）内的所有占据体素。
    /// radius &lt;= 0 只删 center 单格。返回实际被删体素的 scene-space 坐标列表
    /// （调用方据此发 VoxPathTracer.NotifyVoxelRemoved 与连通性分析）。
    /// 只清 occ 位，不删砖记录（与插件静态砖表保持一致）。
    /// </summary>
    public List<Vector3Int> RemoveBrush(Vector3Int center, int radius)
    {
        var removed = new List<Vector3Int>();
        if (radius <= 0)
        {
            RemoveSingle(center, removed);
            return removed;
        }

        long r2 = (long)radius * radius;
        for (int dy = -radius; dy <= radius; dy++)
        {
            for (int dz = -radius; dz <= radius; dz++)
            {
                for (int dx = -radius; dx <= radius; dx++)
                {
                    if ((long)dx * dx + (long)dy * dy + (long)dz * dz > r2) continue;
                    RemoveSingle(new Vector3Int(center.x + dx, center.y + dy, center.z + dz), removed);
                }
            }
        }
        return removed;
    }

    bool RemoveSingle(Vector3Int scenePos, List<Vector3Int> removed)
    {
        int gx = scenePos.x - RootMin.x;
        int gy = scenePos.y - RootMin.y;
        int gz = scenePos.z - RootMin.z;
        if (!bricks.TryGetValue(PackKey3(gx >> 3, gy >> 3, gz >> 3), out Brick b)) return false;

        int bit = ((gz & 7) << 6) | ((gy & 7) << 3) | (gx & 7);
        uint mask = 1u << (bit & 31);
        if ((b.occ[bit >> 5] & mask) == 0u) return false;

        b.occ[bit >> 5] &= ~mask;
        removed?.Add(scenePos);
        return true;
    }

    // ============================================================
    //  拾取：CPU 体素 DDA（世界空间射线 → grid 空间整数格步进）
    // ============================================================

    /// <summary>
    /// 沿射线把路径上碰到的所有占据体素删除（DDA 逐格删穿，命中后不停止继续走到包围盒边界）。
    /// worldRo / worldRd / maxDist 为世界空间单位；removed 收集被删体素的 scene-space 坐标（不重复）。
    /// radius 为切缝粗细（体素格）：&lt;= 0 只删路径单格（1 格宽）；&gt;= 1 时沿路径每 radius 步
    /// 清一个 (2·radius+1)³ 立方体（= 2·radius+1 格宽）。
    /// 返回实际删除数量。只清 occ 位、不删砖记录（与插件静态砖表保持一致，AS 不重建）。
    /// </summary>
    public int RemoveAlongRay(Vector3 worldRo, Vector3 worldRd, float maxDist, List<Vector3Int> removed, int radius = 0)
    {
        if (bricks.Count == 0 || maxDist <= 0f) return 0;

        float len = worldRd.magnitude;
        if (len < 1e-8f) return 0;
        Vector3 rd = worldRd / len;

        Vector3 ro = WorldToGrid(worldRo);
        float maxGridDist = (VoxelScale > 0f) ? maxDist / VoxelScale : maxDist;

        // 活跃包围盒（grid 空间整数格边界）
        Vector3 gMin = (Vector3)(ActiveMin - RootMin);
        Vector3 gMax = (Vector3)(ActiveMax - RootMin + Vector3Int.one);
        int minCX = (int)gMin.x, minCY = (int)gMin.y, minCZ = (int)gMin.z;
        int maxCX = (int)gMax.x, maxCY = (int)gMax.y, maxCZ = (int)gMax.z;

        // slab：射线与包围盒求交（t 为 grid 距离）
        float tEnter = 0f;
        float tExit = maxGridDist;
        for (int axis = 0; axis < 3; axis++)
        {
            float o = ro[axis];
            float d = rd[axis];
            if (Mathf.Abs(d) < 1e-8f)
            {
                if (o < gMin[axis] || o > gMax[axis]) return 0;
                continue;
            }
            float inv = 1f / d;
            float t1 = (gMin[axis] - o) * inv;
            float t2 = (gMax[axis] - o) * inv;
            if (t1 > t2) { float tmp = t1; t1 = t2; t2 = tmp; }
            if (t1 > tEnter) tEnter = t1;
            if (t2 < tExit) tExit = t2;
            if (tEnter > tExit) return 0;
        }
        if (tExit < 0f) return 0;
        if (tEnter < 0f) tEnter = 0f;

        // 进入点（沿方向推 1e-4 格，避免恰好落在格边界平面时起步格偏到前一格）
        Vector3 p = ro + rd * (tEnter + 1e-4f);
        int cx = Mathf.FloorToInt(p.x);
        int cy = Mathf.FloorToInt(p.y);
        int cz = Mathf.FloorToInt(p.z);

        int sx = rd.x > 1e-8f ? 1 : (rd.x < -1e-8f ? -1 : 0);
        int sy = rd.y > 1e-8f ? 1 : (rd.y < -1e-8f ? -1 : 0);
        int sz = rd.z > 1e-8f ? 1 : (rd.z < -1e-8f ? -1 : 0);

        float tDeltaX = (sx != 0) ? Mathf.Abs(1f / rd.x) : float.PositiveInfinity;
        float tDeltaY = (sy != 0) ? Mathf.Abs(1f / rd.y) : float.PositiveInfinity;
        float tDeltaZ = (sz != 0) ? Mathf.Abs(1f / rd.z) : float.PositiveInfinity;

        float tMaxX = NextBoundaryT(ro.x, rd.x, cx, sx);
        float tMaxY = NextBoundaryT(ro.y, rd.y, cy, sy);
        float tMaxZ = NextBoundaryT(ro.z, rd.z, cz, sz);

        int removedCount = 0;
        ulong cachedKey = ulong.MaxValue;
        Brick cachedBrick = null;

        // 粗细：radius <= 0 只删路径单格；radius > 0 沿路径每 radius 步清一个 (2·radius+1)³ 立方体
        int spacing = Mathf.Max(1, radius);
        int untilBrush = 0;

        for (int step = 0; step < 16384; step++)
        {
            if (cx < minCX || cx >= maxCX || cy < minCY || cy >= maxCY || cz < minCZ || cz >= maxCZ)
                break; // 走出活跃包围盒

            if (radius <= 0)
            {
                // 只有跨砖边界的格才查字典（连续格复用同一块砖）
                ulong key = PackKey3(cx >> 3, cy >> 3, cz >> 3);
                if (key != cachedKey)
                {
                    cachedKey = key;
                    bricks.TryGetValue(key, out cachedBrick);
                }

                if (cachedBrick != null)
                {
                    int bit = ((cz & 7) << 6) | ((cy & 7) << 3) | (cx & 7);
                    uint mask = 1u << (bit & 31);
                    if ((cachedBrick.occ[bit >> 5] & mask) != 0u)
                    {
                        cachedBrick.occ[bit >> 5] &= ~mask;
                        removed?.Add(GridToScene(cx, cy, cz));
                        removedCount++;
                    }
                }
            }
            else if (untilBrush == 0)
            {
                removedCount += ClearBoxAround(cx, cy, cz, radius,
                    minCX, maxCX, minCY, maxCY, minCZ, maxCZ, removed);
                untilBrush = spacing;
            }

            // 沿最小 tMax 的轴前进一步
            if (tMaxX <= tMaxY && tMaxX <= tMaxZ)
            {
                if (tMaxX > tExit) break;
                cx += sx;
                tMaxX += tDeltaX;
            }
            else if (tMaxY <= tMaxZ)
            {
                if (tMaxY > tExit) break;
                cy += sy;
                tMaxY += tDeltaY;
            }
            else
            {
                if (tMaxZ > tExit) break;
                cz += sz;
                tMaxZ += tDeltaZ;
            }

            if (radius > 0 && untilBrush > 0) untilBrush--;
        }

        return removedCount;
    }

    /// <summary>清以 grid 坐标格为中心、L∞ 半径 radius 的立方体内所有占据体素（clamp 到活跃包围盒）。</summary>
    int ClearBoxAround(int gx, int gy, int gz, int radius,
                       int minCX, int maxCX, int minCY, int maxCY, int minCZ, int maxCZ,
                       List<Vector3Int> removed)
    {
        int x0 = Mathf.Max(minCX, gx - radius), x1 = Mathf.Min(maxCX - 1, gx + radius);
        int y0 = Mathf.Max(minCY, gy - radius), y1 = Mathf.Min(maxCY - 1, gy + radius);
        int z0 = Mathf.Max(minCZ, gz - radius), z1 = Mathf.Min(maxCZ - 1, gz + radius);

        int removedCount = 0;
        ulong cachedKey = ulong.MaxValue;
        Brick cachedBrick = null;

        for (int z = z0; z <= z1; z++)
        {
            for (int y = y0; y <= y1; y++)
            {
                for (int x = x0; x <= x1; x++)
                {
                    ulong key = PackKey3(x >> 3, y >> 3, z >> 3);
                    if (key != cachedKey)
                    {
                        cachedKey = key;
                        bricks.TryGetValue(key, out cachedBrick);
                    }
                    if (cachedBrick == null) continue;

                    int bit = ((z & 7) << 6) | ((y & 7) << 3) | (x & 7);
                    uint mask = 1u << (bit & 31);
                    if ((cachedBrick.occ[bit >> 5] & mask) != 0u)
                    {
                        cachedBrick.occ[bit >> 5] &= ~mask;
                        removed?.Add(GridToScene(x, y, z));
                        removedCount++;
                    }
                }
            }
        }
        return removedCount;
    }

    /// <summary>
    /// 射线拾取初始静态网格中第一个被命中的占据体素。
    /// worldRo / worldRd / maxDist 均为世界空间单位；返回命中体素、面法线、材质。
    /// </summary>
    public bool Raycast(Vector3 worldRo, Vector3 worldRd, float maxDist, out VoxelHit hit)
    {
        hit = default;
        if (bricks.Count == 0 || maxDist <= 0f) return false;

        float len = worldRd.magnitude;
        if (len < 1e-8f) return false;
        Vector3 rd = worldRd / len;

        Vector3 ro = WorldToGrid(worldRo);
        float maxGridDist = (VoxelScale > 0f) ? maxDist / VoxelScale : maxDist;

        // 活跃包围盒（grid 空间整数格边界）
        Vector3 gMin = (Vector3)(ActiveMin - RootMin);
        Vector3 gMax = (Vector3)(ActiveMax - RootMin + Vector3Int.one);
        int minCX = (int)gMin.x, minCY = (int)gMin.y, minCZ = (int)gMin.z;
        int maxCX = (int)gMax.x, maxCY = (int)gMax.y, maxCZ = (int)gMax.z;

        // slab：射线与包围盒求交（t 为 grid 距离）
        float tEnter = 0f;
        float tExit = maxGridDist;
        for (int axis = 0; axis < 3; axis++)
        {
            float o = ro[axis];
            float d = rd[axis];
            if (Mathf.Abs(d) < 1e-8f)
            {
                if (o < gMin[axis] || o > gMax[axis]) return false;
                continue;
            }
            float inv = 1f / d;
            float t1 = (gMin[axis] - o) * inv;
            float t2 = (gMax[axis] - o) * inv;
            if (t1 > t2) { float tmp = t1; t1 = t2; t2 = tmp; }
            if (t1 > tEnter) tEnter = t1;
            if (t2 < tExit) tExit = t2;
            if (tEnter > tExit) return false;
        }
        if (tExit < 0f) return false;
        if (tEnter < 0f) tEnter = 0f;

        // 进入点（沿方向推 1e-4 格，避免恰好落在格边界平面时起步格偏到前一格）
        Vector3 p = ro + rd * (tEnter + 1e-4f);
        int cx = Mathf.FloorToInt(p.x);
        int cy = Mathf.FloorToInt(p.y);
        int cz = Mathf.FloorToInt(p.z);

        int sx = rd.x > 1e-8f ? 1 : (rd.x < -1e-8f ? -1 : 0);
        int sy = rd.y > 1e-8f ? 1 : (rd.y < -1e-8f ? -1 : 0);
        int sz = rd.z > 1e-8f ? 1 : (rd.z < -1e-8f ? -1 : 0);

        float tDeltaX = (sx != 0) ? Mathf.Abs(1f / rd.x) : float.PositiveInfinity;
        float tDeltaY = (sy != 0) ? Mathf.Abs(1f / rd.y) : float.PositiveInfinity;
        float tDeltaZ = (sz != 0) ? Mathf.Abs(1f / rd.z) : float.PositiveInfinity;

        float tMaxX = NextBoundaryT(ro.x, rd.x, cx, sx);
        float tMaxY = NextBoundaryT(ro.y, rd.y, cy, sy);
        float tMaxZ = NextBoundaryT(ro.z, rd.z, cz, sz);

        int enterAxis = -1; // 0=X / 1=Y / 2=Z；-1 表示起点就在格内
        float tCur = tEnter;

        for (int step = 0; step < 8192; step++)
        {
            if (cx < minCX || cx >= maxCX || cy < minCY || cy >= maxCY || cz < minCZ || cz >= maxCZ)
                return false; // 走出活跃包围盒

            if (bricks.TryGetValue(PackKey3(cx >> 3, cy >> 3, cz >> 3), out Brick b))
            {
                int bit = ((cz & 7) << 6) | ((cy & 7) << 3) | (cx & 7);
                if ((b.occ[bit >> 5] & (1u << (bit & 31))) != 0u)
                {
                    hit.scenePos = GridToScene(cx, cy, cz);
                    hit.materialIndex = b.GetCellMaterial(bit);
                    if (enterAxis == 0)      hit.normal = new Vector3Int(-sx, 0, 0);
                    else if (enterAxis == 1) hit.normal = new Vector3Int(0, -sy, 0);
                    else if (enterAxis == 2) hit.normal = new Vector3Int(0, 0, -sz);
                    else                     hit.normal = DominantFaceNormal(rd); // 起点已在固体内部
                    return true;
                }
            }

            // 沿最小 tMax 的轴前进一步
            if (tMaxX <= tMaxY && tMaxX <= tMaxZ)
            {
                tCur = tMaxX;
                if (tCur > tExit) return false;
                cx += sx;
                enterAxis = 0;
                tMaxX += tDeltaX;
            }
            else if (tMaxY <= tMaxZ)
            {
                tCur = tMaxY;
                if (tCur > tExit) return false;
                cy += sy;
                enterAxis = 1;
                tMaxY += tDeltaY;
            }
            else
            {
                tCur = tMaxZ;
                if (tCur > tExit) return false;
                cz += sz;
                enterAxis = 2;
                tMaxZ += tDeltaZ;
            }
        }
        return false;
    }

    /// <summary>射线沿轴方向到当前格下一格边界的 t（与 ro/rd 同坐标系；step==0 返回 +inf）。</summary>
    static float NextBoundaryT(float o, float d, int cell, int step)
    {
        if (step == 0) return float.PositiveInfinity;
        float boundary = (step > 0) ? (cell + 1) : cell;
        return (boundary - o) / d;
    }

    /// <summary>起点位于固体内部时的兜底法线：取射线主轴的反方向。</summary>
    static Vector3Int DominantFaceNormal(Vector3 rd)
    {
        float ax = Mathf.Abs(rd.x), ay = Mathf.Abs(rd.y), az = Mathf.Abs(rd.z);
        if (ax >= ay && ax >= az) return new Vector3Int(rd.x > 0f ? -1 : 1, 0, 0);
        if (ay >= az)             return new Vector3Int(0, rd.y > 0f ? -1 : 1, 0);
        return new Vector3Int(0, 0, rd.z > 0f ? -1 : 1);
    }

    /// <summary>枚举全部砖（调试/统计/后续连通性分析使用）。</summary>
    public IEnumerable<KeyValuePair<ulong, Brick>> EnumerateBricks() => bricks;
}
