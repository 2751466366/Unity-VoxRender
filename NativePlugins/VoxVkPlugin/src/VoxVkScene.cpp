// ============================================================================
//  VoxVkScene.cpp — RT_EVENT_BUILD_SCENE / RT_EVENT_UPDATE_VOXELS
//
//  设计要点：
//    · 砖化完全走共享模块 VoxSceneBricker（NativePlugins/VoxRTCommon）
//      → BrickRecord[] 的布局与 HLSL 声明是结构性对齐的
//    · 每 chunk 一个 BLAS（AABB 几何），TLAS 每 chunk 一个 instance
//    · UPDATE_VOXELS 只改 bricks / cells 两个 buffer，**AS 完全不动**（编辑零重建）
//    · 命令录制在 Unity 当前的 command buffer 里，顺序与相邻 dispatch 严格保序
//
//  记录顺序（与计划 P2 的 9 步一致）：
//    vkDeviceWaitIdle → 销毁旧 AS/buffer → vkCmdCopyBuffer → barrier
//    → vkCmdBuildAccelerationStructuresKHR(BLAS) → barrier
//    → vkCmdBuildAccelerationStructuresKHR(TLAS) → barrier(→RAY_TRACING_SHADER)
// ============================================================================

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif

#include "VoxVkShared.h"
#include "VoxVkProbe.h"

#include <cstdio>
#include <cstring>

static VoxVkSceneGpu s_Scene;

// TLAS 专用 scratch。**不能**复用 BLAS 那块：BLAS 的 scratchData.deviceAddress 是录制时
// 就写进 command buffer 的，录完再销毁/重建那块内存 = 让 GPU 往已释放的地址写，
// 驱动会直接回 VK_ERROR_DEVICE_LOST。
static VkBufferObj s_TlasScratch;

// 隔离实验：VOXVK_SKIP_AS=1 时完全不下发两个 vkCmdBuildAccelerationStructuresKHR，
// 只保留缓冲上传与 AS 对象创建 —— 用来把“提交链路”和“加速结构构建”分开验证。
// VOXVK_SKIP_TLAS=1 只跳过 TLAS（BLAS 照建），用来在两者之间二分。
static const bool s_SkipAsBuild = VoxVk_EnvFlag("VOXVK_SKIP_AS");
static const bool s_SkipTlas    = VoxVk_EnvFlag("VOXVK_SKIP_TLAS");

VoxVkSceneGpu* VoxVk_Scene()     { return &s_Scene; }
bool           VoxVkScene_Ready() { return s_Scene.ready; }

// 释放顺序：AS → AS 存储缓冲 → 其余 buffer
void VoxVkScene_Release()
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready)
    {
        s_Scene = VoxVkSceneGpu{};
        return;
    }

    if (s_Scene.tlas) c->vkDestroyAccelerationStructureKHR(c->device, s_Scene.tlas, nullptr);
    s_Scene.tlas = VK_NULL_HANDLE;

    for (size_t i = 0; i < s_Scene.blas.size(); ++i)
        if (s_Scene.blas[i])
            c->vkDestroyAccelerationStructureKHR(c->device, s_Scene.blas[i], nullptr);
    s_Scene.blas.clear();

    for (auto& b : s_Scene.blasBuffers) VoxVkBuf_Destroy(b);
    s_Scene.blasBuffers.clear();

    // 动态岛 BLAS（每岛一份）
    for (size_t i = 0; i < s_Scene.dynBlas.size(); ++i)
        if (s_Scene.dynBlas[i])
            c->vkDestroyAccelerationStructureKHR(c->device, s_Scene.dynBlas[i], nullptr);
    s_Scene.dynBlas.clear();
    for (auto& b : s_Scene.dynBlasBuffers) VoxVkBuf_Destroy(b);
    s_Scene.dynBlasBuffers.clear();
    s_Scene.dynSlotUsed.clear();
    s_Scene.instanceCpu.clear();
    s_Scene.chunkEntryCpu.clear();
    VoxVkBuf_Destroy(s_Scene.dynScratch);

    VoxVkBuf_Destroy(s_Scene.tlasBuffer);
    VoxVkBuf_Destroy(s_Scene.scratch);
    VoxVkBuf_Destroy(s_TlasScratch);
    VoxVkBuf_Destroy(s_Scene.instances);
    VoxVkBuf_Destroy(s_Scene.aabbs);
    VoxVkBuf_Destroy(s_Scene.bricks);
    VoxVkBuf_Destroy(s_Scene.cells);
    VoxVkBuf_Destroy(s_Scene.materials);
    VoxVkBuf_Destroy(s_Scene.emissive);
    VoxVkBuf_Destroy(s_Scene.alias);
    VoxVkBuf_Destroy(s_Scene.chunkTable);

    s_Scene.chunkCount = 0;
    s_Scene.brickCount = 0;
    s_Scene.emissiveCount = 0;
    s_Scene.emissivePower = 0.0;
    s_Scene.emissiveCapacity = 0;
    s_Scene.staticInstCount = 0;
    s_Scene.tlasCapacity = 0;
    s_Scene.dynInstCap = 0;
    s_Scene.dynBrickCap = 0;
    s_Scene.dynBrickCursor = 0;
    s_Scene.ready = false;
    s_Scene.cpu.Clear();
}

