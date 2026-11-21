// ============================================================================
//  VoxSceneBricker.cpp — 体素场景 CPU 砖化实现
//
//  砖化规则（阶段 1–4）：
//    - 跳过 materialIndex < 0 的墓碑
//    - brickKey = PackKey3(gx>>3, gy>>3, gz>>3)，格内 bit = ((gz&7)<<6)|((gy&7)<<3)|(gx&7)
//    - popcount(occ)==512 → SOLID；材质不唯一 → 转 per-cell
//    - 排序键 (chunkKey, brickKey) → 每 chunk 的砖连续
//    - AABB 端点即整数砖原点与 +8，Min>Max 直接判失败（退化 AABB 会 DEVICE_HUNG）
//    - 砖数上限 VOXRT_MAX_BRICKS
//
//  ⚠ 本文件编译进 VoxVkPlugin.dll，是 BUILD_SCENE 阶段的砖化实现；
//    它的输出布局必须与 VoxRTPluginAPI.h 的 BrickRecord 严格一致。
// ============================================================================

#include "VoxSceneBricker.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <utility>

// 与 SVOTypes.cs 的 VoxelElement 逐字段镜像（16B）
struct VoxVoxelElementCpu
{
    int32_t x, y, z;
    int32_t matIndex;   // < 0 = 墓碑
};
static_assert(sizeof(VoxVoxelElementCpu) == 16, "VoxelElement 必须是 16 字节");

// 与 RTVoxelDelta.edits 的 int4 镜像（16B）
struct VoxVoxelEditCpu
{
    int32_t x, y, z;
    int32_t matIndex;   // < 0 = 删除
};
static_assert(sizeof(VoxVoxelEditCpu) == 16, "VoxelEdit 必须是 16 字节");

// 砖坐标打包：3 × 21 bit（支持 ±1M 砖 = ±8M 体素，远超当前场景量级）
static const uint64_t kAxisMask = 0x1FFFFFull;

uint64_t VoxPackKey3(int32_t x, int32_t y, int32_t z)
{
    return ((uint64_t)(uint32_t)x & kAxisMask)
         | (((uint64_t)(uint32_t)y & kAxisMask) << 21)
         | (((uint64_t)(uint32_t)z & kAxisMask) << 42);
}

int32_t VoxKeyAxisX(uint64_t k) { return (int32_t)(k & kAxisMask); }
int32_t VoxKeyAxisY(uint64_t k) { return (int32_t)((k >> 21) & kAxisMask); }
int32_t VoxKeyAxisZ(uint64_t k) { return (int32_t)((k >> 42) & kAxisMask); }

static inline uint64_t BrickKeyToChunkKey(uint64_t k)
{
    return VoxPackKey3(VoxKeyAxisX(k) >> 3, VoxKeyAxisY(k) >> 3, VoxKeyAxisZ(k) >> 3);
}

