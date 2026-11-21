// ============================================================================
//  VoxSceneBricker.h — 体素场景 CPU 砖化（与图形 API 无关的纯 CPU 逻辑）
//
//  为什么单独成一个共享源码目录：
//    BrickRecord[] 的布局必须与 HLSL 声明逐字节一致，把砖化单独抽出来才能让
//    “布局只在一处定义”成为**结构性保证**，而不是靠人工同步。
//    VoxVkPlugin.vcxproj 直接编译这份 .cpp（不做静态库，避免 ABI/CRT 差异）。
//
//  本模块**不包含任何图形 API 类型**：输入是 RTSceneDesc 的 CPU 镜像，
//  输出是纯字节数组（bricks / cells / aabbs / chunkTable），由各后端自行上传。
// ============================================================================

#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "VoxRTPluginAPI.h"

// ---------------------------------------------------------------------------
//  与 HLSL BrickRecord / ChunkTable 逐字节一致的 CPU 记录
// ---------------------------------------------------------------------------

// 96B：occ[16]=64B + (cellBase,meta,flags)=12B + (ox,oy,oz)=12B + _pad=8B
struct VoxBrickCpu
{
    uint32_t occ[VOXRT_BRICK_OCC_U32]; // +0   占据掩码: bit = (z<<6)|(y<<3)|x
    uint32_t cellBase;                 // +64  g_VoxelCells 基址（0xFFFFFFFF = 无）
    uint32_t meta;                     // +68  单材质索引 / VOXRT_META_PER_CELL
    uint32_t flags;                    // +72  SOLID / UNIFORM
    int32_t  ox, oy, oz;               // +76  砖在 grid 空间的整数原点
    uint32_t _pad0, _pad1;             // +88  补齐到 96B
};
static_assert(sizeof(VoxBrickCpu) == VOXRT_BRICK_RECORD_BYTES,
              "VoxBrickCpu 必须与 VOXRT_BRICK_RECORD_BYTES 一致");

// uint2：x = brickBase, y = brickCount
struct VoxChunkCpu
{
    uint32_t brickBase;
    uint32_t brickCount;
};

// ---------------------------------------------------------------------------
//  砖化结果（一次 BUILD_SCENE 的完整 CPU 产出）
// ---------------------------------------------------------------------------
struct VoxSceneCpu
{
    int32_t                  rootMin[3] = { 0, 0, 0 };
    std::vector<VoxBrickCpu> bricks;      // 已按 (chunkKey, brickKey) 排序
    std::vector<uint32_t>    cells;       // 只含非均匀砖的 512 项 + 尾部编辑余量
    std::vector<VoxChunkCpu> chunks;      // 每 chunk 的砖区间
    std::vector<float>       aabbs;       // 每砖 6 float（min xyz, max xyz）
    std::vector<uint32_t>    chunkTable;  // 每 chunk 2 个 uint（与 chunks 同内容）
    int                      solidBrickCount   = 0;
    int                      perCellBrickCount = 0;

    // 编辑余量：cells 尾部预留 kHeadroomBricks 块 per-cell 空间，
    // 运行期把 uniform 砖刷成多材质时惰性分配，避免重建 BLAS。
    uint32_t headroomCellBase = 0;   // = 真实数据长度（首个余量块的下标）
    uint32_t headroomUsed     = 0;   // 已用余量块数

    // brickKey → 全局砖索引（编辑通路定位用）
    std::unordered_map<uint64_t, uint32_t> brickIndex;

    void Clear();
};

// ---------------------------------------------------------------------------
//  BUILD_SCENE：阶段 1–4（rootMin → 砖聚合 → 排序 → AABB / chunkTable）
//
//  desc 为 RTSceneDesc 的原样指针（voxels 是 VoxelElement[16B] 的 pin 内存）。
//  返回 false 时 err 写入失败原因（同时会进 RT_GetLastMessage）。
// ---------------------------------------------------------------------------
bool VoxSceneBricker_Build(const RTSceneDesc* desc, VoxSceneCpu& out,
                           char* err, size_t errCap);

// ---------------------------------------------------------------------------
//  UPDATE_VOXELS：算出增量（编辑零重建）
//
//  edits 为 int4 { x, y, z, matIndex } 数组（场景空间绝对坐标，matIndex < 0 = 删除）。
//  只在 out 里返回受影响砖与 per-cell 写入位置，GPU 上传由各后端自行录制。
// ---------------------------------------------------------------------------
struct VoxCellWrite
{
    uint32_t cellIndex;   // g_VoxelCells 的 dword 下标
    uint32_t value;       // 新材质索引
};

struct VoxEditResult
{
    std::vector<uint32_t>    changedBricks;   // 需要重传的砖索引（已去重无效项）
    std::vector<VoxCellWrite> cellWrites;
    int                      skippedMissing  = 0;  // 砖表里没有该砖（重启 BUILD_SCENE 才生效）
    int                      skippedHeadroom = 0;  // 余量耗尽
    void Clear() { changedBricks.clear(); cellWrites.clear(); skippedMissing = 0; skippedHeadroom = 0; }
};

bool VoxSceneBricker_ApplyEdits(VoxSceneCpu& scene, const void* edits, int editCount,
                               VoxEditResult& out, char* err, size_t errCap);

// ---------------------------------------------------------------------------
//  内部工具（导出给后端做一致性校验 / 调试）
// ---------------------------------------------------------------------------
uint64_t VoxPackKey3(int32_t x, int32_t y, int32_t z);
int32_t  VoxKeyAxisX(uint64_t k);
int32_t  VoxKeyAxisY(uint64_t k);
int32_t  VoxKeyAxisZ(uint64_t k);
uint32_t VoxPopCount32(uint32_t v);
