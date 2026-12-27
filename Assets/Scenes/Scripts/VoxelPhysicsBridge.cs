using System.Collections.Generic;
using UnityEngine;

/// <summary>
/// 体素 ↔ PhysX 物理桥（纯静态工具）：
///   - 贪心盒分解（岛碰撞体 / 局部静态碰撞体）
///   - 刚体位姿（世界）↔ 动态实例行变换（grid 空间 3×4）换算
/// </summary>
public static class VoxelPhysicsBridge
{
    /// <summary>贪心盒（grid 体素单位的中心与尺寸）。</summary>
    public struct BoxData
    {
        public Vector3 center;
        public Vector3 size;
    }

    private const int BrickCells = VoxelWorld.BrickCells;
    private const int BrickOccU32 = VoxelWorld.BrickOccU32;

    /// <summary>
    /// 砖内贪心盒分解（与 CameraController.DecomposeBrick 同一算法）：
    /// 输入 512-bit occ，输出 boxes 为砖局部 grid 坐标（0..8）。
    /// </summary>
    public static void GreedyDecomposeBrick(uint[] occ, byte[] gridScratch, List<BoxData> boxes)
    {
        // 展开 512 位到可清除的 0/1 网格（下标 = (z<<6)|(y<<3)|x）
        for (int w = 0; w < BrickOccU32; w++)
        {
            uint bits = occ[w];
            int baseIdx = w * 32;
            for (int b = 0; b < 32; b++)
                gridScratch[baseIdx + b] = (byte)((bits >> b) & 1u);
        }

        for (int z = 0; z < 8; z++)
        {
            for (int y = 0; y < 8; y++)
            {
                for (int x = 0; x < 8; x++)
                {
                    if (gridScratch[(z << 6) | (y << 3) | x] == 0) continue;

                    int x1 = x;
                    while (x1 + 1 < 8 && gridScratch[(z << 6) | (y << 3) | (x1 + 1)] != 0) x1++;

                    int y1 = y;
                    while (y1 + 1 < 8 && RowFilled(gridScratch, x, x1, y1 + 1, z)) y1++;

                    int z1 = z;
                    while (z1 + 1 < 8 && SliceFilled(gridScratch, x, x1, y, y1, z1 + 1)) z1++;

                    for (int zz = z; zz <= z1; zz++)
                        for (int yy = y; yy <= y1; yy++)
                            for (int xx = x; xx <= x1; xx++)
                                gridScratch[(zz << 6) | (yy << 3) | xx] = 0;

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

    private static int PopCount512(uint[] occ)
    {
        int bits = 0;
        for (int w = 0; w < BrickOccU32; w++)
        {
            uint v = occ[w];
            while (v != 0u) { v &= v - 1u; bits++; }
        }
        return bits;
    }

    /// <summary>砖 occ 的局部整数包围盒（格）；空砖返回 false。</summary>
    public static bool TryOccBounds(uint[] occ, out int minX, out int minY, out int minZ,
                                    out int maxX, out int maxY, out int maxZ)
    {
        minX = 8; minY = 8; minZ = 8;
        maxX = -1; maxY = -1; maxZ = -1;
        for (int w = 0; w < BrickOccU32; w++)
        {
            uint bits = occ[w];
            if (bits == 0u) continue;
            int baseIdx = w * 32;
            for (int b = 0; b < 32; b++)
            {
                if ((bits & (1u << b)) == 0u) continue;
                int bit = baseIdx + b;
                int x = bit & 7, y = (bit >> 3) & 7, z = (bit >> 6) & 7;
                if (x < minX) minX = x; if (x > maxX) maxX = x;
                if (y < minY) minY = y; if (y > maxY) maxY = y;
                if (z < minZ) minZ = z; if (z > maxZ) maxZ = z;
            }
        }
        return maxX >= 0;
    }

    /// <summary>
    /// 岛碰撞盒构建（grid 绝对坐标：中心/尺寸单位 = 体素格）：
    ///   1) 满砖（512 格全占据）在砖格点阵上做 3D 贪心合并（实心楼体 → 少数大盒）；
    ///      砖格数量过大时退化为「每满砖一盒」。
    ///   2) 非满砖用砖内贪心分解（GreedyDecomposeBrick）。
    ///   3) 总盒数超 maxBoxes：非满砖退化为单包围盒；仍超则保留（调用方日志提示）。
    /// </summary>
    public static List<BoxData> BuildIslandBoxes(IReadOnlyList<IslandBrickMask> bricks, int maxBoxes)
    {
        var result = new List<BoxData>(Mathf.Max(16, bricks.Count * 2));
        if (bricks == null || bricks.Count == 0) return result;

        var fullBricks = new List<IslandBrickMask>();
        var partialBricks = new List<IslandBrickMask>();

        int bxMin = int.MaxValue, byMin = int.MaxValue, bzMin = int.MaxValue;
        int bxMax = int.MinValue, byMax = int.MinValue, bzMax = int.MinValue;

        for (int i = 0; i < bricks.Count; i++)
        {
            IslandBrickMask b = bricks[i];
            if (PopCount512(b.occ) == BrickCells) fullBricks.Add(b);
            else partialBricks.Add(b);

            if (b.bx < bxMin) bxMin = b.bx; if (b.bx > bxMax) bxMax = b.bx;
            if (b.by < byMin) byMin = b.by; if (b.by > byMax) byMax = b.by;
            if (b.bz < bzMin) bzMin = b.bz; if (b.bz > bzMax) bzMax = b.bz;
        }

        // ---- 1) 满砖：砖格点阵贪心合并 ----
        if (fullBricks.Count > 0)
        {
            int nx = bxMax - bxMin + 1;
            int ny = byMax - byMin + 1;
            int nz = bzMax - bzMin + 1;
            long latticeCells = (long)nx * ny * nz;

            if (latticeCells <= 2000000L && fullBricks.Count > 1)
            {
                var lattice = new byte[latticeCells];
                for (int i = 0; i < fullBricks.Count; i++)
                {
                    IslandBrickMask b = fullBricks[i];
                    int ix = b.bx - bxMin, iy = b.by - byMin, iz = b.bz - bzMin;
                    lattice[(iz * ny + iy) * nx + ix] = 1;
                }
                GreedyBoxesLattice(lattice, nx, ny, nz, bxMin, byMin, bzMin, result);
            }
            else
            {
                // 退化：每满砖一个 8³ 盒
                for (int i = 0; i < fullBricks.Count; i++)
                {
                    IslandBrickMask b = fullBricks[i];
                    result.Add(new BoxData
                    {
                        center = new Vector3(b.bx * 8f + 4f, b.by * 8f + 4f, b.bz * 8f + 4f),
                        size = new Vector3(8f, 8f, 8f),
                    });
                }
            }
        }

        // ---- 2) 非满砖：砖内贪心分解 ----
        var gridScratch = new byte[BrickCells];
        var tmpBoxes = new List<BoxData>(16);
        for (int i = 0; i < partialBricks.Count; i++)
        {
            IslandBrickMask b = partialBricks[i];
            tmpBoxes.Clear();
            GreedyDecomposeBrick(b.occ, gridScratch, tmpBoxes);
            Vector3 origin = new Vector3(b.bx * 8f, b.by * 8f, b.bz * 8f);
            for (int k = 0; k < tmpBoxes.Count; k++)
            {
                result.Add(new BoxData
                {
                    center = tmpBoxes[k].center + origin,
                    size = tmpBoxes[k].size,
                });
            }
        }

        // ---- 3) 超预算降级：非满砖改单包围盒 ----
        if (maxBoxes > 0 && result.Count > maxBoxes)
        {
            result.Clear();
            // 满砖结果重算（简化：上一步的满砖结果重算代价低，直接按同样规则重来）
            if (fullBricks.Count > 0)
            {
                // 满砖仍按上面的结果（重新走一遍合并/退化）
                int nx = bxMax - bxMin + 1;
                int ny = byMax - byMin + 1;
                int nz = bzMax - bzMin + 1;
                long latticeCells = (long)nx * ny * nz;
                if (latticeCells <= 2000000L && fullBricks.Count > 1)
                {
                    var lattice = new byte[latticeCells];
                    for (int i = 0; i < fullBricks.Count; i++)
                    {
                        IslandBrickMask b = fullBricks[i];
                        lattice[((b.bz - bzMin) * ny + (b.by - byMin)) * nx + (b.bx - bxMin)] = 1;
                    }
                    GreedyBoxesLattice(lattice, nx, ny, nz, bxMin, byMin, bzMin, result);
                }
                else
                {
                    for (int i = 0; i < fullBricks.Count; i++)
                    {
                        IslandBrickMask b = fullBricks[i];
                        result.Add(new BoxData
                        {
                            center = new Vector3(b.bx * 8f + 4f, b.by * 8f + 4f, b.bz * 8f + 4f),
                            size = new Vector3(8f, 8f, 8f),
                        });
                    }
                }
            }
            for (int i = 0; i < partialBricks.Count; i++)
            {
                IslandBrickMask b = partialBricks[i];
                if (!TryOccBounds(b.occ, out int x0, out int y0, out int z0, out int x1, out int y1, out int z1))
                    continue;
                result.Add(new BoxData
                {
                    center = new Vector3(b.bx * 8f + (x0 + x1 + 1) * 0.5f,
                                         b.by * 8f + (y0 + y1 + 1) * 0.5f,
                                         b.bz * 8f + (z0 + z1 + 1) * 0.5f),
                    size = new Vector3(x1 - x0 + 1, y1 - y0 + 1, z1 - z0 + 1),
                });
            }
        }

        return result;
    }

    /// <summary>砖格点阵 3D 贪心合并：每格代表 8×8×8 体素盒；brick 原点 (bxMin,byMin,bzMin)。</summary>
    private static void GreedyBoxesLattice(byte[] lattice, int nx, int ny, int nz,
                                            int bxMin, int byMin, int bzMin, List<BoxData> boxes)
    {
        for (int z = 0; z < nz; z++)
        {
            for (int y = 0; y < ny; y++)
            {
                for (int x = 0; x < nx; x++)
                {
                    if (lattice[(z * ny + y) * nx + x] == 0) continue;

                    int x1 = x;
                    while (x1 + 1 < nx && lattice[(z * ny + y) * nx + (x1 + 1)] != 0) x1++;

                    int y1 = y;
                    while (y1 + 1 < ny && LatticeRowFilled(lattice, nx, ny, x, x1, y1 + 1, z)) y1++;

                    int z1 = z;
                    while (z1 + 1 < nz && LatticeSliceFilled(lattice, nx, ny, x, x1, y, y1, z1 + 1)) z1++;

                    for (int zz = z; zz <= z1; zz++)
                        for (int yy = y; yy <= y1; yy++)
                            for (int xx = x; xx <= x1; xx++)
                                lattice[(zz * ny + yy) * nx + xx] = 0;

                    // 砖格 → grid 坐标（每格 8 单位）：绝对砖区间 [B0..B1] 的盒中心 = (B0 + B1 + 1) * 4
                    int b0x = bxMin + x,  b1x = bxMin + x1;
                    int b0y = byMin + y,  b1y = byMin + y1;
                    int b0z = bzMin + z,  b1z = bzMin + z1;
                    boxes.Add(new BoxData
                    {
                        center = new Vector3((b0x + b1x + 1) * 4f,
                                             (b0y + b1y + 1) * 4f,
                                             (b0z + b1z + 1) * 4f),
                        size = new Vector3((x1 - x + 1) * 8f, (y1 - y + 1) * 8f, (z1 - z + 1) * 8f),
                    });
                }
            }
        }
    }

    private static bool LatticeRowFilled(byte[] lattice, int nx, int ny, int x0, int x1, int y, int z)
    {
        int rowBase = (z * ny + y) * nx;
        for (int x = x0; x <= x1; x++)
            if (lattice[rowBase + x] == 0) return false;
        return true;
    }

    private static bool LatticeSliceFilled(byte[] lattice, int nx, int ny, int x0, int x1, int y0, int y1, int z)
    {
        for (int y = y0; y <= y1; y++)
        {
            int rowBase = (z * ny + y) * nx;
            for (int x = x0; x <= x1; x++)
                if (lattice[rowBase + x] == 0) return false;
        }
        return true;
    }

    /// <summary>
    /// 刚体世界位姿 → grid 空间动态实例行变换（3×4 行主序，p' = R·p + t）。
    ///
    /// 推导：
    ///   岛在 grid 空间的原始体素坐标 p；岛参考点 L = originGrid（体素质心，grid 浮点）。
    ///   静止时 rb.position = gridToWorld(L)、rotation = identity。
    ///   刚体运动把静止世界点 gridToWorld(p) 映射为 R·(gridToWorld(p) - c0) + c_t；
    ///   换回 grid：g_t(p) = R·(p - L) + gridFromWorld(c_t)
    ///   即：旋转矩阵 R（3×3），平移 t_grid = gridFromWorld(c_t) - R·L。
    /// </summary>
    public static void WorldPoseToGridRows(Vector3 worldPos, Quaternion worldRot,
                                           Vector3 originGrid, Vector3 rootMinWorld, float voxelScale,
                                           out Vector4 row0, out Vector4 row1, out Vector4 row2)
    {
        float invScale = (voxelScale > 0f) ? (1f / voxelScale) : 1f;
        Vector3 cGrid = (worldPos - rootMinWorld) * invScale;

        Vector3 right = worldRot * Vector3.right;
        Vector3 up    = worldRot * Vector3.up;
        Vector3 fwd   = worldRot * Vector3.forward;

        // R 的行（列 = right/up/fwd）
        float r00 = right.x, r01 = up.x, r02 = fwd.x;
        float r10 = right.y, r11 = up.y, r12 = fwd.y;
        float r20 = right.z, r21 = up.z, r22 = fwd.z;

        // t = cGrid - R * L
        Vector3 rl = new Vector3(
            r00 * originGrid.x + r01 * originGrid.y + r02 * originGrid.z,
            r10 * originGrid.x + r11 * originGrid.y + r12 * originGrid.z,
            r20 * originGrid.x + r21 * originGrid.y + r22 * originGrid.z);
        Vector3 t = cGrid - rl;

        row0 = new Vector4(r00, r01, r02, t.x);
        row1 = new Vector4(r10, r11, r12, t.y);
        row2 = new Vector4(r20, r21, r22, t.z);
    }
}
