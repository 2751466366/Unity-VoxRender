using System.Collections.Generic;
using System.Diagnostics;
using UnityEngine;

/// <summary>
/// 岛砖掩码：grid 空间砖坐标 + 岛在该砖内的 512-bit 占据位（与 VoxelWorld.Brick.occ 同布局）。
/// 供 VoxPathTracer.RequestDetachIsland 与碰撞体生成使用。
/// </summary>
public struct IslandBrickMask
{
    public int bx, by, bz;
    public uint[] occ;
}

/// <summary>一个失稳岛的分析结果（尚未提交到 VoxelWorld / 插件）。</summary>
public sealed class IslandResult
{
    /// <summary>岛的体素（scene-space 整数坐标，供自发光簿记 / 相机碰撞体脏砖刷新）。</summary>
    public readonly List<Vector3Int> voxels = new List<Vector3Int>();
    /// <summary>岛按砖分组的占据掩码（隔离的几何形状）。</summary>
    public readonly List<IslandBrickMask> bricks = new List<IslandBrickMask>();
    /// <summary>岛在 grid 空间的整数包围盒（含）。</summary>
    public Vector3Int gridMin;
    public Vector3Int gridMax;
}

/// <summary>
/// 连通性分析：从被删体素的 6 邻居出发做洪水搜索，找到与接地种子（gy &lt;= groundLevelGridY）
/// 断开的连通分量（失稳岛）。
///
/// 算法：迭代式 DFS（显式栈），邻居出栈顺序 **向下优先**（y-1 → ±x/±z → y+1）：
///   - 有支撑的结构（绝大多数）：从切割点沿向下路径几步~几十步就碰到地面层，
///     不用把整个连通域扩散完（BFS 需要扩散到半径=高度，容易超预算）；
///   - 无支撑的岛：DFS 自然会遍历完整个分量（正好需要枚举岛体素）。
///
/// 分帧：<see cref="AnalysisSession"/> 可跨多帧推进（每帧给一个毫秒预算），
/// 避免大切割的连通性分析在单帧里长时间阻塞；<see cref="Analyze"/> 是同步包装（一次跑完）。
///
/// 约定：
///   - 邻接 = 6 邻接（面相邻）；对角/棱不算支撑。
///   - 接地种子 = 仍占据且 grid y &lt;= groundLevelGridY 的体素（默认 0 = 初始活跃体素最低层）。
///   - 预算保护：单个连通分量最多访问 maxVisitedVoxels 个体素；总处理耗时（不含跨帧等待）
///     最多 maxMilliseconds；超预算的分量按「有支撑」保守处理，但不阻断其他分量。
///   - 被删体素必须在调用前已从 VoxelWorld 清掉（VoxelWorld.RemoveAlongRay 已做）。
/// </summary>
public static class ConnectivityAnalyzer
{
    private const int DirCount = 6;

    // 邻居访问顺序（索引 0 = 向下）；DFS 入栈时倒序遍历（5→0），让向下的邻居最后入栈、最先弹出
    private static readonly int[] DX = { 0, 1, -1, 0, 0, 0 };
    private static readonly int[] DY = { -1, 0, 0, 0, 0, 1 };
    private static readonly int[] DZ = { 0, 0, 0, 1, -1, 0 };

    /// <summary>
    /// 同步分析（一次跑完，全部分量遍历完才返回）。
    /// 需要分帧摊销时改用 <see cref="AnalysisSession"/>。
    /// </summary>
    public static List<IslandResult> Analyze(VoxelWorld world,
                                             IReadOnlyList<Vector3Int> deletedSceneVoxels,
                                             int groundLevelGridY = 0,
                                             int maxVisitedVoxels = 2000000,
                                             int maxMilliseconds = 500)
    {
        var session = new AnalysisSession(world, deletedSceneVoxels, groundLevelGridY, maxVisitedVoxels, maxMilliseconds);
        session.Step(double.MaxValue);
        return session.Results;
    }