// ============================================================================
//  BUILD_SCENE
// ============================================================================
bool VoxVkScene_Build(const RTSceneDesc* desc, VkCommandBuffer cmd)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) { VkSetMessage("BUILD_SCENE：设备上下文未就绪"); return false; }
    if (!desc || !desc->voxels || desc->voxelCount <= 0)
    {
        VkSetMessage("BUILD_SCENE 参数非法");
        return false;
    }

    // 一次性构建：直接 vkDeviceWaitIdle 把之前的帧全部等到位。
    // 只在重建场景时调用，不在每帧路径上。
    c->vkDeviceWaitIdle(c->device);
    VoxVkScene_Release();

    VoxVkGlobal* g = VoxVk_Globals();
    g->voxelScale = (desc->voxelScale > 0.0f) ? desc->voxelScale : 1.0f;

    // ---------- 1) CPU 砖化（共享模块）----------
    char err[512] = {};
    if (!VoxSceneBricker_Build(desc, s_Scene.cpu, err, sizeof(err)))
    {
        VkSetMessage("%s", err);
        return false;
    }

    const size_t brickCount = s_Scene.cpu.bricks.size();
    const size_t chunkCount = s_Scene.cpu.chunks.size();
    s_Scene.brickCount = (uint32_t)brickCount;
    s_Scene.chunkCount = (uint32_t)chunkCount;
    s_Scene.rootMin[0] = s_Scene.cpu.rootMin[0];
    s_Scene.rootMin[1] = s_Scene.cpu.rootMin[1];
    s_Scene.rootMin[2] = s_Scene.cpu.rootMin[2];
    s_Scene.voxelScale = g->voxelScale;
    g->rootMin[0] = s_Scene.rootMin[0];
    g->rootMin[1] = s_Scene.rootMin[1];
    g->rootMin[2] = s_Scene.rootMin[2];

    // instanceCustomIndex 只有 24 位
    if (chunkCount > 0xFFFFFFull)
    {
        VkSetMessage("BUILD_SCENE 失败：chunk 数 %zu 超过 24 位 instanceCustomIndex 上限", chunkCount);
        return false;
    }

    const bool hasEmissive = (desc->emissiveCount > 0 && desc->emissiveLights && desc->emissiveAlias);
    const uint32_t emCount = hasEmissive ? (uint32_t)desc->emissiveCount : 1u;   // 至少 1 项：描述符必须合法
    s_Scene.emissiveCount = hasEmissive ? desc->emissiveCount : 0;
    s_Scene.emissivePower = hasEmissive ? (double)desc->emissiveTotalPower : 0.0;
    s_Scene.emissiveCapacity = emCount;   // 运行期 UPDATE_EMISSIVE 的上限（删除只减不增）
    g->emissiveCount = s_Scene.emissiveCount;
    g->emissivePower = s_Scene.emissivePower;

    const uint32_t matCount = (desc->materialCount > 0 && desc->materials)
        ? (uint32_t)desc->materialCount : 1u;

    const uint32_t dynBrickCap = (uint32_t)VOXRT_DYN_BRICK_CAP;
    const uint32_t dynInstCap  = (uint32_t)VOXRT_DYN_INST_CAP;
    s_Scene.dynBrickCap = dynBrickCap;
    s_Scene.dynInstCap  = dynInstCap;
    s_Scene.dynBrickCursor = 0;
    const size_t totalBrickSlots = brickCount + (size_t)dynBrickCap;
    const size_t totalChunkSlots = chunkCount + (size_t)dynInstCap;

    // ---------- 2) 创建 GPU buffer ----------
    const VkBufferUsageFlags kStorage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const VkMemoryPropertyFlags kDevLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

    s_Scene.bricks = VoxVkBuf_Create((VkDeviceSize)totalBrickSlots * VOXRT_BRICK_RECORD_BYTES, kStorage, kDevLocal, false);
    s_Scene.cells  = VoxVkBuf_Create((VkDeviceSize)s_Scene.cpu.cells.size() * 4u, kStorage, kDevLocal, false);
    s_Scene.materials = VoxVkBuf_Create((VkDeviceSize)matCount * 48u, kStorage, kDevLocal, false);
    s_Scene.emissive  = VoxVkBuf_Create((VkDeviceSize)emCount * 16u, kStorage, kDevLocal, false);
    s_Scene.alias     = VoxVkBuf_Create((VkDeviceSize)emCount * 8u,  kStorage, kDevLocal, false);
    s_Scene.chunkTable = VoxVkBuf_Create((VkDeviceSize)totalChunkSlots * sizeof(VoxVkInstanceEntryGpu), kStorage, kDevLocal, false);

    const VkBufferUsageFlags kAsInput = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                                        VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    s_Scene.aabbs     = VoxVkBuf_Create((VkDeviceSize)totalBrickSlots * 24u, kAsInput, kDevLocal, true);
    // instances 容量在 TLAS 阶段确定：先按 (chunkCount + dynInstCap) 预留上限，确保 buffer 足够
    s_Scene.instances = VoxVkBuf_Create((VkDeviceSize)totalChunkSlots * sizeof(VkAccelerationStructureInstanceKHR),
                                        kAsInput, kDevLocal, true);

    // 先判创建失败：buffer 为空时设备地址必然也是 0，要报真正的原因。
    if (s_Scene.bricks.buffer == VK_NULL_HANDLE || s_Scene.aabbs.buffer == VK_NULL_HANDLE ||
        s_Scene.instances.buffer == VK_NULL_HANDLE || s_Scene.chunkTable.buffer == VK_NULL_HANDLE)
    {
        VkSetMessage("BUILD_SCENE 失败：GPU 缓冲创建失败（bricks=%llu aabbs=%llu inst=%llu chunkTable=%llu）",
                     (unsigned long long)s_Scene.bricks.buffer,
                     (unsigned long long)s_Scene.aabbs.buffer,
                     (unsigned long long)s_Scene.instances.buffer,
                     (unsigned long long)s_Scene.chunkTable.buffer);
        VoxVkScene_Release();
        return false;
    }

    // AS 输入靠设备地址定位，地址为 0 就等于让 GPU 往地址 0 读写 —— 必挂。
    if (s_Scene.aabbs.address == 0 || s_Scene.instances.address == 0)
    {
        VkSetMessage("BUILD_SCENE 失败：AS 输入缓冲设备地址为 0（aabb=%llu inst=%llu，入口%s）",
                     (unsigned long long)s_Scene.aabbs.address,
                     (unsigned long long)s_Scene.instances.address,
                     c->vkGetBufferDeviceAddressKHR ? "已就绪" : "缺失");
        VoxVkScene_Release();
        return false;
    }

    // ---------- 3) 上传 CPU 数据 ----------
    // staging 批次：一次性算足本批全部上传字节。
    // 否则 bricks(14MB) 拷完后再传 cells(233MB) 时，staging 会因容量不足被销毁重建，
    // 而 bricks 的 vkCmdCopyBuffer 还录在未提交的命令缓冲里、引用着旧 staging —— 
    // GPU 读到无效内存，bricks buffer 变成垃圾（表现：整个场景只零星命中几个体素）。
    const VkDeviceSize uploadBytes =
        (VkDeviceSize)totalBrickSlots * VOXRT_BRICK_RECORD_BYTES +
        (VkDeviceSize)s_Scene.cpu.cells.size() * 4ull +
        (VkDeviceSize)matCount * 48ull +
        (VkDeviceSize)emCount * 16ull +
        (VkDeviceSize)emCount * 8ull +
        (VkDeviceSize)totalChunkSlots * sizeof(VoxVkInstanceEntryGpu) +
        (VkDeviceSize)totalBrickSlots * 24ull +
        (VkDeviceSize)totalChunkSlots * sizeof(VkAccelerationStructureInstanceKHR) +
        512ull;
    VoxVkStaging_BeginBatch(uploadBytes);
    bool ok = true;

    // bricks：静态部分拷贝 cpu.bricks，动态区零填充（detach 时整条覆写）
    {
        const size_t fullBytes = totalBrickSlots * (size_t)VOXRT_BRICK_RECORD_BYTES;
        uint8_t* brickBytes = new uint8_t[fullBytes]();
        memcpy(brickBytes, s_Scene.cpu.bricks.data(), brickCount * (size_t)VOXRT_BRICK_RECORD_BYTES);
        bool okBricks = VoxVkBuf_Upload(cmd, s_Scene.bricks, brickBytes, (VkDeviceSize)fullBytes);
        delete[] brickBytes;
        if (!okBricks) ok = false;
    }
    ok = ok && VoxVkBuf_Upload(cmd, s_Scene.cells, s_Scene.cpu.cells.data(),
                               (VkDeviceSize)s_Scene.cpu.cells.size() * 4u);

    // materials / emissive / alias 允许为空（用零填充，保证描述符与 shader 读到确定的 0）
    static const uint8_t kZeroMat[48] = {};
    static const uint8_t kZero16[16]  = {};
    static const uint8_t kZero8[8]    = {};

    if (desc->materials && desc->materialCount > 0)
        ok = ok && VoxVkBuf_Upload(cmd, s_Scene.materials, desc->materials, (VkDeviceSize)matCount * 48u);
    else
        ok = ok && VoxVkBuf_Upload(cmd, s_Scene.materials, kZeroMat, 48u);

    if (hasEmissive)
    {
        ok = ok && VoxVkBuf_Upload(cmd, s_Scene.emissive, desc->emissiveLights, (VkDeviceSize)emCount * 16u);
        ok = ok && VoxVkBuf_Upload(cmd, s_Scene.alias,    desc->emissiveAlias,  (VkDeviceSize)emCount * 8u);
    }
    else
    {
        ok = ok && VoxVkBuf_Upload(cmd, s_Scene.emissive, kZero16, 16u);
        ok = ok && VoxVkBuf_Upload(cmd, s_Scene.alias,    kZero8,   8u);
    }

    // chunkTable：展开为 64B InstanceEntry（静态 chunk 行变换 = identity；动态槽留空但 identity）
    s_Scene.chunkEntryCpu.assign(totalChunkSlots, VoxVkInstanceEntryGpu{});
    for (size_t i = 0; i < totalChunkSlots; ++i)
    {
        VoxVkInstanceEntryGpu& e = s_Scene.chunkEntryCpu[i];
        if (i < chunkCount)
        {
            e.brickBase  = s_Scene.cpu.chunks[i].brickBase;
            e.brickCount = s_Scene.cpu.chunks[i].brickCount;
        }
        e.row[0][0] = 1.0f; e.row[0][1] = 0.0f; e.row[0][2] = 0.0f; e.row[0][3] = 0.0f;
        e.row[1][0] = 0.0f; e.row[1][1] = 1.0f; e.row[1][2] = 0.0f; e.row[1][3] = 0.0f;
        e.row[2][0] = 0.0f; e.row[2][1] = 0.0f; e.row[2][2] = 1.0f; e.row[2][3] = 0.0f;
    }
    ok = ok && VoxVkBuf_Upload(cmd, s_Scene.chunkTable, s_Scene.chunkEntryCpu.data(),
                               (VkDeviceSize)totalChunkSlots * sizeof(VoxVkInstanceEntryGpu));

    // aabbs：静态部分拷贝 cpu.aabbs，动态区零填充（detach 时按岛砖写入）
    {
        const size_t fullBytes = totalBrickSlots * 24ull;
        uint8_t* aabbBytes = new uint8_t[fullBytes]();
        memcpy(aabbBytes, s_Scene.cpu.aabbs.data(), brickCount * 24ull);
        bool okAabb = VoxVkBuf_Upload(cmd, s_Scene.aabbs, aabbBytes, (VkDeviceSize)fullBytes);
        delete[] aabbBytes;
        if (!okAabb) ok = false;
    }

    if (!ok)
    {
        VoxVkStaging_EndBatch();
        VkSetMessage("BUILD_SCENE 失败：缓冲上传录制失败");
        VoxVkScene_Release();
        return false;
    }

    VoxVkCmd_MemoryBarrier(cmd,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
        VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT);

    // ---------- 4) BLAS ----------
    s_Scene.blas.resize(chunkCount);
    s_Scene.blasBuffers.resize(chunkCount);

    // 先求全部 chunk 的构建大小
    std::vector<VkAccelerationStructureBuildSizesInfoKHR> sizes(chunkCount);
    std::vector<VkAccelerationStructureGeometryKHR>      geoms(chunkCount);
    std::vector<uint32_t>                                primCounts(chunkCount);
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges(chunkCount);

    VkDeviceSize scratchTotal = 0;
    VkDeviceSize asTotalBytes = 0;

    for (size_t i = 0; i < chunkCount; ++i)
    {
        const VoxChunkCpu& ch = s_Scene.cpu.chunks[i];
        primCounts[i] = ch.brickCount;

        VkAccelerationStructureGeometryKHR& geom = geoms[i];
        memset(&geom, 0, sizeof(geom));
        geom.sType        = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        geom.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
        geom.flags        = VK_GEOMETRY_OPAQUE_BIT_KHR;
        geom.geometry.aabbs.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
        // 每砖 6 float = 24 字节（必须是 8 的倍数）；与共享砖化模块的 aabbs 布局一致
        geom.geometry.aabbs.data.deviceAddress = s_Scene.aabbs.address + (VkDeviceAddress)ch.brickBase * 24ull;
        geom.geometry.aabbs.stride             = 24;

        memset(&ranges[i], 0, sizeof(ranges[i]));
        ranges[i].primitiveCount = ch.brickCount;

        VkAccelerationStructureBuildGeometryInfoKHR bi{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
        bi.type          = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        bi.flags         = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        bi.mode          = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        bi.geometryCount = ch.brickCount > 0 ? 1u : 0u;
        bi.pGeometries   = ch.brickCount > 0 ? &geom : nullptr;

        VkAccelerationStructureBuildSizesInfoKHR s{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
        c->vkGetAccelerationStructureBuildSizesKHR(c->device,
            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, &primCounts[i], &s);
        sizes[i] = s;

        if (ch.brickCount == 0) continue;

        scratchTotal = VoxVkAlignUp(scratchTotal, c->minAccelScratchOffsetAlign);
        scratchTotal += s.buildScratchSize;
        asTotalBytes = VoxVkAlignUp(asTotalBytes, 256) + s.accelerationStructureSize;
    }

    if (scratchTotal == 0) scratchTotal = 256;
    s_Scene.scratch = VoxVkBuf_Create(scratchTotal,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, kDevLocal, true);
    if (s_Scene.scratch.buffer == VK_NULL_HANDLE)
    {
        VkSetMessage("BUILD_SCENE 失败：AS scratch 缓冲创建失败 (%llu 字节)",
                     (unsigned long long)scratchTotal);
        VoxVkScene_Release();
        return false;
    }

    std::vector<VkAccelerationStructureBuildGeometryInfoKHR> builds;
    std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> rangePtrs;
    builds.reserve(chunkCount);
    rangePtrs.reserve(chunkCount);

    VkDeviceSize scratchCursor = 0;
    for (size_t i = 0; i < chunkCount; ++i)
    {
        const VoxChunkCpu& ch = s_Scene.cpu.chunks[i];
        if (ch.brickCount == 0) continue;   // 空 chunk 整体跳过（Vulkan 允许 0，但会白建一个空 BLAS）

        VkBufferCreateInfo bci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bci.size  = sizes[i].accelerationStructureSize;
        bci.usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        VkBufferObj& ab = s_Scene.blasBuffers[i];
        ab = VoxVkBuf_Create(bci.size, bci.usage, kDevLocal, true);
        if (ab.buffer == VK_NULL_HANDLE)
        {
            VkSetMessage("BUILD_SCENE 失败：BLAS 存储缓冲创建失败 (chunk %zu, %llu 字节)",
                         i, (unsigned long long)bci.size);
            VoxVkScene_Release();
            return false;
        }

        VkAccelerationStructureCreateInfoKHR aci{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
        aci.buffer = ab.buffer;
        aci.size   = bci.size;
        aci.type   = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        if (c->vkCreateAccelerationStructureKHR(c->device, &aci, nullptr, &s_Scene.blas[i]) != VK_SUCCESS)
        {
            VkSetMessage("BUILD_SCENE 失败：vkCreateAccelerationStructureKHR(BLAS) chunk %zu", i);
            VoxVkScene_Release();
            return false;
        }

        scratchCursor = VoxVkAlignUp(scratchCursor, c->minAccelScratchOffsetAlign);

        VkAccelerationStructureBuildGeometryInfoKHR bi{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
        bi.type          = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        bi.flags         = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        bi.mode          = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        bi.dstAccelerationStructure = s_Scene.blas[i];
        bi.geometryCount = 1;
        bi.pGeometries   = &geoms[i];
        bi.scratchData.deviceAddress = s_Scene.scratch.address + scratchCursor;

        builds.push_back(bi);
        rangePtrs.push_back(&ranges[i]);
        scratchCursor += sizes[i].buildScratchSize;
    }

    if (!builds.empty() && !s_SkipAsBuild)
    {
        c->vkCmdBuildAccelerationStructuresKHR(cmd, (uint32_t)builds.size(), builds.data(), rangePtrs.data());
        // AS_BUILD → AS_BUILD（TLAS 要读 BLAS 的 deviceAddress）
        VoxVkCmd_MemoryBarrier(cmd,
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    }

    // ---------- 5) TLAS（固定容量：静态实例 + dynInstCap 动态槽，支持后续 UPDATE） ----------
    // 只有 BLAS 真的存在的 chunk 才能进 TLAS：accelerationStructureReference = 0
    // 是非法值（VUID-VkAccelerationStructureInstanceKHR-...，驱动可能直接挂）。
    // instanceCustomIndex 保留原始 chunk 索引 i，shader 侧查 chunkTable 不受影响。
    std::vector<VkAccelerationStructureInstanceKHR> insts;
    insts.reserve(totalChunkSlots);
    VkDeviceAddress firstBlasVa = 0;

    for (size_t i = 0; i < chunkCount; ++i)
    {
        if (s_Scene.blas[i] == VK_NULL_HANDLE) continue;

        VkAccelerationStructureDeviceAddressInfoKHR ai{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR };
        ai.accelerationStructure = s_Scene.blas[i];
        const VkDeviceAddress blasVa = c->vkGetAccelerationStructureDeviceAddressKHR(c->device, &ai);
        if (blasVa == 0) continue;
        if (firstBlasVa == 0) firstBlasVa = blasVa;

        VkAccelerationStructureInstanceKHR inst{};
        // 单位变换（3×4 行主序；AABB 已是 grid 坐标，instance 不做任何平移）
        inst.transform.matrix[0][0] = 1.0f; inst.transform.matrix[1][1] = 1.0f; inst.transform.matrix[2][2] = 1.0f;
        inst.instanceCustomIndex    = (uint32_t)i;   // 实测 shader 的 InstanceID() 读的就是这个
        inst.mask                   = 0xFF;
        inst.instanceShaderBindingTableRecordOffset = 0;
        inst.flags                  = VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR;
        inst.accelerationStructureReference = blasVa;
        insts.push_back(inst);
    }

    const uint32_t staticInstCount = (uint32_t)insts.size();
    if (staticInstCount == 0 || firstBlasVa == 0)
    {
        VkSetMessage("BUILD_SCENE 失败：没有可用的 BLAS（场景为空或无占据体素）");
        VoxVkScene_Release();
        return false;
    }

    // 动态槽位：dummy 实例（mask=0 永不被命中）——保持 instance 数量恒定，后续才能走 TLAS UPDATE。
    // 引用第一个有效 BLAS 的地址（accelerationStructureReference 不得为 0）。
    for (uint32_t s = 0; s < dynInstCap; ++s)
    {
        VkAccelerationStructureInstanceKHR dummy{};
        dummy.transform.matrix[0][0] = 1.0f;
        dummy.transform.matrix[1][1] = 1.0f;
        dummy.transform.matrix[2][2] = 1.0f;
        dummy.instanceCustomIndex    = (uint32_t)0;
        dummy.mask                   = 0;            // mask=0：TraceRay 永远不会命中
        dummy.instanceShaderBindingTableRecordOffset = 0;
        dummy.flags                  = VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR;
        dummy.accelerationStructureReference = firstBlasVa;
        insts.push_back(dummy);
    }

    const uint32_t tlasCapacity = (uint32_t)insts.size();   // = staticInstCount + dynInstCap
    s_Scene.staticInstCount = staticInstCount;
    s_Scene.tlasCapacity    = tlasCapacity;
    s_Scene.instanceCpu     = insts;
    s_Scene.dynSlotUsed.assign(dynInstCap, 0);
    s_Scene.dynBlas.assign(dynInstCap, VK_NULL_HANDLE);
    s_Scene.dynBlasBuffers.assign(dynInstCap, VkBufferObj{});

    ok = VoxVkBuf_Upload(cmd, s_Scene.instances, insts.data(),
                         (VkDeviceSize)tlasCapacity * sizeof(VkAccelerationStructureInstanceKHR));
    VoxVkStaging_EndBatch();
    if (!ok)
    {
        VkSetMessage("BUILD_SCENE 失败：TLAS instance 缓冲上传失败");
        VoxVkScene_Release();
        return false;
    }

    VoxVkCmd_MemoryBarrier(cmd,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);

    VkAccelerationStructureGeometryKHR tlasGeom{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
    tlasGeom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    // INSTANCES 几何不允许带 OPAQUE（VUID-VkAccelerationStructureGeometryKHR-geometryType-03631）
    tlasGeom.flags        = 0;
    tlasGeom.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    tlasGeom.geometry.instances.data.deviceAddress = s_Scene.instances.address;

    VkAccelerationStructureBuildGeometryInfoKHR tbi{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
    tbi.type          = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    // ALLOW_UPDATE：后续 DETACH_ISLAND / UPDATE_DYNAMIC 才能用 UPDATE 模式原地重建 TLAS
    tbi.flags         = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
                        VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    tbi.mode          = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tbi.geometryCount = 1;
    tbi.pGeometries   = &tlasGeom;

    uint32_t tlasPrimCountForSize = tlasCapacity;
    VkAccelerationStructureBuildSizesInfoKHR tsize{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
    c->vkGetAccelerationStructureBuildSizesKHR(c->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                               &tbi, &tlasPrimCountForSize, &tsize);

    // scratch 必须同时容纳首次 BUILD 与后续 UPDATE（取两者较大）
    VkDeviceSize tScratchNeed = (tsize.updateScratchSize > tsize.buildScratchSize)
        ? tsize.updateScratchSize : tsize.buildScratchSize;
    VkDeviceSize tScratchSz = VoxVkAlignUp(tScratchNeed, c->minAccelScratchOffsetAlign);
    s_Scene.tlasBuffer = VoxVkBuf_Create(tsize.accelerationStructureSize,
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        kDevLocal, true);
    if (s_Scene.tlasBuffer.buffer == VK_NULL_HANDLE)
    {
        VkSetMessage("BUILD_SCENE 失败：TLAS 存储缓冲创建失败");
        VoxVkScene_Release();
        return false;
    }

    // TLAS 用独立 scratch（不能释放已经录进命令缓冲的 BLAS scratch，见 s_TlasScratch 处注释）
    if (s_TlasScratch.buffer == VK_NULL_HANDLE || s_TlasScratch.size < tScratchSz)
    {
        VoxVkBuf_Destroy(s_TlasScratch);
        s_TlasScratch = VoxVkBuf_Create(tScratchSz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, kDevLocal, true);
        if (s_TlasScratch.buffer == VK_NULL_HANDLE)
        {
            VkSetMessage("BUILD_SCENE 失败：TLAS scratch 缓冲创建失败");
            VoxVkScene_Release();
            return false;
        }
    }

    VkAccelerationStructureCreateInfoKHR tci{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
    tci.buffer = s_Scene.tlasBuffer.buffer;
    tci.size   = tsize.accelerationStructureSize;
    tci.type   = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    if (c->vkCreateAccelerationStructureKHR(c->device, &tci, nullptr, &s_Scene.tlas) != VK_SUCCESS)
    {
        VkSetMessage("BUILD_SCENE 失败：vkCreateAccelerationStructureKHR(TLAS)");
        VoxVkScene_Release();
        return false;
    }

    tbi.dstAccelerationStructure  = s_Scene.tlas;
    tbi.scratchData.deviceAddress = s_TlasScratch.address;

    VkAccelerationStructureBuildRangeInfoKHR tRange{};
    tRange.primitiveCount = tlasCapacity;
    const VkAccelerationStructureBuildRangeInfoKHR* tRangePtr = &tRange;
    if (!s_SkipAsBuild && !s_SkipTlas)
        c->vkCmdBuildAccelerationStructuresKHR(cmd, 1, &tbi, &tRangePtr);

    // ---------- 6) AS_BUILD → RAY_TRACING_SHADER ----------
    VoxVkCmd_MemoryBarrier(cmd,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
        VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
        VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT);

    // ---------- 7) 统计 ----------
    RTStats& st = VoxVk_Globals()->stats;
    st.brickCount        = (int)brickCount;
    st.solidBrickCount   = s_Scene.cpu.solidBrickCount;
    st.chunkCount        = (int)chunkCount;
    st.perCellBrickCount = s_Scene.cpu.perCellBrickCount;
    st.blasBytes         = (long long)asTotalBytes;
    st.tlasBytes         = (long long)tsize.accelerationStructureSize;
    st.dynamicInstanceCapacity = (int)dynInstCap;
    st.dynamicInstanceUsed     = 0;
    st.dynamicBrickCapacity    = (int)dynBrickCap;
    st.dynamicBrickUsed        = 0;

    s_Scene.ready = true;
    VkSetMessage("BUILD_SCENE 成功：%zu 砖 / %zu chunk（实心 %d，逐格 %d）"
                 " AS：BLAS %lluB/scratch %lluB，TLAS %lluB/scratch %lluB，instance=%u（静态 %u + 动态槽 %u，砖槽 %u）%s%s",
                 brickCount, chunkCount, s_Scene.cpu.solidBrickCount, s_Scene.cpu.perCellBrickCount,
                 (unsigned long long)asTotalBytes, (unsigned long long)scratchTotal,
                 (unsigned long long)tsize.accelerationStructureSize, (unsigned long long)tScratchSz,
                 tlasCapacity, staticInstCount, dynInstCap, dynBrickCap,
                 s_SkipAsBuild ? " [SKIP_AS]" : "", s_SkipTlas ? " [SKIP_TLAS]" : "");
    return true;
}

// ============================================================================
//  UPDATE_VOXELS —— 编辑零重建（AS 完全不动）
// ============================================================================
bool VoxVkScene_UpdateVoxels(const RTVoxelDelta* delta, VkCommandBuffer cmd)
{
    if (!s_Scene.ready || !delta || !delta->edits || delta->editCount <= 0) return false;

    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) return false;

    VoxEditResult er;
    char err[256] = {};
    if (!VoxSceneBricker_ApplyEdits(s_Scene.cpu, delta->edits, delta->editCount, er, err, sizeof(err)))
    {
        VkSetMessage("%s", err);
        return false;
    }

    if (er.changedBricks.empty() && er.cellWrites.empty())
    {
        if (er.skippedMissing || er.skippedHeadroom)
            VkSetMessage("UPDATE_VOXELS：全部跳过（砖不存在 %d / 余量耗尽 %d）",
                         er.skippedMissing, er.skippedHeadroom);
        return true;
    }

    // TRANSFER 写之前先与着色器读取同步
    VoxVkCmd_MemoryBarrier(cmd,
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_ACCESS_SHADER_READ_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT);

    // 整条 96B 砖记录
    // staging 批次：预留本批全部上传字节（cell 切片每次按 16B 对齐占位）
    const VkDeviceSize uploadBytes =
        (VkDeviceSize)er.changedBricks.size() * VOXRT_BRICK_RECORD_BYTES +
        (VkDeviceSize)er.cellWrites.size() * 16ull + 64ull;
    VoxVkStaging_BeginBatch(uploadBytes);

    bool stagingOk = true;
    const VkDeviceSize stride = VOXRT_BRICK_RECORD_BYTES;
    for (uint32_t idx : er.changedBricks)
    {
        VkStagingSlice s = VoxVkStaging_Alloc(stride, 16);
        if (!s.valid) { stagingOk = false; break; }
        memcpy(s.mapped, &s_Scene.cpu.bricks[idx], (size_t)stride);
        VkBufferCopy r{ s.offset, (VkDeviceSize)idx * stride, stride };
        c->vkCmdCopyBuffer(cmd, s.buffer, s_Scene.bricks.buffer, 1, &r);
    }

    // per-cell dword（可能一次性 512 条：新分配的 per-cell 表要整块刷）
    if (stagingOk)
    {
        for (const VoxCellWrite& w : er.cellWrites)
        {
            VkStagingSlice s = VoxVkStaging_Alloc(4u, 16);
            if (!s.valid) { stagingOk = false; break; }
            memcpy(s.mapped, &w.value, 4u);
            VkBufferCopy r{ s.offset, (VkDeviceSize)w.cellIndex * 4ull, 4u };
            c->vkCmdCopyBuffer(cmd, s.buffer, s_Scene.cells.buffer, 1, &r);
        }
    }
    VoxVkStaging_EndBatch();
    if (!stagingOk)
    {
        VkSetMessage("UPDATE_VOXELS 失败：staging 分配失败（%zu 砖 / %zu 格）",
                     er.changedBricks.size(), er.cellWrites.size());
        return false;
    }

    if (c->vkFlushMappedMemoryRanges)
    {
        // staging 为 HOST_COHERENT，CPU 写入对 GPU 立即可见；
        // 这里不需要额外 flush（保留分支只为说明这一点）。
    }

    VoxVkCmd_MemoryBarrier(cmd,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, VK_ACCESS_SHADER_READ_BIT);

    if (er.skippedMissing || er.skippedHeadroom)
        VkSetMessage("UPDATE_VOXELS：应用 %zu 砖 / %zu 格（跳过：砖不存在 %d, 余量耗尽 %d）",
                     er.changedBricks.size(), er.cellWrites.size(),
                     er.skippedMissing, er.skippedHeadroom);

    return true;
}

// ============================================================================
//  UPDATE_EMISSIVE —— 运行期更新 NEE 自发光光源表（AS 完全不动）
// ============================================================================
bool VoxVkScene_UpdateEmissive(const RTEmissiveUpdate* upd, VkCommandBuffer cmd)
{
    if (!s_Scene.ready || !upd) return false;
    if (upd->count < 0 || (uint32_t)upd->count > s_Scene.emissiveCapacity)
    {
        VkSetMessage("UPDATE_EMISSIVE：光源数 %d 超出容量 %u", upd->count, s_Scene.emissiveCapacity);
        return false;
    }

    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) return false;

    if (upd->count > 0)
    {
        if (!upd->lights || !upd->alias)
        {
            VkSetMessage("UPDATE_EMISSIVE：lights/alias 为空（count=%d）", upd->count);
            return false;
        }

        // 先等上一帧光追着色器读完旧光源表，再覆盖
        VoxVkCmd_MemoryBarrier(cmd,
            VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT);

        VoxVkStaging_BeginBatch((VkDeviceSize)upd->count * 16ull +
                                (VkDeviceSize)upd->count * 8ull + 64ull);
        bool ok = VoxVkBuf_Upload(cmd, s_Scene.emissive, upd->lights, (VkDeviceSize)upd->count * 16u);
        ok = ok && VoxVkBuf_Upload(cmd, s_Scene.alias, upd->alias, (VkDeviceSize)upd->count * 8u);
        VoxVkStaging_EndBatch();
        if (!ok)
        {
            VkSetMessage("UPDATE_EMISSIVE：上传失败（count=%d）", upd->count);
            return false;
        }

        VoxVkCmd_MemoryBarrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, VK_ACCESS_SHADER_READ_BIT);
    }

    s_Scene.emissiveCount = upd->count;
    s_Scene.emissivePower = (upd->count > 0) ? (double)upd->totalPower : 0.0;
    return true;
}

// ============================================================================
//  动态岛公用：带目标偏移的 staging 上传 + TLAS UPDATE 录制
// ============================================================================
static bool UploadAt(VoxVkDeviceCtx* c, VkCommandBuffer cmd, VkBufferObj& dst,
                     VkDeviceSize dstOffset, const void* data, VkDeviceSize size)
{
    VkStagingSlice s = VoxVkStaging_Alloc(size, 16);
    if (!s.valid) return false;
    memcpy(s.mapped, data, (size_t)size);
    VkBufferCopy r{ s.offset, dstOffset, size };
    c->vkCmdCopyBuffer(cmd, s.buffer, dst.buffer, 1, &r);
    return true;
}

// 原地 TLAS UPDATE（src == dst，实例数恒定 = tlasCapacity）
static void RecordTlasUpdate(VoxVkDeviceCtx* c, VkCommandBuffer cmd)
{
    VkAccelerationStructureGeometryKHR geom{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
    geom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geom.flags        = 0;
    geom.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    geom.geometry.instances.data.deviceAddress = s_Scene.instances.address;

    VkAccelerationStructureBuildGeometryInfoKHR bi{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
    bi.type          = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    // flags 必须与首次 BUILD 一致（含 ALLOW_UPDATE）
    bi.flags         = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
                       VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    bi.mode          = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
    bi.srcAccelerationStructure = s_Scene.tlas;
    bi.dstAccelerationStructure = s_Scene.tlas;
    bi.geometryCount = 1;
    bi.pGeometries   = &geom;
    bi.scratchData.deviceAddress = s_TlasScratch.address;

    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = s_Scene.tlasCapacity;
    const VkAccelerationStructureBuildRangeInfoKHR* rangePtr = &range;
    c->vkCmdBuildAccelerationStructuresKHR(cmd, 1, &bi, &rangePtr);
}

// ============================================================================
//  DETACH_ISLAND —— 失稳岛脱离：静态砖清岛位 + 岛砖副本进动态区 + 岛 BLAS + TLAS UPDATE
// ============================================================================
bool VoxVkScene_DetachIsland(const RTDetachIslandDesc* desc, VkCommandBuffer cmd)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    auto fail = [&](const char* msg) -> bool
    {
        VkSetMessage("DETACH_ISLAND 失败：%s", msg);
        // 注：outStatus 的终态写入集中在 HandleDetachIsland 末尾一次性完成（避免主线程轮询读到"处理中"的半成品状态）
        return false;
    };

    if (!s_Scene.ready || !c->ready || !cmd) return fail("场景未就绪");
    if (!desc || !desc->bricks || desc->brickCount <= 0) return fail("参数非法");
    if (s_Scene.dynInstCap == 0) return fail("动态区未初始化");

    const int32_t slot = desc->instanceSlot;
    if (slot < 0 || (uint32_t)slot >= s_Scene.dynInstCap) return fail("instanceSlot 越界");
    if (s_Scene.dynSlotUsed[slot]) return fail("instanceSlot 已被占用");

    const uint32_t brickCount = (uint32_t)desc->brickCount;
    if (brickCount > s_Scene.dynBrickCap - s_Scene.dynBrickCursor)
        return fail("动态砖区容量不足");

    // ---- 1) 校验 pass（不改任何状态）----
    std::vector<uint32_t> staticIdx(brickCount);
    for (uint32_t i = 0; i < brickCount; ++i)
    {
        const RTDetachBrick& ib = desc->bricks[i];
        const uint64_t key = VoxPackKey3(ib.bx, ib.by, ib.bz);
        auto it = s_Scene.cpu.brickIndex.find(key);
        if (it == s_Scene.cpu.brickIndex.end()) return fail("岛砖不在静态砖表里");
        const VoxBrickCpu& rec = s_Scene.cpu.bricks[it->second];
        uint32_t bits = 0;
        for (int w = 0; w < VOXRT_BRICK_OCC_U32; ++w)
        {
            if ((ib.islandOcc[w] & ~rec.occ[w]) != 0u) return fail("islandOcc 不是静态 occ 的子集");
            bits += VoxPopCount32(ib.islandOcc[w]);
        }
        if (bits == 0) return fail("岛砖 occ 为空");
        staticIdx[i] = it->second;
    }

    // ---- 2) 准备 CPU 数据（岛砖副本 / 新静态砖 / 岛 AABB）----
    const uint32_t staticBrickCount = s_Scene.brickCount;
    const uint32_t dynBrickBase    = s_Scene.dynBrickCursor;
    const uint32_t islandGpuBase   = staticBrickCount + dynBrickBase;

    std::vector<VoxBrickCpu> islandBricks(brickCount);
    std::vector<VoxBrickCpu> newStaticBricks(brickCount);
    std::vector<float>       islandAabbs(brickCount * 6);

    for (uint32_t i = 0; i < brickCount; ++i)
    {
        const RTDetachBrick& ib = desc->bricks[i];
        const VoxBrickCpu& rec = s_Scene.cpu.bricks[staticIdx[i]];

        // 岛砖副本：沿用静态砖的 cellBase/meta/UNIFORM/ox/oy/oz，occ 换成 islandOcc
        VoxBrickCpu copy = rec;
        memcpy(copy.occ, ib.islandOcc, sizeof(copy.occ));
        uint32_t bits = 0;
        for (int w = 0; w < VOXRT_BRICK_OCC_U32; ++w) bits += VoxPopCount32(copy.occ[w]);
        if (bits == (uint32_t)VOXRT_BRICK_CELLS) copy.flags |= VOXRT_BRICK_FLAG_SOLID;
        else                                      copy.flags &= ~VOXRT_BRICK_FLAG_SOLID;
        islandBricks[i] = copy;

        // 静态砖新状态：清岛位、重算 SOLID
        VoxBrickCpu st = rec;
        for (int w = 0; w < VOXRT_BRICK_OCC_U32; ++w) st.occ[w] &= ~ib.islandOcc[w];
        bits = 0;
        for (int w = 0; w < VOXRT_BRICK_OCC_U32; ++w) bits += VoxPopCount32(st.occ[w]);
        if (bits == (uint32_t)VOXRT_BRICK_CELLS) st.flags |= VOXRT_BRICK_FLAG_SOLID;
        else                                      st.flags &= ~VOXRT_BRICK_FLAG_SOLID;
        newStaticBricks[i] = st;

        // 岛砖 AABB：与共享砖化一致，覆盖整个 8³ 砖（occ 空穴由 DDA 处理）
        const float x0 = (float)copy.ox, y0 = (float)copy.oy, z0 = (float)copy.oz;
        float* ap = &islandAabbs[i * 6];
        ap[0] = x0;        ap[1] = y0;        ap[2] = z0;
        ap[3] = x0 + 8.0f; ap[4] = y0 + 8.0f; ap[5] = z0 + 8.0f;
    }

    // ---- 3) 创建岛 BLAS 对象（host 侧）----
    VkAccelerationStructureGeometryKHR ig{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
    ig.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
    ig.flags        = VK_GEOMETRY_OPAQUE_BIT_KHR;
    ig.geometry.aabbs.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
    ig.geometry.aabbs.data.deviceAddress = s_Scene.aabbs.address + (VkDeviceAddress)islandGpuBase * 24ull;
    ig.geometry.aabbs.stride = 24;

    VkAccelerationStructureBuildGeometryInfoKHR ibi{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
    ibi.type          = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    ibi.flags         = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    ibi.mode          = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    ibi.geometryCount = 1;
    ibi.pGeometries   = &ig;

    uint32_t primCount = brickCount;
    VkAccelerationStructureBuildSizesInfoKHR isize{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
    c->vkGetAccelerationStructureBuildSizesKHR(c->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                               &ibi, &primCount, &isize);

    VkDeviceSize scratchNeed = VoxVkAlignUp(isize.buildScratchSize, c->minAccelScratchOffsetAlign);
    if (s_Scene.dynScratch.buffer == VK_NULL_HANDLE || s_Scene.dynScratch.size < scratchNeed)
    {
        VoxVkBuf_Destroy(s_Scene.dynScratch);
        s_Scene.dynScratch = VoxVkBuf_Create(scratchNeed, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                             VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true);
        if (s_Scene.dynScratch.buffer == VK_NULL_HANDLE)
            return fail("岛 BLAS scratch 创建失败");
    }

    VkBufferObj blasStorage = VoxVkBuf_Create(isize.accelerationStructureSize,
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true);
    if (blasStorage.buffer == VK_NULL_HANDLE) return fail("岛 BLAS 存储缓冲创建失败");

    VkAccelerationStructureCreateInfoKHR aci{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
    aci.buffer = blasStorage.buffer;
    aci.size   = isize.accelerationStructureSize;
    aci.type   = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    VkAccelerationStructureKHR islandAs = VK_NULL_HANDLE;
    if (c->vkCreateAccelerationStructureKHR(c->device, &aci, nullptr, &islandAs) != VK_SUCCESS)
    {
        VoxVkBuf_Destroy(blasStorage);
        return fail("vkCreateAccelerationStructureKHR(岛 BLAS) 失败");
    }

    VkAccelerationStructureDeviceAddressInfoKHR dai{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR };
    dai.accelerationStructure = islandAs;
    const VkDeviceAddress islandVa = c->vkGetAccelerationStructureDeviceAddressKHR(c->device, &dai);
    if (islandVa == 0)
    {
        c->vkDestroyAccelerationStructureKHR(c->device, islandAs, nullptr);
        VoxVkBuf_Destroy(blasStorage);
        return fail("岛 BLAS 设备地址为 0");
    }

    // ---- 4) 录制：上传（静态砖改动 / 岛砖 / 岛 AABB / chunkTable 槽 / instance 槽）----
    const VkDeviceSize recBytes  = (VkDeviceSize)VOXRT_BRICK_RECORD_BYTES;
    const VkDeviceSize entBytes  = (VkDeviceSize)sizeof(VoxVkInstanceEntryGpu);
    const VkDeviceSize instBytes = (VkDeviceSize)sizeof(VkAccelerationStructureInstanceKHR);
    const VkDeviceSize totalUpload =
        (VkDeviceSize)brickCount * recBytes * 2ull +
        (VkDeviceSize)brickCount * 24ull +
        entBytes + instBytes + 256ull;
    VoxVkStaging_BeginBatch(totalUpload);

    bool upOk = true;
    for (uint32_t i = 0; i < brickCount && upOk; ++i)
        upOk = UploadAt(c, cmd, s_Scene.bricks, (VkDeviceSize)staticIdx[i] * recBytes, &newStaticBricks[i], recBytes);
    for (uint32_t i = 0; i < brickCount && upOk; ++i)
        upOk = UploadAt(c, cmd, s_Scene.bricks, (VkDeviceSize)(islandGpuBase + i) * recBytes, &islandBricks[i], recBytes);
    for (uint32_t i = 0; i < brickCount && upOk; ++i)
        upOk = UploadAt(c, cmd, s_Scene.aabbs, (VkDeviceSize)(islandGpuBase + i) * 24ull, &islandAabbs[i * 6], 24ull);

    // chunkTable 动态槽：range 指向动态砖区，行变换 = identity
    VoxVkInstanceEntryGpu ce{};
    ce.brickBase  = islandGpuBase;
    ce.brickCount = brickCount;
    ce.row[0][0] = 1.0f; ce.row[1][1] = 1.0f; ce.row[2][2] = 1.0f;
    const uint32_t entryIdx = s_Scene.chunkCount + (uint32_t)slot;
    if (upOk)
        upOk = UploadAt(c, cmd, s_Scene.chunkTable, (VkDeviceSize)entryIdx * entBytes, &ce, entBytes);

    // 动态 TLAS instance：初始 identity 变换 + 指向岛 BLAS
    const uint32_t instIdx = s_Scene.staticInstCount + (uint32_t)slot;
    VkAccelerationStructureInstanceKHR inst{};
    inst.transform.matrix[0][0] = 1.0f;
    inst.transform.matrix[1][1] = 1.0f;
    inst.transform.matrix[2][2] = 1.0f;
    inst.instanceCustomIndex    = entryIdx;
    inst.mask                   = 0xFF;
    inst.instanceShaderBindingTableRecordOffset = 0;
    inst.flags                  = VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR;
    inst.accelerationStructureReference = islandVa;
    if (upOk)
        upOk = UploadAt(c, cmd, s_Scene.instances, (VkDeviceSize)instIdx * instBytes, &inst, instBytes);

    VoxVkStaging_EndBatch();
    if (!upOk)
    {
        c->vkDestroyAccelerationStructureKHR(c->device, islandAs, nullptr);
        VoxVkBuf_Destroy(blasStorage);
        return fail("staging 上传录制失败");
    }

    // ---- 5) 录制：上传可见性屏障 → 建岛 BLAS → AS_BUILD→AS_BUILD → TLAS UPDATE → 光线追踪可见 ----
    VoxVkCmd_MemoryBarrier(cmd,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
        VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT);

    ibi.dstAccelerationStructure  = islandAs;
    ibi.scratchData.deviceAddress = s_Scene.dynScratch.address;
    VkAccelerationStructureBuildRangeInfoKHR iRange{};
    iRange.primitiveCount = brickCount;
    const VkAccelerationStructureBuildRangeInfoKHR* iRangePtr = &iRange;
    if (!s_SkipAsBuild)
        c->vkCmdBuildAccelerationStructuresKHR(cmd, 1, &ibi, &iRangePtr);

    VoxVkCmd_MemoryBarrier(cmd,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);

    if (!s_SkipTlas)
        RecordTlasUpdate(c, cmd);

    VoxVkCmd_MemoryBarrier(cmd,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
        VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
        VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT);

    // ---- 6) 提交 CPU 镜像 ----
    for (uint32_t i = 0; i < brickCount; ++i)
        s_Scene.cpu.bricks[staticIdx[i]] = newStaticBricks[i];
    s_Scene.chunkEntryCpu[entryIdx] = ce;
    s_Scene.instanceCpu[instIdx]    = inst;
    s_Scene.dynSlotUsed[slot] = 1;
    s_Scene.dynBlas[slot] = islandAs;
    s_Scene.dynBlasBuffers[slot] = blasStorage;
    s_Scene.dynBrickCursor += brickCount;

    RTStats& st = VoxVk_Globals()->stats;
    st.dynamicInstanceUsed += 1;
    st.dynamicBrickUsed = (int)s_Scene.dynBrickCursor;

    return true;
}

// ============================================================================
//  UPDATE_DYNAMIC —— 更新动态岛位姿（instances transform + chunkTable 行 + TLAS UPDATE）
// ============================================================================
bool VoxVkScene_UpdateDynamic(const RTSetDynamicDesc* desc, VkCommandBuffer cmd)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!s_Scene.ready || !c->ready || !cmd) return false;
    if (!desc || !desc->items || desc->count <= 0) return true;   // 空更新：无操作
    if (s_Scene.dynInstCap == 0 || s_Scene.staticInstCount == 0) return false;

    // 先校验全部 slot（不改状态）
    for (int32_t i = 0; i < desc->count; ++i)
    {
        const int32_t slot = desc->items[i].slot;
        if (slot < 0 || (uint32_t)slot >= s_Scene.dynInstCap || !s_Scene.dynSlotUsed[slot])
        {
            VkSetMessage("UPDATE_DYNAMIC：slot %d 未占用/越界", slot);
            return false;
        }
    }

    const VkDeviceSize instBytes = (VkDeviceSize)sizeof(VkAccelerationStructureInstanceKHR);
    const VkDeviceSize entBytes  = (VkDeviceSize)sizeof(VoxVkInstanceEntryGpu);
    VoxVkStaging_BeginBatch((VkDeviceSize)desc->count * (instBytes + entBytes) + 256ull);

    bool ok = true;
    for (int32_t i = 0; i < desc->count && ok; ++i)
    {
        const RTDynamicTransform& t = desc->items[i];
        const uint32_t instIdx  = s_Scene.staticInstCount + (uint32_t)t.slot;
        const uint32_t entryIdx = s_Scene.chunkCount + (uint32_t)t.slot;

        VkAccelerationStructureInstanceKHR inst = s_Scene.instanceCpu[instIdx];
        memcpy(inst.transform.matrix[0], t.row0, 4 * sizeof(float));
        memcpy(inst.transform.matrix[1], t.row1, 4 * sizeof(float));
        memcpy(inst.transform.matrix[2], t.row2, 4 * sizeof(float));
        inst.mask = t.active ? 0xFF : 0;

        ok = UploadAt(c, cmd, s_Scene.instances, (VkDeviceSize)instIdx * instBytes, &inst, instBytes);

        VoxVkInstanceEntryGpu& e = s_Scene.chunkEntryCpu[entryIdx];
        memcpy(e.row[0], t.row0, 4 * sizeof(float));
        memcpy(e.row[1], t.row1, 4 * sizeof(float));
        memcpy(e.row[2], t.row2, 4 * sizeof(float));
        ok = ok && UploadAt(c, cmd, s_Scene.chunkTable, (VkDeviceSize)entryIdx * entBytes, &e, entBytes);

        if (ok) s_Scene.instanceCpu[instIdx] = inst;
    }
    VoxVkStaging_EndBatch();
    if (!ok)
    {
        VkSetMessage("UPDATE_DYNAMIC：staging 上传录制失败");
        return false;
    }

    VoxVkCmd_MemoryBarrier(cmd,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
        VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT);

    if (!s_SkipTlas)
        RecordTlasUpdate(c, cmd);

    VoxVkCmd_MemoryBarrier(cmd,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
        VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
        VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT);
    return true;
}
