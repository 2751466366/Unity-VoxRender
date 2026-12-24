// ============================================================================
//  VoxVkHook.h — Vulkan 设备上下文与函数表
//
//  一个进程只有一份 VkDevice（Unity 创建），拦截层在 vkCreateDevice 里补开 RT 扩展后，
//  把 instance / physicalDevice / device / 队列族 / RT 属性 / 全部需要的入口指针
//  集中到 VoxVkDeviceCtx，供 VoxVkScene / VoxVkPipeline / VoxVkRender 使用。
//
//  ⚠ 全程 VK_NO_PROTOTYPES：不静态链接 vulkan-1.lib 的入口符号，只经 GIPA/GDPA 取。
//     volk 之类的 loader 库同样不引入，避免和 Unity 自己的 loader 使用方式打架。
// ============================================================================

#pragma once

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES   // 不静态链接任何 Vulkan 入口，一律经 GIPA/GDPA 取
#endif

#include "IUnityInterface.h"
#include "IUnityGraphics.h"
#include "IUnityGraphicsVulkan.h"

// 需要从 device 取的全部入口。用宏展开，避免 40 行样板。
#define VOXVK_DEVICE_FUNC_LIST(X)                                       \
    X(vkDeviceWaitIdle)                                                 \
    X(vkCreateBuffer)                                                   \
    X(vkDestroyBuffer)                                                  \
    X(vkGetBufferMemoryRequirements)                                    \
    X(vkAllocateMemory)                                                 \
    X(vkFreeMemory)                                                     \
    X(vkBindBufferMemory)                                               \
    X(vkMapMemory)                                                      \
    X(vkUnmapMemory)                                                    \
    X(vkFlushMappedMemoryRanges)                                        \
    X(vkInvalidateMappedMemoryRanges)                                   \
    X(vkCreateImage)                                                    \
    X(vkDestroyImage)                                                   \
    X(vkGetImageMemoryRequirements)                                     \
    X(vkBindImageMemory)                                                \
    X(vkCreateImageView)                                                \
    X(vkDestroyImageView)                                               \
    X(vkCreateSampler)                                                  \
    X(vkDestroySampler)                                                 \
    X(vkCreateShaderModule)                                             \
    X(vkDestroyShaderModule)                                            \
    X(vkDestroyPipeline)                                                \
    X(vkCreateDescriptorSetLayout)                                      \
    X(vkDestroyDescriptorSetLayout)                                     \
    X(vkCreateDescriptorPool)                                           \
    X(vkDestroyDescriptorPool)                                          \
    X(vkAllocateDescriptorSets)                                         \
    X(vkResetDescriptorPool)                                            \
    X(vkUpdateDescriptorSets)                                           \
    X(vkCreatePipelineLayout)                                           \
    X(vkDestroyPipelineLayout)                                          \
    X(vkCreateCommandPool)                                              \
    X(vkDestroyCommandPool)                                             \
    X(vkAllocateCommandBuffers)                                         \
    X(vkBeginCommandBuffer)                                             \
    X(vkEndCommandBuffer)                                               \
    X(vkResetCommandBuffer)                                             \
    X(vkQueueSubmit)                                                    \
    X(vkCreateFence)                                                    \
    X(vkDestroyFence)                                                   \
    X(vkWaitForFences)                                                  \
    X(vkResetFences)                                                    \
    X(vkCmdPipelineBarrier)                                             \
    X(vkCmdCopyBuffer)                                                  \
    X(vkCmdFillBuffer)                                                  \
    X(vkCmdBindPipeline)                                                \
    X(vkCmdBindDescriptorSets)                                          \
    X(vkCmdPushConstants)                                               \
    X(vkCmdCopyImageToBuffer)                                           \
    X(vkCmdClearColorImage)                                             \
    X(vkCreateSemaphore)                                                \
    X(vkDestroySemaphore)                                               \
    X(vkGetDeviceQueue)                                                 \
    X(vkCmdCopyBufferToImage)                                           \
    X(vkCmdBlitImage)                                                   \
    X(vkCreateComputePipelines)                                         \
    X(vkCmdDispatch)                                                    \
    X(vkGetBufferDeviceAddressKHR)

// RT 专用入口（VK_KHR_acceleration_structure / VK_KHR_ray_tracing_pipeline）
#define VOXVK_RT_FUNC_LIST(X)                                           \
    X(vkCreateAccelerationStructureKHR)                                 \
    X(vkDestroyAccelerationStructureKHR)                                \
    X(vkGetAccelerationStructureBuildSizesKHR)                          \
    X(vkCmdBuildAccelerationStructuresKHR)                              \
    X(vkGetAccelerationStructureDeviceAddressKHR)                       \
    X(vkCreateRayTracingPipelinesKHR)                                   \
    X(vkGetRayTracingShaderGroupHandlesKHR)                             \
    X(vkCmdTraceRaysKHR)                                                \
    X(vkCmdSetRayTracingPipelineStackSizeKHR)                           \
    X(vkGetRayTracingCaptureReplayShaderGroupHandlesKHR)

struct VoxVkDeviceCtx
{
    // ---- 身份 ----
    VkInstance       instance        = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice  = VK_NULL_HANDLE;
    VkDevice         device          = VK_NULL_HANDLE;
    VkQueue          graphicsQueue   = VK_NULL_HANDLE;
    uint32_t         queueFamilyIndex = 0;
    PFN_vkGetInstanceProcAddr gipa   = nullptr;
    PFN_vkGetDeviceProcAddr   gdpa   = nullptr;

    // ---- RT 能力（vkGetPhysicalDeviceProperties2 填充）----
    uint32_t shaderGroupHandleSize        = 0;
    uint32_t shaderGroupHandleAlignment   = 0;
    uint32_t shaderGroupBaseAlignment     = 0;
    uint32_t maxRayRecursionDepth         = 0;
    uint64_t minAccelScratchOffsetAlign   = 256;
    uint32_t maxGeometryCount             = 0;
    uint32_t maxInstanceCount             = 0;

    // ---- 设备级内存属性（分配助手用）----
    uint32_t deviceLocalMemoryType = 0;
    uint32_t hostVisibleMemoryType = 0;

    bool     ready = false;   // 全部指针与 RT 扩展就绪

    // ---- 入口指针 ----
#define VOXVK_DECL_FN(name) PFN_##name name = nullptr;
    VOXVK_DEVICE_FUNC_LIST(VOXVK_DECL_FN)
    VOXVK_RT_FUNC_LIST(VOXVK_DECL_FN)
#undef VOXVK_DECL_FN
};

// 全局上下文（拦截层填充；其余模块只读）。
VoxVkDeviceCtx* VoxVk_Device();

// 是否成功开出了 RT 能力。false 时上层必须把 RT_GetState 置 RT_STATE_INIT_FAILED。
bool VoxVk_RtAvailable();

// 挂钩子。由 UnityPluginLoad 调用；内部完成 InterceptInitialization。
// 返回 false = 拿不到 IUnityGraphicsVulkanV2 或拦截被拒（进程不在 Vulkan 图形 API 上时也返回 false）。
bool VoxVk_InstallHook(IUnityInterfaces* interfaces);

// 卸载：只清指针，VkDevice 归 Unity 所有，绝不 destroy。
void VoxVk_RemoveHook();