    /// <summary>
    /// 可分帧推进的连通性分析会话：构造时快照被删体素的 frontier 种子；
    /// 之后每帧调 <see cref="Step"/> 推进一小段（毫秒预算），返回 true 表示分析完成，
    /// 结果在 <see cref="Results"/> 里。
    /// </summary>
    public sealed class AnalysisSession
    {
        private readonly VoxelWorld world;
        private readonly int groundLevelGridY;
        private readonly int budgetVoxels;
        private readonly int maxProcessedMs;
        private readonly int rmx, rmy, rmz;

        private readonly Dictionary<ulong, uint[]> visited = new Dictionary<ulong, uint[]>(1024);
        private readonly List<ulong> stack = new List<ulong>(4096);
        private readonly List<ulong> comp = new List<ulong>(4096);
        private readonly List<ulong> seeds;

        private int seedIndex;
        private bool inComponent;
        private bool reachedGround;
        private bool compBudgetHit;
        private bool finished;
        private bool warnedCompBudget;
        private bool warnedTimeBudget;
        private long processedMs;      // 纯处理耗时（跨帧累加，不含帧间等待）
        private int sliceCounter;
        private readonly List<IslandResult> results = new List<IslandResult>();

        /// <summary>已完成的分析结果（Step 返回 true 后有效）。</summary>
        public List<IslandResult> Results => results;

        /// <summary>是否已经分析完成。</summary>
        public bool Finished => finished;

        public AnalysisSession(VoxelWorld world,
                               IReadOnlyList<Vector3Int> deletedSceneVoxels,
                               int groundLevelGridY = 0,
                               int maxVisitedVoxels = 2000000,
                               int maxMilliseconds = 500)
        {
            this.world = world;
            this.groundLevelGridY = groundLevelGridY;
            this.budgetVoxels = Mathf.Max(1, maxVisitedVoxels);
            this.maxProcessedMs = Mathf.Max(1, maxMilliseconds);

            seeds = new List<ulong>(2048);
            if (world == null || deletedSceneVoxels == null || deletedSceneVoxels.Count == 0)
            {
                finished = true;
                return;
            }

            rmx = world.RootMin.x; rmy = world.RootMin.y; rmz = world.RootMin.z;

            // 收集 frontier 种子：被删体素的 6 邻居中仍占据的格
            for (int i = 0; i < deletedSceneVoxels.Count; i++)
            {
                Vector3Int d = deletedSceneVoxels[i];
                int gx = d.x - rmx, gy = d.y - rmy, gz = d.z - rmz;
                for (int k = 0; k < DirCount; k++)
                {
                    int nx = gx + DX[k], ny = gy + DY[k], nz = gz + DZ[k];
                    if (nx < 0 || ny < 0 || nz < 0) continue;
                    if (world.IsOccupiedGrid(nx, ny, nz))
                        seeds.Add(VoxelWorld.PackKey3(nx, ny, nz));
                }
            }
        }