uint32_t VoxPopCount32(uint32_t v)
{
    v = v - ((v >> 1) & 0x55555555u);
    v = (v & 0x33333333u) + ((v >> 2) & 0x33333333u);
    return (((v + (v >> 4)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24;
}

// per-cell 材质表的编辑余量（块数）：uniform 砖在运行期被刷成多材质时惰性分配
static const uint32_t kHeadroomBricks = 2048;

namespace {

struct BrickBuild
{
    uint32_t occ[VOXRT_BRICK_OCC_U32];
    uint32_t firstMat = 0;
    uint32_t mixed    = 0;
    std::vector<uint32_t> cells;   // 仅 mixed 时分配（512 项）
};

void SetErr(char* err, size_t errCap, const char* fmt, ...)
{
    if (!err || errCap == 0) return;
    va_list args;
    va_start(args, fmt);
    vsnprintf(err, errCap, fmt, args);
    err[errCap - 1] = '\0';
    va_end(args);
}

} // namespace

void VoxSceneCpu::Clear()
{
    rootMin[0] = rootMin[1] = rootMin[2] = 0;
    bricks.clear();      bricks.shrink_to_fit();
    cells.clear();       cells.shrink_to_fit();
    chunks.clear();      chunks.shrink_to_fit();
    aabbs.clear();       aabbs.shrink_to_fit();
    chunkTable.clear();  chunkTable.shrink_to_fit();
    solidBrickCount   = 0;
    perCellBrickCount = 0;
    headroomCellBase  = 0;
    headroomUsed      = 0;
    brickIndex.clear();  brickIndex.rehash(0);
}

// ============================================================================
//  BUILD_SCENE
// ============================================================================
bool VoxSceneBricker_Build(const RTSceneDesc* desc, VoxSceneCpu& out,
                           char* err, size_t errCap)
{
    out.Clear();

    if (!desc || !desc->voxels || desc->voxelCount <= 0)
    {
        SetErr(err, errCap, "BUILD_SCENE 参数非法");
        return false;
    }

    const VoxVoxelElementCpu* voxels = (const VoxVoxelElementCpu*)desc->voxels;
    const int voxelCount = desc->voxelCount;

    // ---------- 阶段 1：求 rootMin（与 SVOBuilder.Build 的活跃体素最小角同源）----------
    int32_t mnx = 0, mny = 0, mnz = 0;
    int32_t mxx = 0, mxy = 0, mxz = 0;
    int     activeCount = 0;
    for (int i = 0; i < voxelCount; ++i)
    {
        const VoxVoxelElementCpu& v = voxels[i];
        if (v.matIndex < 0) continue;
        if (activeCount == 0)
        {
            mnx = mxx = v.x; mny = mxy = v.y; mnz = mxz = v.z;
        }
        else
        {
            mnx = (std::min)(mnx, v.x); mxx = (std::max)(mxx, v.x);
            mny = (std::min)(mny, v.y); mxy = (std::max)(mxy, v.y);
            mnz = (std::min)(mnz, v.z); mxz = (std::max)(mxz, v.z);
        }
        ++activeCount;
    }
    if (activeCount == 0)
    {
        SetErr(err, errCap, "BUILD_SCENE 失败：无活跃体素");
        return false;
    }
    out.rootMin[0] = mnx; out.rootMin[1] = mny; out.rootMin[2] = mnz;

    // ---------- 阶段 2：按砖聚合占据掩码与材质 ----------
    std::unordered_map<uint64_t, BrickBuild> buildMap;
    buildMap.reserve((size_t)(activeCount / 96) + 16);

    for (int i = 0; i < voxelCount; ++i)
    {
        const VoxVoxelElementCpu& v = voxels[i];
        if (v.matIndex < 0) continue;

        // 相对 rootMin 后必为非负 → 砖坐标与格内偏移都可用移位/掩码
        const int32_t gx = v.x - mnx;
        const int32_t gy = v.y - mny;
        const int32_t gz = v.z - mnz;

        const uint64_t key = VoxPackKey3(gx >> 3, gy >> 3, gz >> 3);
        auto it = buildMap.find(key);
        if (it == buildMap.end())
        {
            BrickBuild bb;
            memset(bb.occ, 0, sizeof(bb.occ));
            bb.firstMat = (uint32_t)v.matIndex;
            bb.mixed    = 0;
            it = buildMap.emplace(key, std::move(bb)).first;
        }

        BrickBuild& bb = it->second;
        const uint32_t bit = (uint32_t)(((gz & 7) << 6) | ((gy & 7) << 3) | (gx & 7));
        bb.occ[bit >> 5] |= (1u << (bit & 31u));

        const uint32_t mat = (uint32_t)v.matIndex;
        if (!bb.mixed)
        {
            if (bb.firstMat != mat)
            {
                // 材质不唯一 → 转 per-cell（先用首材质铺满，再逐格覆盖）
                bb.mixed = 1;
                bb.cells.assign((size_t)VOXRT_BRICK_CELLS, bb.firstMat);
                bb.cells[bit] = mat;
            }
        }
        else
        {
            bb.cells[bit] = mat;
        }
    }

    const size_t brickCount = buildMap.size();
    if (brickCount == 0 || brickCount > (size_t)VOXRT_MAX_BRICKS)
    {
        SetErr(err, errCap, "BUILD_SCENE 失败：砖数 %zu 超出上限 %d",
               brickCount, VOXRT_MAX_BRICKS);
        return false;
    }

    // ---------- 阶段 3：按 (chunkKey, brickKey) 排序 → 每 chunk 砖连续 ----------
    std::vector<std::pair<uint64_t, uint64_t>> order;   // (chunkKey, brickKey)
    order.reserve(brickCount);
    for (const auto& kv : buildMap)
        order.emplace_back(BrickKeyToChunkKey(kv.first), kv.first);
    std::sort(order.begin(), order.end());

    out.bricks.resize(brickCount);
    out.brickIndex.clear();
    out.brickIndex.reserve(brickCount);

    out.chunks.reserve(brickCount / 64 + 1);
    out.cells.reserve(brickCount * 8);   // 非均匀砖通常占比很低

    uint32_t solidCount   = 0;
    uint32_t perCellCount = 0;
    uint64_t curChunkKey  = ~(uint64_t)0;

    for (size_t i = 0; i < order.size(); ++i)
    {
        const uint64_t brickKey = order[i].second;
        const uint64_t chunkKey = order[i].first;
        BrickBuild& bb = buildMap[brickKey];

        if (chunkKey != curChunkKey)
        {
            curChunkKey = chunkKey;
            VoxChunkCpu c{ (uint32_t)i, 0u };
            out.chunks.push_back(c);
        }
        out.chunks.back().brickCount += 1u;

        VoxBrickCpu& rec = out.bricks[i];
        memset(&rec, 0, sizeof(rec));
        memcpy(rec.occ, bb.occ, sizeof(rec.occ));
        rec.ox      = VoxKeyAxisX(brickKey) * VOXRT_BRICK_SIZE;
        rec.oy      = VoxKeyAxisY(brickKey) * VOXRT_BRICK_SIZE;
        rec.oz      = VoxKeyAxisZ(brickKey) * VOXRT_BRICK_SIZE;
        rec.flags   = 0u;
        rec.meta    = bb.mixed ? VOXRT_META_PER_CELL : bb.firstMat;
        rec.cellBase = 0xFFFFFFFFu;

        uint32_t occBits = 0;
        for (int w = 0; w < VOXRT_BRICK_OCC_U32; ++w) occBits += VoxPopCount32(bb.occ[w]);
        if (occBits == (uint32_t)VOXRT_BRICK_CELLS)
        {
            rec.flags |= VOXRT_BRICK_FLAG_SOLID;
            ++solidCount;
        }

        if (bb.mixed)
        {
            rec.cellBase = (uint32_t)out.cells.size();
            out.cells.insert(out.cells.end(), bb.cells.begin(), bb.cells.end());
            ++perCellCount;
        }
        else
        {
            rec.flags |= VOXRT_BRICK_FLAG_UNIFORM;
        }

        out.brickIndex.emplace(brickKey, (uint32_t)i);
    }

    out.solidBrickCount   = (int)solidCount;
    out.perCellBrickCount = (int)perCellCount;

    // 编辑余量：末尾预留 kHeadroomBricks 块 per-cell 空间
    out.headroomCellBase = (uint32_t)out.cells.size();
    out.headroomUsed     = 0u;
    out.cells.resize(out.cells.size() + (size_t)kHeadroomBricks * VOXRT_BRICK_CELLS, 0u);

    // 砖化中间态到此为止
    buildMap.clear();
    buildMap.rehash(0);

    // ---------- 阶段 4：AABB 与 chunkTable ----------
    out.aabbs.resize(brickCount * 6u);

    // 上传前自检：AABB 必须满足 Min<=Max（砖坐标溢出/错位会让方向反转，
    // 硬件 BVH 遇到退化 AABB 会进入未定义状态，表现为首帧 TraceRays 就 DEVICE_HUNG）。
    size_t aabbBad = 0;
    for (size_t i = 0; i < brickCount; ++i)
    {
        const VoxBrickCpu& r = out.bricks[i];
        float* a = &out.aabbs[i * 6];
        a[0] = (float)r.ox;
        a[1] = (float)r.oy;
        a[2] = (float)r.oz;
        a[3] = (float)(r.ox + VOXRT_BRICK_SIZE);
        a[4] = (float)(r.oy + VOXRT_BRICK_SIZE);
        a[5] = (float)(r.oz + VOXRT_BRICK_SIZE);

        if (a[0] > a[3] || a[1] > a[4] || a[2] > a[5])
            ++aabbBad;
    }
    if (aabbBad > 0)
    {
        SetErr(err, errCap,
               "BLAS AABB 自检失败：%zu / %zu 个砖的 Min>Max（坐标溢出或砖坐标错乱）",
               aabbBad, brickCount);
        return false;
    }

    out.chunkTable.resize(out.chunks.size() * 2u);
    for (size_t i = 0; i < out.chunks.size(); ++i)
    {
        out.chunkTable[i * 2 + 0] = out.chunks[i].brickBase;
        out.chunkTable[i * 2 + 1] = out.chunks[i].brickCount;
    }

    return true;
}

// ============================================================================
//  UPDATE_VOXELS
// ============================================================================
bool VoxSceneBricker_ApplyEdits(VoxSceneCpu& scene, const void* edits, int editCount,
                                VoxEditResult& out, char* err, size_t errCap)
{
    out.Clear();

    if (!edits || editCount <= 0)
    {
        SetErr(err, errCap, "UPDATE_VOXELS 参数非法");
        return false;
    }
    if (scene.bricks.empty())
    {
        SetErr(err, errCap, "UPDATE_VOXELS 时场景未构建");
        return false;
    }

    const VoxVoxelEditCpu* e = (const VoxVoxelEditCpu*)edits;
    out.changedBricks.reserve((size_t)editCount);
    out.cellWrites.reserve((size_t)editCount);

    for (int i = 0; i < editCount; ++i)
    {
        const VoxVoxelEditCpu& ed = e[i];
        const int32_t gx = ed.x - scene.rootMin[0];
        const int32_t gy = ed.y - scene.rootMin[1];
        const int32_t gz = ed.z - scene.rootMin[2];
        if (gx < 0 || gy < 0 || gz < 0) { ++out.skippedMissing; continue; }

        const uint64_t key = VoxPackKey3(gx >> 3, gy >> 3, gz >> 3);
        auto it = scene.brickIndex.find(key);
        if (it == scene.brickIndex.end())
        {
            // 砖表里没有的砖：只能在下次 BUILD_SCENE 生效（编辑零重建的取舍）
            if (ed.matIndex >= 0) ++out.skippedMissing;
            continue;
        }

        const uint32_t brickIdx = it->second;
        VoxBrickCpu& rec = scene.bricks[brickIdx];
        const uint32_t bit  = (uint32_t)(((gz & 7) << 6) | ((gy & 7) << 3) | (gx & 7));
        const uint32_t word = bit >> 5;
        const uint32_t mask = 1u << (bit & 31u);

        if (ed.matIndex < 0)
        {
            rec.occ[word] &= ~mask;
        }
        else
        {
            const uint32_t mat = (uint32_t)ed.matIndex;
            bool canStore = true;

            if ((rec.flags & VOXRT_BRICK_FLAG_UNIFORM) != 0u)
            {
                if (rec.meta != mat)
                {
                    // uniform → per-cell：从编辑余量池惰性分配一块 512 项表
                    if (scene.headroomUsed >= kHeadroomBricks)
                    {
                        canStore = false;   // 余量耗尽：本格不写入，保持 CPU/GPU 镜像一致
                    }
                    else
                    {
                        const uint32_t cellBase = scene.headroomCellBase +
                                                  scene.headroomUsed * VOXRT_BRICK_CELLS;
                        ++scene.headroomUsed;

                        for (uint32_t c = 0; c < (uint32_t)VOXRT_BRICK_CELLS; ++c)
                            out.cellWrites.push_back({ cellBase + c, rec.meta });
                        out.cellWrites.push_back({ cellBase + bit, mat });

                        rec.cellBase = cellBase;
                        rec.meta     = VOXRT_META_PER_CELL;
                        rec.flags   &= ~VOXRT_BRICK_FLAG_UNIFORM;
                    }
                }
            }
            else
            {
                out.cellWrites.push_back({ rec.cellBase + bit, mat });
            }

            if (!canStore)
            {
                ++out.skippedHeadroom;
                continue;
            }
            rec.occ[word] |= mask;
        }

        // SOLID 标志重算（512 格全满才保留快速路径）
        uint32_t occBits = 0;
        for (int w = 0; w < VOXRT_BRICK_OCC_U32; ++w) occBits += VoxPopCount32(rec.occ[w]);
        if (occBits == (uint32_t)VOXRT_BRICK_CELLS) rec.flags |= VOXRT_BRICK_FLAG_SOLID;
        else                                        rec.flags &= ~VOXRT_BRICK_FLAG_SOLID;

        if (out.changedBricks.empty() || out.changedBricks.back() != brickIdx)
            out.changedBricks.push_back(brickIdx);
    }

    return true;
}
