// ============================================================================
//  VoxVkPipeline.cpp — RTPSO + SBT
//
//  shader 是**零修改**的 voxel_pathtracing.hlsl 经 dxc 编出的 .spv
//  （见 build_shaders_vk.ps1），5 个 entry point 全在一个 lib_6_3 模块里：
//      VoxelPathTrace(raygen) / VoxelMiss(miss) / VoxelMissShadow(miss)
//      VoxelIntersection(intersection) / VoxelClosestHit(closesthit)
//
//  SBT 三段布局（raygen 1 条 / miss 2 条 / hit 1 条）：
//      [raygen][pad→baseAlignment][miss0][miss1][pad][hit0]
//  每条记录大小 = align(shaderGroupHandleSize, shaderGroupHandleAlignment)
//  段间起点必须对齐到 shaderGroupBaseAlignment
//
//  调用方注意：hit group 里 IS 与 CH 是**同一个 group**，sbtOffset = 0。
//  missIndex 1 = 阴影射线（与 voxel_pathtracing.hlsl 里的 missIndex 严格对应）。
// ============================================================================

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif

#include "VoxVkShared.h"
#include "VoxVkProbe.h"

#include <cstdio>
#include <cstring>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static VkPipeline       s_Pipeline = VK_NULL_HANDLE;
static VkShaderModule   s_Module   = VK_NULL_HANDLE;
static VkBufferObj      s_Sbt;
static VkDeviceSize     s_HandleSize      = 0;
static VkDeviceSize     s_HandleStride    = 0;
static VkDeviceSize     s_RaygenOffset    = 0;
static VkDeviceSize     s_MissOffset      = 0;
static VkDeviceSize     s_HitOffset       = 0;
static VoxVkStridedRegion s_Raygen{}, s_Miss{}, s_Hit{};
static bool             s_Ready = false;

bool VoxVkPipeline_Ready()   { return s_Ready; }
VkPipeline VoxVkPipeline_Handle() { return s_Pipeline; }
const VkBufferObj& VoxVkPipeline_SbtBuffer() { return s_Sbt; }
VoxVkStridedRegion VoxVkPipeline_RaygenRegion() { return s_Raygen; }
VoxVkStridedRegion VoxVkPipeline_MissRegion()   { return s_Miss; }
VoxVkStridedRegion VoxVkPipeline_HitRegion()    { return s_Hit; }

void VoxVkPipeline_Destroy()
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (c->ready)
    {
        if (s_Pipeline) c->vkDestroyPipeline(c->device, s_Pipeline, nullptr);
        if (s_Module)   c->vkDestroyShaderModule(c->device, s_Module, nullptr);
        VoxVkBuf_Destroy(s_Sbt);
    }
    s_Pipeline = VK_NULL_HANDLE;
    s_Module   = VK_NULL_HANDLE;
    s_Ready    = false;
}

static bool LoadSpirv(const wchar_t* path, std::vector<uint8_t>& out)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || !f) return false;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || (n % 4) != 0) { fclose(f); return false; }
    out.resize((size_t)n);
    const size_t got = fread(out.data(), 1, (size_t)n, f);
    fclose(f);
    return got == (size_t)n;
}

// .spv 定位：显式路径优先，否则 DLL 同目录
static bool ResolveSpvPath(const wchar_t* explicitPath, wchar_t* out, size_t cch)
{
    if (explicitPath && *explicitPath)
    {
        if (GetFileAttributesW(explicitPath) != INVALID_FILE_ATTRIBUTES)
        {
            wcsncpy_s(out, cch, explicitPath, _TRUNCATE);
            return true;
        }
    }

    HMODULE hSelf = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&ResolveSpvPath), &hSelf) || !hSelf)
        return false;

    wchar_t dllPath[MAX_PATH] = {};
    if (GetModuleFileNameW(hSelf, dllPath, MAX_PATH) == 0) return false;
    wchar_t* slash = wcsrchr(dllPath, L'\\');
    if (!slash) return false;
    *(slash + 1) = L'\0';
    return swprintf_s(out, cch, L"%svoxel_pathtracing.spv", dllPath) > 0;
}