        /// <summary>
        /// 推进分析至多约 budgetMs 毫秒（处理耗时）。返回 true 表示已全部完成。
        /// </summary>
        public bool Step(double budgetMs)
        {
            if (finished) return true;
            if (world == null || seeds == null) { finished = true; return true; }

            var sw = Stopwatch.StartNew();

            while (true)
            {
                if (processedMs > maxProcessedMs)
                {
                    if (!warnedTimeBudget)
                    {
                        warnedTimeBudget = true;
                        UnityEngine.Debug.LogWarning($"[Connectivity] 分析总耗时超过预算 {maxProcessedMs}ms → 剩余种子不再分析（保守按有支撑处理）");
                    }
                    finished = true;
                    return true;
                }

                // ---- 没有正在处理的分量：取下一个未访问种子 ----
                if (!inComponent)
                {
                    bool found = false;
                    while (seedIndex < seeds.Count)
                    {
                        ulong s = seeds[seedIndex++];
                        if (IsVisited(visited, s)) continue;

                        int sx = VoxelWorld.KeyAxisX(s);
                        int sy = VoxelWorld.KeyAxisY(s);
                        int sz = VoxelWorld.KeyAxisZ(s);
                        stack.Clear();
                        comp.Clear();
                        if (!TryMarkAndPush(world, visited, stack, sx, sy, sz)) continue;

                        inComponent = true;
                        reachedGround = false;
                        compBudgetHit = false;
                        found = true;
                        break;
                    }
                    if (!found)
                    {
                        finished = true;
                        processedMs += sw.ElapsedMilliseconds;
                        return true;
                    }
                }

                // ---- 处理当前分量的一个时间片 ----
                bool yielded = false;
                bool compDone = false;
                while (stack.Count > 0)
                {
                    if ((++sliceCounter & 0x3FF) == 0)
                    {
                        if (comp.Count > budgetVoxels) { compBudgetHit = true; compDone = true; stack.Clear(); break; }
                        if (sw.Elapsed.TotalMilliseconds >= budgetMs) { yielded = true; break; }
                    }

                    int top = stack.Count - 1;
                    ulong pk = stack[top];
                    stack.RemoveAt(top);
                    int x = VoxelWorld.KeyAxisX(pk);
                    int y = VoxelWorld.KeyAxisY(pk);
                    int z = VoxelWorld.KeyAxisZ(pk);
                    comp.Add(pk);

                    // 接地种子 → 该分量有支撑，立即结束（向下优先保证很快碰到地面层）
                    if (y <= groundLevelGridY) { reachedGround = true; compDone = true; stack.Clear(); break; }

                    int bx = x >> 3, by = y >> 3, bz = z >> 3;
                    int lx = x & 7, ly = y & 7, lz = z & 7;
                    visited.TryGetValue(VoxelWorld.PackKey3(bx, by, bz), out uint[] curVis);
                    world.TryGetBrickAt(bx, by, bz, out VoxelWorld.Brick curBrick);

                    // 倒序入栈：向下(0)最后入栈 → 最先弹出；同砖内邻居走快路径，跨砖边界才查字典
                    for (int k = DirCount - 1; k >= 0; k--)
                    {
                        int nx = x + DX[k], ny = y + DY[k], nz = z + DZ[k];
                        int nlx = lx + DX[k], nly = ly + DY[k], nlz = lz + DZ[k];
                        if ((uint)nlx < 8u && (uint)nly < 8u && (uint)nlz < 8u)
                        {
                            if (curBrick == null || curVis == null) continue;
                            int bit = (nlz << 6) | (nly << 3) | nlx;
                            int word = bit >> 5;
                            uint mask = 1u << (bit & 31);
                            if ((curBrick.occ[word] & mask) == 0u) continue;
                            if ((curVis[word] & mask) != 0u) continue;
                            curVis[word] |= mask;
                            stack.Add(VoxelWorld.PackKey3(nx, ny, nz));
                        }
                        else
                        {
                            TryMarkAndPush(world, visited, stack, nx, ny, nz);
                        }
                    }
                }

                if (yielded)
                {
                    processedMs += sw.ElapsedMilliseconds;
                    return false;   // 保留现场，下一帧继续
                }

                if (compDone || stack.Count == 0)
                {
                    if (!compBudgetHit && !reachedGround)
                    {
                        results.Add(BuildIsland(comp, rmx, rmy, rmz));
                    }
                    else if (compBudgetHit && !warnedCompBudget)
                    {
                        warnedCompBudget = true;
                        UnityEngine.Debug.LogWarning($"[Connectivity] 单个连通分量超出预算（体素>{budgetVoxels}）→ 该分量保守按有支撑处理（不产生岛）");
                    }
                    inComponent = false;
                    processedMs += sw.ElapsedMilliseconds;
                    if (sw.Elapsed.TotalMilliseconds >= budgetMs && seedIndex < seeds.Count)
                        return false;
                }
            }
        }
    }

    private static bool IsVisited(Dictionary<ulong, uint[]> visited, ulong packed)
    {
        int x = VoxelWorld.KeyAxisX(packed);
        int y = VoxelWorld.KeyAxisY(packed);
        int z = VoxelWorld.KeyAxisZ(packed);
        ulong bk = VoxelWorld.PackKey3(x >> 3, y >> 3, z >> 3);
        if (!visited.TryGetValue(bk, out uint[] vis)) return false;
        int bit = ((z & 7) << 6) | ((y & 7) << 3) | (x & 7);
        return (vis[bit >> 5] & (1u << (bit & 31))) != 0u;
    }

    /// <summary>目标格占据且未访问 → 标 visited 并入栈；返回是否入栈。</summary>
    private static bool TryMarkAndPush(VoxelWorld world,
                                       Dictionary<ulong, uint[]> visited,
                                       List<ulong> stack,
                                       int x, int y, int z)
    {
        if (x < 0 || y < 0 || z < 0) return false;
        int bx = x >> 3, by = y >> 3, bz = z >> 3;
        if (!world.TryGetBrickAt(bx, by, bz, out VoxelWorld.Brick brick)) return false;

        int bit = ((z & 7) << 6) | ((y & 7) << 3) | (x & 7);
        int word = bit >> 5;
        uint mask = 1u << (bit & 31);
        if ((brick.occ[word] & mask) == 0u) return false;

        ulong bk = VoxelWorld.PackKey3(bx, by, bz);
        if (!visited.TryGetValue(bk, out uint[] vis))
        {
            vis = new uint[VoxelWorld.BrickOccU32];
            visited.Add(bk, vis);
        }
        if ((vis[word] & mask) != 0u) return false;
        vis[word] |= mask;
        stack.Add(VoxelWorld.PackKey3(x, y, z));
        return true;
    }

    private static IslandResult BuildIsland(List<ulong> comp, int rmx, int rmy, int rmz)
    {
        var island = new IslandResult();
        int minX = int.MaxValue, minY = int.MaxValue, minZ = int.MaxValue;
        int maxX = int.MinValue, maxY = int.MinValue, maxZ = int.MinValue;

        var brickMap = new Dictionary<ulong, uint[]>(comp.Count / 64 + 4);
        var brickOrder = new List<ulong>(comp.Count / 64 + 4);

        for (int i = 0; i < comp.Count; i++)
        {
            int x = VoxelWorld.KeyAxisX(comp[i]);
            int y = VoxelWorld.KeyAxisY(comp[i]);
            int z = VoxelWorld.KeyAxisZ(comp[i]);

            island.voxels.Add(new Vector3Int(x + rmx, y + rmy, z + rmz));

            if (x < minX) minX = x; if (x > maxX) maxX = x;
            if (y < minY) minY = y; if (y > maxY) maxY = y;
            if (z < minZ) minZ = z; if (z > maxZ) maxZ = z;

            ulong bk = VoxelWorld.PackKey3(x >> 3, y >> 3, z >> 3);
            if (!brickMap.TryGetValue(bk, out uint[] occ))
            {
                occ = new uint[VoxelWorld.BrickOccU32];
                brickMap.Add(bk, occ);
                brickOrder.Add(bk);
            }
            int bit = ((z & 7) << 6) | ((y & 7) << 3) | (x & 7);
            occ[bit >> 5] |= 1u << (bit & 31);
        }

        island.gridMin = new Vector3Int(minX, minY, minZ);
        island.gridMax = new Vector3Int(maxX, maxY, maxZ);

        for (int i = 0; i < brickOrder.Count; i++)
        {
            ulong bk = brickOrder[i];
            island.bricks.Add(new IslandBrickMask
            {
                bx = VoxelWorld.KeyAxisX(bk),
                by = VoxelWorld.KeyAxisY(bk),
                bz = VoxelWorld.KeyAxisZ(bk),
                occ = brickMap[bk],
            });
        }
        return island;
    }
}