bool VoxVkPipeline_Create(const wchar_t* spvPath)
{
    VoxVkDeviceCtx* c = VoxVk_Device();
    if (!c->ready) { VkSetMessage("Pipeline：设备上下文未就绪"); return false; }
    VoxVkPipeline_Destroy();

    wchar_t path[MAX_PATH] = {};
    if (!ResolveSpvPath(spvPath, path, MAX_PATH))
    {
        VkSetMessage("Pipeline：找不到 voxel_pathtracing.spv");
        return false;
    }

    std::vector<uint8_t> code;
    if (!LoadSpirv(path, code))
    {
        VkSetMessage("Pipeline：SPIR-V 读取失败 (%ls)", path);
        return false;
    }

    VkShaderModuleCreateInfo smci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smci.codeSize = code.size();
    smci.pCode    = reinterpret_cast<const uint32_t*>(code.data());
    if (c->vkCreateShaderModule(c->device, &smci, nullptr, &s_Module) != VK_SUCCESS)
    {
        VkSetMessage("Pipeline：vkCreateShaderModule 失败");
        return false;
    }

    // 5 个 entry point 共用一个模块（lib_6_3 的库语义）
    VkPipelineShaderStageCreateInfo stages[5]{};
    const char* names[5] = { "VoxelPathTrace", "VoxelMiss", "VoxelMissShadow",
                             "VoxelIntersection", "VoxelClosestHit" };
    const VkShaderStageFlagBits stageBits[5] = {
        VK_SHADER_STAGE_RAYGEN_BIT_KHR,
        VK_SHADER_STAGE_MISS_BIT_KHR,
        VK_SHADER_STAGE_MISS_BIT_KHR,
        VK_SHADER_STAGE_INTERSECTION_BIT_KHR,
        VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR
    };
    for (int i = 0; i < 5; ++i)
    {
        stages[i].sType    = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[i].stage    = stageBits[i];
        stages[i].module   = s_Module;
        stages[i].pName    = names[i];
    }

    VkRayTracingShaderGroupCreateInfoKHR groups[4]{};
    for (int i = 0; i < 4; ++i)
    {
        groups[i].sType              = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
        groups[i].generalShader      = VK_SHADER_UNUSED_KHR;
        groups[i].closestHitShader   = VK_SHADER_UNUSED_KHR;
        groups[i].anyHitShader       = VK_SHADER_UNUSED_KHR;
        groups[i].intersectionShader = VK_SHADER_UNUSED_KHR;
    }
    groups[0].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;      groups[0].generalShader = 0;
    groups[1].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;      groups[1].generalShader = 1;
    groups[2].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;      groups[2].generalShader = 2;
    groups[3].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_PROCEDURAL_HIT_GROUP_KHR;
    groups[3].intersectionShader = 3;
    groups[3].closestHitShader   = 4;

    VkRayTracingPipelineCreateInfoKHR pci{ VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR };
    pci.stageCount                   = 5;
    pci.pStages                      = stages;
    pci.groupCount                   = 4;
    pci.pGroups                      = groups;
    pci.maxPipelineRayRecursionDepth = 1;   // 弹射循环在 raygen 里，不递归
    pci.layout                       = VoxVkCtx_PipelineLayout();

    const VkResult r = c->vkCreateRayTracingPipelinesKHR(
        c->device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &pci, nullptr, &s_Pipeline);
    if (r != VK_SUCCESS)
    {
        VkSetMessage("Pipeline：vkCreateRayTracingPipelinesKHR 失败 (VkResult=%d)", (int)r);
        VoxVkPipeline_Destroy();
        return false;
    }

    // ---- SBT ----
    s_HandleSize   = c->shaderGroupHandleSize;
    s_HandleStride = VoxVkAlignUp(s_HandleSize, c->shaderGroupHandleAlignment);
    if (s_HandleStride == 0) s_HandleStride = s_HandleSize;
    const VkDeviceSize baseAlign = c->shaderGroupBaseAlignment ? c->shaderGroupBaseAlignment : 64;

    const VkDeviceSize raygenSize = s_HandleStride;
    const VkDeviceSize missSize   = s_HandleStride * 2;
    const VkDeviceSize hitSize    = s_HandleStride * 1;

    s_RaygenOffset = 0;
    s_MissOffset   = VoxVkAlignUp(s_RaygenOffset + raygenSize, baseAlign);
    s_HitOffset    = VoxVkAlignUp(s_MissOffset + missSize, baseAlign);
    const VkDeviceSize total = s_HitOffset + hitSize;

    s_Sbt = VoxVkBuf_Create(total,
        VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        true);
    if (s_Sbt.buffer == VK_NULL_HANDLE || !s_Sbt.mapped)
    {
        VkSetMessage("Pipeline：SBT 缓冲创建失败 (%llu 字节)", (unsigned long long)total);
        VoxVkPipeline_Destroy();
        return false;
    }

    std::vector<uint8_t> handles((size_t)(s_HandleSize * 4));
    if (c->vkGetRayTracingShaderGroupHandlesKHR(c->device, s_Pipeline, 0, 4,
                                                (size_t)handles.size(), handles.data()) != VK_SUCCESS)
    {
        VkSetMessage("Pipeline：vkGetRayTracingShaderGroupHandlesKHR 失败");
        VoxVkPipeline_Destroy();
        return false;
    }

    uint8_t* dst = (uint8_t*)s_Sbt.mapped;
    memset(dst, 0, (size_t)total);
    memcpy(dst + s_RaygenOffset,           handles.data() + (size_t)(s_HandleSize * 0), (size_t)s_HandleSize);
    memcpy(dst + s_MissOffset,             handles.data() + (size_t)(s_HandleSize * 1), (size_t)s_HandleSize);
    memcpy(dst + s_MissOffset + s_HandleStride,
                                           handles.data() + (size_t)(s_HandleSize * 2), (size_t)s_HandleSize);
    memcpy(dst + s_HitOffset,              handles.data() + (size_t)(s_HandleSize * 3), (size_t)s_HandleSize);

    if (c->vkFlushMappedMemoryRanges)
    {
        VkMappedMemoryRange mr{ VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
        mr.memory = s_Sbt.memory;
        mr.offset = 0;
        mr.size   = VK_WHOLE_SIZE;
        c->vkFlushMappedMemoryRanges(c->device, 1, &mr);
    }

    s_Raygen = { s_Sbt.address + s_RaygenOffset, s_HandleStride, raygenSize };
    s_Miss   = { s_Sbt.address + s_MissOffset,   s_HandleStride, missSize };
    s_Hit    = { s_Sbt.address + s_HitOffset,    s_HandleStride, hitSize };

    s_Ready = true;
    VkSetMessage("Pipeline 就绪：handle=%llu stride=%llu baseAlign=%llu SBT=%llu 字节",
                 (unsigned long long)s_HandleSize, (unsigned long long)s_HandleStride,
                 (unsigned long long)baseAlign, (unsigned long long)total);
    return true;
}
