/*
 * runtime/d3d9_bridge/vulkan_adreno_backend.h
 *
 * Native Android Vulkan 1.3/1.4 D3D9 backend header tailored for Qualcomm
 * Snapdragon 8 Elite Gen 5 (SM8850P) / Adreno 840 (driver 0.842.31+).
 *
 * Architecture:
 *   - Dynamic Vulkan symbol resolution (stock libvulkan.so via vkGetInstanceProcAddr)
 *   - Dedicated QF[1] async DMA transfer queue + timeline semaphore uploader
 *   - Explicit memory tiering: Device-Local, Write-Combined rings (FrameRing/ConstRing),
 *     Host-Cached readbacks, and VK_QCOM_tile_memory_heap (Heap[2] Type[10] transient MRT)
 *   - VK_KHR_dynamic_rendering_local_read support for single-submit G-Buffer fusion
 *   - Non-blocking async PSO compilation (VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT)
 *     on 3 background threads pinned to Oryon Perf cores (CPU 0..3) + persistent VkPipelineCache
 *   - Built-in SPIR-V 1.5 helper shaders (RHW, Blit, StretchRect, 5-tap mobile SGSR v1)
 *   - ANativeWindow swapchain capped at max(minImageCount, 3) with <20 ms hot-recreate
 */
#ifndef GTA4_VULKAN_ADRENO_BACKEND_H
#define GTA4_VULKAN_ADRENO_BACKEND_H

#ifdef GTA4_ENABLE_VULKAN_BACKEND

#include "d3d9_backend.h"
#include "vulkan_shader_spv.h"
#include "e09_cpu_recording.h"

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES 1
#endif
#ifdef __ANDROID__
#ifndef VK_USE_PLATFORM_ANDROID_KHR
#define VK_USE_PLATFORM_ANDROID_KHR 1
#endif
#include <android/native_window.h>
extern "C" __attribute__((weak)) ANativeWindow *gta4_android_acquire_native_window(uint32_t *out_gen);
#else
struct ANativeWindow;
#endif
#include <vulkan/vulkan.h>
#ifdef __ANDROID__
#include <vulkan/vulkan_android.h>
#endif

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/* ============================================================================
 * Khronos Vulkan 1.4 / QCOM Extensions absent from NDK VK_HEADER_VERSION 275
 * (exact numeric values verified against DXVK Khronos vulkan_core.h)
 * ============================================================================ */
#ifndef VK_KHR_dynamic_rendering_local_read
#define VK_KHR_dynamic_rendering_local_read 1
#define VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME "VK_KHR_dynamic_rendering_local_read"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES (static_cast<VkStructureType>(1000232000))
#define VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO                    (static_cast<VkStructureType>(1000232001))
#define VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO                 (static_cast<VkStructureType>(1000232002))
#define VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ                                    (static_cast<VkImageLayout>(1000232000))
typedef struct VkPhysicalDeviceDynamicRenderingLocalReadFeatures {
    VkStructureType sType;
    void           *pNext;
    VkBool32        dynamicRenderingLocalRead;
} VkPhysicalDeviceDynamicRenderingLocalReadFeatures;
typedef struct VkRenderingAttachmentLocationInfo {
    VkStructureType sType;
    const void     *pNext;
    uint32_t        colorAttachmentCount;
    const uint32_t *pColorAttachmentLocations;
} VkRenderingAttachmentLocationInfo;
typedef struct VkRenderingInputAttachmentIndexInfo {
    VkStructureType sType;
    const void     *pNext;
    uint32_t        colorAttachmentCount;
    const uint32_t *pColorInputAttachmentIndices;
    const uint32_t *pDepthInputAttachmentIndex;
    const uint32_t *pStencilInputAttachmentIndex;
} VkRenderingInputAttachmentIndexInfo;
typedef void (VKAPI_PTR *PFN_vkCmdSetRenderingAttachmentLocationsKHR)(
    VkCommandBuffer, const VkRenderingAttachmentLocationInfo *);
typedef void (VKAPI_PTR *PFN_vkCmdSetRenderingInputAttachmentIndicesKHR)(
    VkCommandBuffer, const VkRenderingInputAttachmentIndexInfo *);
#endif

template <typename T>
inline void gta4_vk_set_color_input_indices(T &info, const uint32_t *indices) {
    if constexpr (requires { info.pColorAttachmentInputIndices = indices; }) {
        info.pColorAttachmentInputIndices = indices;
    } else if constexpr (requires { info.pColorInputAttachmentIndices = indices; }) {
        info.pColorInputAttachmentIndices = indices;
    }
}

#ifndef VK_QCOM_tile_memory_heap
#define VK_QCOM_tile_memory_heap 1
#define VK_QCOM_TILE_MEMORY_HEAP_EXTENSION_NAME "VK_QCOM_tile_memory_heap"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_FEATURES_QCOM   (static_cast<VkStructureType>(1000547000))
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_PROPERTIES_QCOM (static_cast<VkStructureType>(1000547001))
#define VK_STRUCTURE_TYPE_TILE_MEMORY_REQUIREMENTS_QCOM                    (static_cast<VkStructureType>(1000547002))
#define VK_STRUCTURE_TYPE_TILE_MEMORY_BIND_INFO_QCOM                       (static_cast<VkStructureType>(1000547003))
#define VK_STRUCTURE_TYPE_TILE_MEMORY_SIZE_INFO_QCOM                       (static_cast<VkStructureType>(1000547004))
#define VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM                                (static_cast<VkImageUsageFlags>(0x08000000u))
#define VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM                                (static_cast<VkMemoryHeapFlags>(0x00000008u))
#define VK_BUFFER_USAGE_TILE_MEMORY_BIT_QCOM                               (static_cast<VkBufferUsageFlags>(0x08000000u))
typedef struct VkPhysicalDeviceTileMemoryHeapFeaturesQCOM {
    VkStructureType sType;
    void           *pNext;
    VkBool32        tileMemoryHeap;
} VkPhysicalDeviceTileMemoryHeapFeaturesQCOM;
typedef struct VkPhysicalDeviceTileMemoryHeapPropertiesQCOM {
    VkStructureType sType;
    void           *pNext;
    VkBool32        queueSubmitBoundary;
    VkBool32        tileBufferTransfers;
} VkPhysicalDeviceTileMemoryHeapPropertiesQCOM;
typedef struct VkTileMemoryBindInfoQCOM {
    VkStructureType sType;
    const void     *pNext;
    VkDeviceMemory  memory;
} VkTileMemoryBindInfoQCOM;
typedef struct VkTileMemoryRequirementsQCOM {
    VkStructureType sType;
    void           *pNext;
    VkDeviceSize    size;
    VkDeviceSize    alignment;
} VkTileMemoryRequirementsQCOM;
typedef struct VkTileMemorySizeInfoQCOM {
    VkStructureType sType;
    const void     *pNext;
    VkDeviceSize    size;
} VkTileMemorySizeInfoQCOM;
typedef void (VKAPI_PTR *PFN_vkCmdBindTileMemoryQCOM)(
    VkCommandBuffer, const VkTileMemoryBindInfoQCOM *);
#endif

#ifndef VK_QCOM_tile_properties
#define VK_QCOM_tile_properties 1
#define VK_QCOM_TILE_PROPERTIES_EXTENSION_NAME "VK_QCOM_tile_properties"
typedef struct VkPhysicalDeviceTilePropertiesFeaturesQCOM {
    VkStructureType sType;
    void           *pNext;
    VkBool32        tileProperties;
} VkPhysicalDeviceTilePropertiesFeaturesQCOM;
typedef struct VkTilePropertiesQCOM {
    VkStructureType sType;
    void           *pNext;
    VkExtent3D      tileSize;
    VkExtent2D      apronSize;
    VkOffset2D      origin;
} VkTilePropertiesQCOM;
#endif
#ifndef VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_PROPERTIES_FEATURES_QCOM
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_PROPERTIES_FEATURES_QCOM (static_cast<VkStructureType>(1000484000))
#endif
#ifndef VK_STRUCTURE_TYPE_TILE_PROPERTIES_QCOM
#define VK_STRUCTURE_TYPE_TILE_PROPERTIES_QCOM                          (static_cast<VkStructureType>(1000484001))
#endif

#ifndef VK_QCOM_tile_shading
#define VK_QCOM_tile_shading 1
#define VK_QCOM_TILE_SHADING_EXTENSION_NAME "VK_QCOM_tile_shading"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_SHADING_FEATURES_QCOM   (static_cast<VkStructureType>(1000309000))
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_SHADING_PROPERTIES_QCOM (static_cast<VkStructureType>(1000309001))
typedef struct VkPhysicalDeviceTileShadingFeaturesQCOM {
    VkStructureType sType;
    void           *pNext;
    VkBool32        tileShading;
    VkBool32        tileShadingFragmentStage;
    VkBool32        tileShadingColorAttachments;
    VkBool32        tileShadingDepthAttachments;
    VkBool32        tileShadingStencilAttachments;
    VkBool32        tileShadingInputAttachments;
    VkBool32        tileShadingSampledAttachments;
    VkBool32        tileShadingPerTileDraw;
    VkBool32        tileShadingPerTileDispatch;
    VkBool32        tileShadingDispatchTile;
    VkBool32        tileShadingApron;
    VkBool32        tileShadingAnisotropicApron;
    VkBool32        tileShadingAtomicOps;
    VkBool32        tileShadingImageProcessing;
} VkPhysicalDeviceTileShadingFeaturesQCOM;
typedef struct VkPhysicalDeviceTileShadingPropertiesQCOM {
    VkStructureType sType;
    void           *pNext;
    uint32_t        maxApronSize;
    VkBool32        preferNonCoherent;
    VkExtent2D      tileGranularity;
    VkExtent2D      maxTileShadingRate;
} VkPhysicalDeviceTileShadingPropertiesQCOM;
#endif
#ifndef VK_STRUCTURE_TYPE_RENDER_PASS_TILE_SHADING_CREATE_INFO_QCOM
#define VK_STRUCTURE_TYPE_RENDER_PASS_TILE_SHADING_CREATE_INFO_QCOM    (static_cast<VkStructureType>(1000309002))
#define VK_STRUCTURE_TYPE_PER_TILE_BEGIN_INFO_QCOM                     (static_cast<VkStructureType>(1000309003))
#define VK_STRUCTURE_TYPE_PER_TILE_END_INFO_QCOM                       (static_cast<VkStructureType>(1000309004))
#define VK_STRUCTURE_TYPE_DISPATCH_TILE_INFO_QCOM                      (static_cast<VkStructureType>(1000309005))
typedef VkFlags VkTileShadingRenderPassFlagsQCOM;
static constexpr VkTileShadingRenderPassFlagsQCOM VK_TILE_SHADING_RENDER_PASS_ENABLE_BIT_QCOM = 0x00000001u;
static constexpr VkTileShadingRenderPassFlagsQCOM VK_TILE_SHADING_RENDER_PASS_PER_TILE_EXECUTION_BIT_QCOM = 0x00000002u;
typedef struct VkRenderPassTileShadingCreateInfoQCOM {
    VkStructureType                  sType;
    const void                      *pNext;
    VkTileShadingRenderPassFlagsQCOM flags;
    VkExtent2D                       tileApronSize;
} VkRenderPassTileShadingCreateInfoQCOM;
typedef struct VkPerTileBeginInfoQCOM {
    VkStructureType sType;
    const void     *pNext;
} VkPerTileBeginInfoQCOM;
typedef struct VkPerTileEndInfoQCOM {
    VkStructureType sType;
    const void     *pNext;
} VkPerTileEndInfoQCOM;
typedef struct VkDispatchTileInfoQCOM {
    VkStructureType sType;
    const void     *pNext;
} VkDispatchTileInfoQCOM;
typedef void (VKAPI_PTR *PFN_vkCmdBeginPerTileExecutionQCOM)(
    VkCommandBuffer, const VkPerTileBeginInfoQCOM *);
typedef void (VKAPI_PTR *PFN_vkCmdEndPerTileExecutionQCOM)(
    VkCommandBuffer, const VkPerTileEndInfoQCOM *);
typedef void (VKAPI_PTR *PFN_vkCmdDispatchTileQCOM)(
    VkCommandBuffer, const VkDispatchTileInfoQCOM *);
#endif

#ifndef VK_KHR_maintenance5
#define VK_KHR_maintenance5 1
#define VK_KHR_MAINTENANCE_5_EXTENSION_NAME "VK_KHR_maintenance5"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR (static_cast<VkStructureType>(1000470000))
typedef struct VkPhysicalDeviceMaintenance5FeaturesKHR {
    VkStructureType sType;
    void           *pNext;
    VkBool32        maintenance5;
} VkPhysicalDeviceMaintenance5FeaturesKHR;
#endif

/* E03: Android 16 low-latency FIFO_LATEST_READY present mode (KHR & EXT share enum/sType 1000361000) */
#ifndef VK_KHR_present_mode_fifo_latest_ready
#define VK_KHR_present_mode_fifo_latest_ready 1
#define VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME "VK_KHR_present_mode_fifo_latest_ready"
#define VK_PRESENT_MODE_FIFO_LATEST_READY_KHR (static_cast<VkPresentModeKHR>(1000361000))
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR (static_cast<VkStructureType>(1000361000))
typedef struct VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR {
    VkStructureType sType;
    void           *pNext;
    VkBool32        presentModeFifoLatestReady;
} VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR;
#endif
#ifndef VK_EXT_present_mode_fifo_latest_ready
#define VK_EXT_present_mode_fifo_latest_ready 1
#define VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME "VK_EXT_present_mode_fifo_latest_ready"
#define VK_PRESENT_MODE_FIFO_LATEST_READY_EXT (static_cast<VkPresentModeKHR>(1000361000))
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_EXT (static_cast<VkStructureType>(1000361000))
typedef struct VkPhysicalDevicePresentModeFifoLatestReadyFeaturesEXT {
    VkStructureType sType;
    void           *pNext;
    VkBool32        presentModeFifoLatestReady;
} VkPhysicalDevicePresentModeFifoLatestReadyFeaturesEXT;
#endif

#ifndef VK_EXT_validation_features
#define VK_EXT_validation_features 1
#define VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME "VK_EXT_validation_features"
#define VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT (static_cast<VkStructureType>(1000247000))
typedef enum VkValidationFeatureEnableEXT {
    VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_EXT = 0,
    VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_RESERVE_BINDING_SLOT_EXT = 1,
    VK_VALIDATION_FEATURE_ENABLE_BEST_PRACTICES_EXT = 2,
    VK_VALIDATION_FEATURE_ENABLE_DEBUG_PRINTF_EXT = 3,
    VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT = 4,
} VkValidationFeatureEnableEXT;
typedef enum VkValidationFeatureDisableEXT {
    VK_VALIDATION_FEATURE_DISABLE_ALL_EXT = 0,
} VkValidationFeatureDisableEXT;
typedef struct VkValidationFeaturesEXT {
    VkStructureType                      sType;
    const void                          *pNext;
    uint32_t                             enabledValidationFeatureCount;
    const VkValidationFeatureEnableEXT  *pEnabledValidationFeatures;
    uint32_t                             disabledValidationFeatureCount;
    const VkValidationFeatureDisableEXT *pDisabledValidationFeatures;
} VkValidationFeaturesEXT;
#endif

namespace gta4::vk {

static constexpr uint32_t kFrameSlots          = 3u;
static constexpr uint32_t kAcquireSemSlots     = 12u;
static constexpr uint32_t kVvlSeenIdSlots      = 64u;
static constexpr uint32_t kOccQueryPoolCap     = 4096u;
static constexpr VkDeviceSize kFrameRingSz     = 64ull * 1024ull * 1024ull;
static constexpr VkDeviceSize kConstRingSz     = 64ull * 1024ull * 1024ull;
static constexpr VkDeviceSize kDmaRingSz       = 64ull * 1024ull * 1024ull;
static constexpr VkDeviceSize kImgUploadRingSz = 48ull * 1024ull * 1024ull;
static constexpr uint32_t kDmaCmdSlots         = 8u;
static constexpr uint32_t kPsoWorkerThreads    = 3u;

/* Dynamic Vulkan entrypoint table (zero hard symbol dependencies) */
struct VkAdrenoDispatch {
    void *vulkan_so = nullptr;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vkGetDeviceProcAddr   gdpa = nullptr;

    /* Global */
    PFN_vkCreateInstance                       CreateInstance = nullptr;
    PFN_vkEnumerateInstanceLayerProperties     EnumerateInstanceLayerProperties = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties = nullptr;

    /* Instance */
    PFN_vkDestroyInstance                      DestroyInstance = nullptr;
    PFN_vkCreateDebugUtilsMessengerEXT         CreateDebugUtilsMessengerEXT = nullptr;
    PFN_vkDestroyDebugUtilsMessengerEXT        DestroyDebugUtilsMessengerEXT = nullptr;
    PFN_vkSubmitDebugUtilsMessageEXT           SubmitDebugUtilsMessageEXT = nullptr;
    PFN_vkEnumeratePhysicalDevices       EnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties    GetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceProperties2   GetPhysicalDeviceProperties2 = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2     GetPhysicalDeviceFeatures2 = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties2 GetPhysicalDeviceFormatProperties2 = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties = nullptr;
    PFN_vkCreateDevice                   CreateDevice = nullptr;
    PFN_vkDestroySurfaceKHR              DestroySurfaceKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR      GetPhysicalDeviceSurfaceSupportKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR GetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR      GetPhysicalDeviceSurfaceFormatsKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR GetPhysicalDeviceSurfacePresentModesKHR = nullptr;
#ifdef __ANDROID__
    PFN_vkCreateAndroidSurfaceKHR        CreateAndroidSurfaceKHR = nullptr;
#endif

    /* Device */
    PFN_vkDestroyDevice                  DestroyDevice = nullptr;
    PFN_vkGetDeviceQueue                 GetDeviceQueue = nullptr;
    PFN_vkDeviceWaitIdle                 DeviceWaitIdle = nullptr;
    PFN_vkQueueSubmit                    QueueSubmit = nullptr;
    PFN_vkQueueWaitIdle                  QueueWaitIdle = nullptr;
    PFN_vkQueuePresentKHR                QueuePresentKHR = nullptr;
    PFN_vkAllocateMemory                 AllocateMemory = nullptr;
    PFN_vkFreeMemory                     FreeMemory = nullptr;
    PFN_vkMapMemory                      MapMemory = nullptr;
    PFN_vkUnmapMemory                    UnmapMemory = nullptr;
    PFN_vkFlushMappedMemoryRanges        FlushMappedMemoryRanges = nullptr;
    PFN_vkInvalidateMappedMemoryRanges   InvalidateMappedMemoryRanges = nullptr;
    PFN_vkCreateBuffer                   CreateBuffer = nullptr;
    PFN_vkDestroyBuffer                  DestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements    GetBufferMemoryRequirements = nullptr;
    PFN_vkBindBufferMemory               BindBufferMemory = nullptr;
    PFN_vkGetBufferDeviceAddress         GetBufferDeviceAddress = nullptr;
    PFN_vkCreateImage                    CreateImage = nullptr;
    PFN_vkDestroyImage                   DestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements     GetImageMemoryRequirements = nullptr;
    PFN_vkGetImageMemoryRequirements2    GetImageMemoryRequirements2 = nullptr;
    PFN_vkBindImageMemory                BindImageMemory = nullptr;
    PFN_vkCreateImageView                CreateImageView = nullptr;
    PFN_vkDestroyImageView               DestroyImageView = nullptr;
    PFN_vkCreateSampler                  CreateSampler = nullptr;
    PFN_vkDestroySampler                 DestroySampler = nullptr;
    PFN_vkCreateShaderModule             CreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule            DestroyShaderModule = nullptr;
    PFN_vkCreateDescriptorSetLayout      CreateDescriptorSetLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout     DestroyDescriptorSetLayout = nullptr;
    PFN_vkCreateDescriptorPool           CreateDescriptorPool = nullptr;
    PFN_vkDestroyDescriptorPool          DestroyDescriptorPool = nullptr;
    PFN_vkResetDescriptorPool            ResetDescriptorPool = nullptr;
    PFN_vkAllocateDescriptorSets         AllocateDescriptorSets = nullptr;
    PFN_vkUpdateDescriptorSets           UpdateDescriptorSets = nullptr;
    PFN_vkCreatePipelineLayout           CreatePipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout          DestroyPipelineLayout = nullptr;
    PFN_vkCreatePipelineCache            CreatePipelineCache = nullptr;
    PFN_vkDestroyPipelineCache           DestroyPipelineCache = nullptr;
    PFN_vkGetPipelineCacheData           GetPipelineCacheData = nullptr;
    PFN_vkCreateGraphicsPipelines        CreateGraphicsPipelines = nullptr;
    PFN_vkCreateComputePipelines         CreateComputePipelines = nullptr;
    PFN_vkDestroyPipeline                DestroyPipeline = nullptr;
    PFN_vkCreateCommandPool              CreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool             DestroyCommandPool = nullptr;
    PFN_vkResetCommandPool               ResetCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers         AllocateCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer             BeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer               EndCommandBuffer = nullptr;
    PFN_vkCreateFence                    CreateFence = nullptr;
    PFN_vkDestroyFence                   DestroyFence = nullptr;
    PFN_vkWaitForFences                  WaitForFences = nullptr;
    PFN_vkResetFences                    ResetFences = nullptr;
    PFN_vkCreateSemaphore                CreateSemaphore = nullptr;
    PFN_vkDestroySemaphore               DestroySemaphore = nullptr;
    PFN_vkWaitSemaphores                 WaitSemaphores = nullptr;
    PFN_vkGetSemaphoreCounterValue       GetSemaphoreCounterValue = nullptr;
    PFN_vkCreateEvent                    CreateEvent = nullptr;
    PFN_vkDestroyEvent                   DestroyEvent = nullptr;
    PFN_vkSetEvent                       SetEvent = nullptr;
    PFN_vkResetEvent                     ResetEvent = nullptr;
    PFN_vkGetEventStatus                 GetEventStatus = nullptr;
    PFN_vkCreateQueryPool                CreateQueryPool = nullptr;
    PFN_vkDestroyQueryPool               DestroyQueryPool = nullptr;
    PFN_vkResetQueryPool                 ResetQueryPool = nullptr;
    PFN_vkGetQueryPoolResults            GetQueryPoolResults = nullptr;
    PFN_vkCreateSwapchainKHR             CreateSwapchainKHR = nullptr;
    PFN_vkDestroySwapchainKHR            DestroySwapchainKHR = nullptr;
    PFN_vkGetSwapchainImagesKHR          GetSwapchainImagesKHR = nullptr;
    PFN_vkAcquireNextImageKHR            AcquireNextImageKHR = nullptr;

    /* Commands */
    PFN_vkCmdBeginRendering              CmdBeginRendering = nullptr;
    PFN_vkCmdEndRendering                CmdEndRendering = nullptr;
    PFN_vkCmdPipelineBarrier             CmdPipelineBarrier = nullptr;
    PFN_vkCmdPipelineBarrier2            CmdPipelineBarrier2 = nullptr;
    PFN_vkCmdBindPipeline                CmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets          CmdBindDescriptorSets = nullptr;
    PFN_vkCmdPushConstants               CmdPushConstants = nullptr;
    PFN_vkCmdDispatch                    CmdDispatch = nullptr;
    PFN_vkCmdSetViewport                 CmdSetViewport = nullptr;
    PFN_vkCmdSetScissor                  CmdSetScissor = nullptr;
    PFN_vkCmdSetCullMode                 CmdSetCullMode = nullptr;
    PFN_vkCmdSetFrontFace                CmdSetFrontFace = nullptr;
    PFN_vkCmdSetDepthTestEnable          CmdSetDepthTestEnable = nullptr;
    PFN_vkCmdSetDepthWriteEnable         CmdSetDepthWriteEnable = nullptr;
    PFN_vkCmdSetDepthCompareOp           CmdSetDepthCompareOp = nullptr;
    PFN_vkCmdSetStencilTestEnable        CmdSetStencilTestEnable = nullptr;
    PFN_vkCmdSetStencilCompareMask       CmdSetStencilCompareMask = nullptr;
    PFN_vkCmdSetStencilWriteMask         CmdSetStencilWriteMask = nullptr;
    PFN_vkCmdSetStencilReference         CmdSetStencilReference = nullptr;
    PFN_vkCmdSetStencilOp                CmdSetStencilOp = nullptr;
    PFN_vkCmdSetDepthBias                CmdSetDepthBias = nullptr;
    PFN_vkCmdSetBlendConstants           CmdSetBlendConstants = nullptr;
    PFN_vkCmdBindVertexBuffers           CmdBindVertexBuffers = nullptr;
    PFN_vkCmdBindIndexBuffer             CmdBindIndexBuffer = nullptr;
    PFN_vkCmdDraw                        CmdDraw = nullptr;
    PFN_vkCmdDrawIndexed                 CmdDrawIndexed = nullptr;
    PFN_vkCmdCopyBuffer                  CmdCopyBuffer = nullptr;
    PFN_vkCmdFillBuffer                  CmdFillBuffer = nullptr;
    PFN_vkCmdCopyImage                   CmdCopyImage = nullptr;
    PFN_vkCmdCopyBufferToImage           CmdCopyBufferToImage = nullptr;
    PFN_vkCmdCopyImageToBuffer           CmdCopyImageToBuffer = nullptr;
    PFN_vkCmdBlitImage                   CmdBlitImage = nullptr;
    PFN_vkCmdBlitImage2                  CmdBlitImage2 = nullptr;
    PFN_vkCmdClearColorImage             CmdClearColorImage = nullptr;
    PFN_vkCmdClearDepthStencilImage      CmdClearDepthStencilImage = nullptr;
    PFN_vkCmdClearAttachments            CmdClearAttachments = nullptr;
    PFN_vkCmdBeginQuery                  CmdBeginQuery = nullptr;
    PFN_vkCmdEndQuery                    CmdEndQuery = nullptr;
    PFN_vkCmdResetQueryPool              CmdResetQueryPool = nullptr;
    PFN_vkCmdWriteTimestamp              CmdWriteTimestamp = nullptr;
    PFN_vkCmdWriteTimestamp2             CmdWriteTimestamp2 = nullptr;
    PFN_vkCmdSetEvent                    CmdSetEvent = nullptr;
    PFN_vkCmdResetEvent                  CmdResetEvent = nullptr;
    PFN_vkCmdWaitEvents                  CmdWaitEvents = nullptr;

    /* Optional Vulkan 1.4 / QCOM / GOOGLE / E05 FSR4 extensions */
    PFN_vkCmdSetRenderingAttachmentLocationsKHR    CmdSetRenderingAttachmentLocations = nullptr;
    PFN_vkCmdSetRenderingInputAttachmentIndicesKHR CmdSetRenderingInputAttachmentIndices = nullptr;
    PFN_vkCmdBindTileMemoryQCOM                    CmdBindTileMemoryQCOM = nullptr;
    PFN_vkCmdBeginPerTileExecutionQCOM             CmdBeginPerTileExecutionQCOM = nullptr;
    PFN_vkCmdEndPerTileExecutionQCOM               CmdEndPerTileExecutionQCOM = nullptr;
    PFN_vkCmdDispatchTileQCOM                      CmdDispatchTileQCOM = nullptr;
    PFN_vkGetRefreshCycleDurationGOOGLE            GetRefreshCycleDurationGOOGLE = nullptr;
    PFN_vkGetPastPresentationTimingGOOGLE          GetPastPresentationTimingGOOGLE = nullptr;
    PFN_vkGetDescriptorSetLayoutSizeEXT            GetDescriptorSetLayoutSizeEXT = nullptr;
    PFN_vkGetDescriptorSetLayoutBindingOffsetEXT   GetDescriptorSetLayoutBindingOffsetEXT = nullptr;
    PFN_vkGetDescriptorEXT                         GetDescriptorEXT = nullptr;
    PFN_vkCmdBindDescriptorBuffersEXT              CmdBindDescriptorBuffersEXT = nullptr;
    PFN_vkCmdSetDescriptorBufferOffsetsEXT         CmdSetDescriptorBufferOffsetsEXT = nullptr;
    PFN_vkCmdBindDescriptorBufferEmbeddedSamplersEXT CmdBindDescriptorBufferEmbeddedSamplersEXT = nullptr;
#ifdef __ANDROID__
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID GetAndroidHardwareBufferPropertiesANDROID = nullptr;
#endif
};

struct VkFormatInfo {
    VkFormat            vk_fmt      = VK_FORMAT_UNDEFINED;
    VkFormat            srgb_fmt    = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags  aspect      = VK_IMAGE_ASPECT_COLOR_BIT;
    VkComponentMapping  swizzle     = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                       VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    uint32_t            block_w     = 1u;
    uint32_t            block_h     = 1u;
    uint32_t            block_bytes = 4u;
    bool                is_depth    = false;
    bool                is_stencil  = false;
    bool                is_bc       = false;
};

VkFormatInfo map_d3d9_format(uint32_t d3d_fmt);

enum VkSlabPoolId : uint32_t {
    kSlabPoolDlBuf     = 0u, /* 32 MiB DeviceLocal linear buffer slabs */
    kSlabPoolWcBuf     = 1u, /* 16 MiB HostVisible+Coherent WC persistently-mapped buffer slabs */
    kSlabPoolDlImg     = 2u, /* 64 MiB DeviceLocal optimal image slabs */
    kSlabPoolCount     = 3u,
    kSlabPoolDedicated = UINT32_MAX
};

struct VkSubAlloc {
    VkDeviceMemory memory     = VK_NULL_HANDLE;
    VkBuffer       shared_buf = VK_NULL_HANDLE;
    VkDeviceSize   offset     = 0;
    VkDeviceSize   size       = 0;
    uint8_t       *mapped     = nullptr;
    uint32_t       pool_id    = kSlabPoolDedicated;
    uint32_t       slab_id    = UINT32_MAX;
    bool           owns_buf   = false;
};

struct VkFreeSpan {
    VkDeviceSize offset = 0;
    VkDeviceSize size   = 0;
};

struct VkMemSlab {
    VkDeviceMemory          memory     = VK_NULL_HANDLE;
    VkBuffer                shared_buf = VK_NULL_HANDLE;
    VkDeviceSize            size       = 0;
    uint8_t                *mapped     = nullptr;
    uint32_t                mem_type   = UINT32_MAX;
    std::vector<VkFreeSpan> free_spans;
};

struct VkLinearRing {
    VkBuffer        buffer = VK_NULL_HANDLE;
    VkDeviceMemory  memory = VK_NULL_HANDLE;
    uint8_t        *mapped = nullptr;
    VkDeviceSize    size   = 0;
    VkDeviceSize    head   = 0;
    VkDeviceAddress bda    = 0ull;

    void reset() { head = 0; }
    bool alloc(VkDeviceSize bytes, VkDeviceSize align, VkDeviceSize *out_off, uint8_t **out_ptr);
};

struct DmaInFlightSpan {
    VkDeviceSize end_off = 0ull;
    uint64_t     sig_val = 0ull;
};

struct VkAdrenoFrameSlice {
    VkCommandPool    cmd_pool        = VK_NULL_HANDLE;
    VkCommandBuffer  cmd_buf         = VK_NULL_HANDLE;
    VkCommandBuffer  pre_cmd         = VK_NULL_HANDLE;
    VkCommandBuffer  fg_cmd_buf      = VK_NULL_HANDLE;
    bool             pre_cmd_active  = false;
    uint64_t         wait_dma_val    = 0ull;
    VkFence          fence           = VK_NULL_HANDLE;
    VkFence          fg_sub1_fence   = VK_NULL_HANDLE;
    VkSemaphore      image_acq_sem   = VK_NULL_HANDLE;
    VkSemaphore      render_done_sem = VK_NULL_HANDLE;
    VkSemaphore      fg_chain_sem    = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool       = VK_NULL_HANDLE;
    VkQueryPool      ts_pool         = VK_NULL_HANDLE;
    VkQueryPool      occ_pool        = VK_NULL_HANDLE;
    uint32_t         occ_used        = 0u;
    uint32_t         occ_reset_cap   = 0u;
    uint64_t         occ_epoch       = 0ull;
    VkLinearRing     frame_ring;
    VkLinearRing     const_ring;
    VkLinearRing     desc_res_ring;
    VkLinearRing     desc_set1_ring;
    VkDeviceSize     desc_set0_head  = 0ull;
    uint32_t         desc_set1_used  = 0u;
    bool             submitted       = false;
    bool             ts_valid        = false;
    bool             ts_gbuf_valid   = false;
    bool             ts_upscale_valid = false;
    bool             ts_fg_valid     = false;
    bool             ts_fg2_valid    = false;
    bool             ts_npu_valid    = false;
};

struct VkAdrenoShader {
    uint64_t       hash64         = 0;
    bool           is_ps          = false;
    uint32_t       ubo_vec4_count = 1u;
    uint32_t       sampler_mask   = 0u;
    uint32_t       cube_sampler_mask = 0u;
    uint32_t       vol_sampler_mask  = 0u;
    uint32_t       vs_out_loc     = 0u;
    uint32_t       ps_in_loc      = 0u;
    bool           writes_depth   = false;
    bool           stripped_depth = false;
    bool           uses_psize     = false;
    uint8_t        vs_in_usage[16]{};
    uint8_t        vs_in_uindex[16]{};
    uint32_t       vs_in_mask     = 0u;
    uint32_t       local_vpos_samp_mask = 0u;
    uint16_t       vpos_uv_scale_reg[16]{};
    uint8_t        vpos_uv_scale_cx[16]{};
    uint8_t        vpos_uv_scale_cy[16]{};
    uint8_t        direct_uv_loc[16]{};
    uint32_t       vs_screen_uv_loc_mask = 0u;
    VkShaderModule module         = VK_NULL_HANDLE;
    bool           is_global_cached = false;
};

struct G4SpvKey {
    uint64_t bytecode_hash64 = 0ull;
    uint64_t variant_vkey    = 0ull;
    uint32_t is_ps           = 0u;
    uint32_t pad             = 0u;
    bool operator==(const G4SpvKey &o) const {
        return bytecode_hash64 == o.bytecode_hash64 &&
               variant_vkey == o.variant_vkey &&
               is_ps == o.is_ps;
    }
};
struct G4SpvKeyHash {
    size_t operator()(const G4SpvKey &k) const {
        uint64_t h = k.bytecode_hash64 ^ (k.variant_vkey * 0x9e3779b97f4a7c15ULL);
        h ^= (static_cast<uint64_t>(k.is_ps) * 0xbf58476d1ce4e5b9ULL);
        h ^= (h >> 30);
        return static_cast<size_t>(h);
    }
};

struct G4SpvMeta {
    uint32_t ubo_vec4_count = 1u;
    uint32_t sampler_mask = 0u;
    uint32_t cube_sampler_mask = 0u;
    uint32_t vol_sampler_mask = 0u;
    uint32_t vs_out_loc = 0u;
    uint32_t ps_in_loc = 0u;
    uint32_t vs_in_mask = 0u;
    uint32_t local_vpos_samp_mask = 0u;
    uint32_t vs_screen_uv_loc_mask = 0u;
    uint16_t vpos_uv_scale_reg[16]{};
    uint8_t  vpos_uv_scale_cx[16]{};
    uint8_t  vpos_uv_scale_cy[16]{};
    uint8_t  direct_uv_loc[16]{};
    uint8_t  vs_in_usage[16]{};
    uint8_t  vs_in_uindex[16]{};
    uint8_t  flags = 0u; /* bit0=is_ps, bit1=writes_depth, bit2=stripped_depth, bit3=uses_psize */
    uint8_t  pad[3]{};
};

struct G4SpvDiskEntry {
    G4SpvMeta             meta{};
    std::vector<uint32_t> spv_words;
};

struct VkAdrenoPsoKey {
    uint64_t vs_hash         = 0;
    uint64_t ps_hash         = 0;
    uint64_t vdecl_hash      = 0;
    uint32_t rt_fmts[6]      = {};
    uint32_t rt_count        = 1u;
    uint32_t ds_fmt          = 0u;
    uint32_t topology        = 0u; /* VkPrimitiveTopology */
    uint32_t blend_key       = 0u;
    uint32_t write_mask_key  = 0u;
    uint32_t flags           = 0u; /* bit0=alpha_blend, bit1=sep_alpha, bit2=wireframe, bit3=fdm, bit4..7=fused_subphase(1..6), bit8=fused_depth_in */
    bool operator==(const VkAdrenoPsoKey &o) const;
};

struct VkAdrenoPsoKeyHash {
    size_t operator()(const VkAdrenoPsoKey &k) const;
};

struct VkAdrenoPsoJob {
    VkAdrenoPsoKey    key;
    VkShaderModule    vs_mod = VK_NULL_HANDLE;
    VkShaderModule    ps_mod = VK_NULL_HANDLE;
    VkVertexInputBindingDescription   vtx_bindings[16]{};
    uint32_t                          vtx_binding_count = 0u;
    VkVertexInputAttributeDescription vtx_attrs[16]{};
    uint32_t                          vtx_attr_count = 0u;
    VkPipelineColorBlendAttachmentState blend_atts[6]{};
    bool                              is_prewarm = false;
};

struct G4VkRecipeEntry {
    VkAdrenoPsoKey                      key{};
    uint64_t                            raw_vs_hash = 0ull;
    uint64_t                            raw_ps_hash = 0ull;
    uint64_t                            vs_vkey = 0ull;
    uint64_t                            ps_vkey = 0ull;
    VkVertexInputBindingDescription     vtx_bindings[16]{};
    VkVertexInputAttributeDescription   vtx_attrs[16]{};
    VkPipelineColorBlendAttachmentState blend_atts[6]{};
    uint8_t                             vtx_binding_count = 0u;
    uint8_t                             vtx_attr_count = 0u;
    uint8_t                             pad[6]{};
};

struct VkAdrenoSwapchain {
    ANativeWindow                *bound_window     = nullptr;
    uint32_t                      bound_gen        = 0u;
    VkSurfaceKHR                  surface          = VK_NULL_HANDLE;
    VkSwapchainKHR                swapchain        = VK_NULL_HANDLE;
    VkFormat                      format           = VK_FORMAT_R8G8B8A8_UNORM;
    VkExtent2D                    extent           = {0u, 0u}; /* logical unrotated extent (3040x1904) */
    VkExtent2D                    physical_extent  = {0u, 0u}; /* physical swapchain image extent (1904x3040 when 90/270) */
    VkSurfaceTransformFlagBitsKHR pre_transform    = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    uint8_t                       pre_rot_mode     = 0u;       /* 0=id, 1=rot90, 2=rot180, 3=rot270 */
    VkPresentModeKHR              present_mode     = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<VkImage>          images;
    std::vector<VkImageView>      views;
    std::vector<VkSemaphore>      render_done_sems;
    uint32_t                      surface_gen      = 0u;
    std::atomic<bool>             recreate_pending{false};
};

struct VkAdrenoCaps {
    uint32_t api_version             = 0;
    uint32_t driver_version          = 0;
    uint32_t vendor_id               = 0;
    uint32_t device_id               = 0;
    uint8_t  pipeline_cache_uuid[16]{};
    bool     has_local_read          = false;
    bool     has_tile_memory_heap    = false;
    bool     has_tile_properties     = false;
    bool     has_tile_shading        = false;
    bool     has_tile_shading_per_tile_draw     = false;
    bool     has_tile_shading_per_tile_dispatch = false;
    bool     has_tile_shading_dispatch_tile     = false;
    bool     has_tile_shading_apron             = false;
    uint32_t tile_shading_gran_w     = 0u;
    uint32_t tile_shading_gran_h     = 0u;
    /* E07 QCOM hardware image processing / windowed block matching */
    bool     has_qcom_image_processing  = false;
    bool     has_qcom_image_processing2 = false;
    bool     qcom_bm_r8_supported       = false;
    uint32_t qcom_bm_max_region_w       = 0u;
    uint32_t qcom_bm_max_region_h       = 0u;
    uint32_t qcom_bm_max_window_w       = 0u;
    uint32_t qcom_bm_max_window_h       = 0u;
    bool     has_rotated_copy        = false;
    bool     has_fdm                 = false;
    bool     has_fdm_offset          = false;
    bool     has_float16             = false;
    bool     has_cache_control       = false;
    bool     has_maintenance5        = false;
    bool     has_precise_occlusion   = false;
    bool     has_host_query_reset    = false;
    bool     has_timeline_sem        = false;
    bool     has_dma_compute         = false;
    bool     has_clip_distance       = false;
    bool     has_large_points        = false;
    bool     has_display_timing      = false;
    bool     has_fifo_latest_ready     = false;
    bool     has_fifo_latest_ready_khr = false;
    bool     has_fifo_latest_ready_ext = false;
    /* E05 FSR4 / E09 Descriptor Buffer optional capabilities */
    bool     has_desc_buf              = false;
    bool     has_pipeline_binary       = false;
    bool     exp_desc_buf_env          = false;
    uint64_t db_offset_align           = 64ull;
    uint64_t db_ubo_size               = 0ull;
    uint64_t db_comb_img_samp_size     = 0ull;
    uint64_t db_input_att_size         = 0ull;
    uint32_t db_max_bindings           = 0u;
    uint32_t db_max_resource_bindings  = 0u;
    uint32_t db_max_sampler_bindings   = 0u;
    uint64_t db_res_addr_space         = 0ull;
    uint64_t db_samp_addr_space        = 0ull;
    uint64_t db_max_res_range          = 0ull;
    uint64_t db_max_samp_range         = 0ull;
    bool     db_img_layout_ignored     = false;
    uint64_t db_set0_off[2]{};
    uint64_t db_set1_off[20]{};
    uint64_t db_set2_off[6]{};
    E09DescBufPlan db_plan{};
    bool     has_mut_desc              = false;
    bool     has_ext_ahb               = false;
    bool     has_qf_foreign            = false;
    bool     has_bda                   = false;
    bool     has_int8                  = false;
    bool     has_int_dot               = false;
    bool     has_compute_derivs        = false;
    bool     has_8bit_storage          = false;
    bool     has_16bit_storage         = false;
    uint32_t subgroup_req_stages       = 0u;
    uint32_t subgroup_min              = 0u;
    uint32_t subgroup_max              = 0u;
    float    point_size_min          = 1.0f;
    float    point_size_max          = 64.0f;
    bool     disable_fp16_env        = false;
    bool     disable_tile_mem_env    = false;
    bool     keep_odepth_env         = false;
    bool     enable_fdm_env          = false;
    uint32_t fdm_min_texel_w         = 32u;
    uint32_t fdm_min_texel_h         = 32u;
    uint32_t fdm_max_texel_w         = 32u;
    uint32_t fdm_max_texel_h         = 32u;
    bool     relaxed_fp16_env        = false;
    bool     enable_tile_fusion_env  = false;
    uint64_t tile_heap_bytes         = 0;
    uint32_t mem_type_device_local   = UINT32_MAX;
    uint32_t mem_type_wc_upload      = UINT32_MAX;
    uint32_t mem_type_host_cached    = UINT32_MAX;
    uint32_t mem_type_tile_qcom      = UINT32_MAX;
    uint32_t mem_type_lazily_alloc   = UINT32_MAX;
    uint32_t qf_graphics             = 0u;
    uint32_t qf_async_dma            = UINT32_MAX;
    uint32_t timestamp_valid_bits    = 0u;
    float    timestamp_period_ns     = 1.0f;
};

class VkAdrenoContext {
public:
    VkAdrenoDispatch  vk;
    VkAdrenoCaps      caps;
    VkInstance        instance        = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debug_messenger = VK_NULL_HANDLE;
    bool              vvl_requested   = false;
    bool              vvl_layer_active = false;
    bool              vvl_sync_active = false;
    bool              vvl_inject_done = false;
    std::atomic<uint64_t> stat_vvl_cb_count{0};
    std::atomic<uint64_t> stat_vvl_errors{0};
    std::atomic<uint64_t> stat_vvl_sync_hazards{0};
    std::atomic<uint64_t> stat_vvl_unknown_structs{0};
    mutable std::mutex    vvl_log_mtx;
    uint64_t              vvl_seen_hashes[kVvlSeenIdSlots]{};
    uint32_t              vvl_seen_counts[kVvlSeenIdSlots]{};
    uint32_t              vvl_unique_ids = 0u;
    VkSemaphore           acq_sem_pool[kAcquireSemSlots]{};
    int32_t               acq_sem_inflight_slot[kAcquireSemSlots]{};
    bool                  acq_sem_unsubmitted[kAcquireSemSlots]{};
    uint32_t              acq_sem_cursor = 0u;
    VkPhysicalDevice  phys_dev        = VK_NULL_HANDLE;
    VkDevice          device         = VK_NULL_HANDLE;
    VkQueue           gfx_queue      = VK_NULL_HANDLE;
    VkQueue           dma_queue      = VK_NULL_HANDLE;
    std::mutex        gfx_queue_mtx;
    std::mutex        dma_queue_mtx;
    std::mutex        swapchain_mtx;

    /* Async DMA timeline semaphore & staging pool on QF[1] */
    VkCommandPool     dma_cmd_pool           = VK_NULL_HANDLE;
    VkCommandBuffer   dma_cmd_bufs[kDmaCmdSlots]{};
    uint64_t          dma_cmd_sig[kDmaCmdSlots]{};
    uint32_t          dma_cmd_cursor         = 0u;
    VkSemaphore       dma_timeline           = VK_NULL_HANDLE;
    uint64_t          dma_last_submitted_val = 0ull;
    uint64_t          dma_completed_val      = 0ull;
    VkDeviceSize      dma_tail               = 0ull;
    std::deque<DmaInFlightSpan> dma_spans;
    VkLinearRing      dma_ring;

    /* Shared pipeline & descriptor layouts */
    VkDescriptorSetLayout dsl_ubo_set0          = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_samp_set1         = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_input_att_set2    = VK_NULL_HANDLE;
    VkPipelineLayout      pipeline_layout       = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_ubo_set0_legacy   = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_samp_set1_legacy  = VK_NULL_HANDLE;
    VkPipelineLayout      pipeline_layout_legacy = VK_NULL_HANDLE;
    VkPipelineCache       pipeline_cache   = VK_NULL_HANDLE;
    std::string           pso_cache_path;
    size_t                loaded_pso_cache_bytes = 0u;

    /* Built-in helper shader modules */
    VkShaderModule mod_vs_rhw      = VK_NULL_HANDLE;
    VkShaderModule mod_vs_quad     = VK_NULL_HANDLE;
    VkShaderModule mod_vs_stretch  = VK_NULL_HANDLE;
    VkShaderModule mod_fs_blit     = VK_NULL_HANDLE;
    VkShaderModule mod_fs_sgsr1    = VK_NULL_HANDLE;
    VkShaderModule mod_fs_null     = VK_NULL_HANDLE;
    VkShaderModule mod_fs_vcol     = VK_NULL_HANDLE;
    VkShaderModule mod_fs_white    = VK_NULL_HANDLE;
    VkShaderModule mod_fs_local_copy = VK_NULL_HANDLE;
    VkShaderModule mod_fs_fsr1_easu  = VK_NULL_HANDLE;
    VkShaderModule mod_fs_fsr1_rcas  = VK_NULL_HANDLE;
    VkShaderModule mod_fs_sgsr2_conv = VK_NULL_HANDLE;
    VkShaderModule mod_fs_sgsr2_up   = VK_NULL_HANDLE;
    VkShaderModule mod_vs_quad_rot[4]{};
    VkShaderModule mod_vs_rhw_rot[4]{};
    VkShaderModule mod_fs_sgsr2_up_rot[4]{};

    /* 3-pool slab suballocator (prevents Adreno maxMemoryAllocationCount=4096 exhaustion) */
    std::mutex             slab_mtx;
    std::vector<VkMemSlab> slab_pools[kSlabPoolCount];
    std::atomic<uint32_t>  stat_ded_allocs{0};
    std::atomic<uint32_t>  stat_alloc_fails{0};

    /* 3-frame execution slices */
    VkAdrenoFrameSlice frames[kFrameSlots];
    uint32_t           cur_frame_idx = 0u;

    /* Swapchain */
    VkAdrenoSwapchain  sc;

    /* Non-blocking PSO cache + 3 background worker threads pinned to CPU 0..3 */
    std::mutex                                                      pso_mtx;
    std::unordered_map<VkAdrenoPsoKey, VkPipeline, VkAdrenoPsoKeyHash> pso_map;
    std::unordered_map<VkAdrenoPsoKey, uint8_t, VkAdrenoPsoKeyHash>    pso_pending;
    std::unordered_map<VkAdrenoPsoKey, uint8_t, VkAdrenoPsoKeyHash>    pso_failed;
    std::deque<VkAdrenoPsoJob>                                      pso_queue;
    std::condition_variable                                         pso_cv;
    std::atomic<bool>                                               pso_stop{false};
    std::mutex                                                      pso_save_mtx;
    std::atomic<bool>                                               pso_save_req{false};
    std::thread                                                     pso_workers[kPsoWorkerThreads];
    std::thread                                                     spv_scan_thread;
    std::atomic<uint64_t>                                           stat_pso_hits{0};
    std::atomic<uint64_t>                                           stat_pso_misses{0};
    std::atomic<uint64_t>                                           stat_pso_async_done{0};
    std::atomic<uint64_t>                                           stat_pso_prewarmed{0};
    std::atomic<uint64_t>                                           stat_pso_failed{0};
    std::atomic<uint64_t>                                           stat_spv_cache_hits{0};

    /* Clean-room device-local SPIR-V & G4VK PSO recipe caches (zero Rockstar assets in repo!) */
    std::string                                                     spv_cache_path;
    std::string                                                     spv_wal_path;
    std::string                                                     pso_recipes_path;
    std::mutex                                                      spv_cache_mtx;
    std::unordered_map<G4SpvKey, VkAdrenoShader, G4SpvKeyHash>      global_spv_cache;
    std::unordered_map<G4SpvKey, G4SpvDiskEntry, G4SpvKeyHash>      spv_disk_map;
    std::unordered_set<G4SpvKey, G4SpvKeyHash>                      spv_appended_keys;
    std::vector<G4SpvKey>                                           spv_pending_wal_keys;
    std::atomic<bool>                                               spv_dirty{false};
    std::atomic<bool>                                               spv_wal_dirty{false};
    std::atomic<uint32_t>                                           spv_dirty_count{0};
    std::atomic<uint64_t>                                           spv_last_save_ms{0};
    std::atomic<bool>                                               spv_scan_done{false};
    std::mutex                                                      recipes_mtx;
    std::unordered_map<VkAdrenoPsoKey, G4VkRecipeEntry, VkAdrenoPsoKeyHash> pso_recipes;
    std::atomic<bool>                                               recipes_dirty{false};
    bool                                                            sim_uuid_mismatch_active = false;
    std::atomic<uint32_t>                                           stat_cache_uuid_heals{0u};

    bool init(const char *cache_dir);
    void shutdown();
    void log_vvl_audit_summary(const char *phase) const;
    void run_vvl_fault_injection_if_requested();

    bool alloc_memory(const VkMemoryRequirements &reqs, uint32_t preferred_type,
                      VkMemoryPropertyFlags fallback_flags, VkDeviceMemory *out_mem,
                      uint32_t *out_type_idx = nullptr, bool need_bda = false);
    bool suballoc(uint32_t pool_id, const VkMemoryRequirements &reqs,
                  VkMemoryPropertyFlags fallback_flags, VkSubAlloc *out);
    bool suballoc_buffer(uint32_t pool_id, VkDeviceSize byte_size,
                         VkMemoryPropertyFlags fallback_flags, VkSubAlloc *out);
    void free_suballoc(const VkSubAlloc &sa);
    bool create_linear_ring(VkDeviceSize bytes, VkBufferUsageFlags usage,
                            uint32_t mem_type, VkLinearRing *out_ring);
    void destroy_linear_ring(VkLinearRing *ring);

    /* Async DMA buffer/image copy helpers (QF[1] + timeline semaphore) */
    bool            dma_enabled() const {
        return caps.qf_async_dma != UINT32_MAX &&
               caps.qf_async_dma != caps.qf_graphics &&
               caps.has_timeline_sem && caps.has_dma_compute &&
               dma_queue != VK_NULL_HANDLE && dma_timeline != VK_NULL_HANDLE &&
               dma_ring.buffer != VK_NULL_HANDLE && dma_ring.mapped != nullptr;
    }
    void            dma_poll_completed_locked(bool allow_reset_head = true);
    uint64_t        dma_get_completed();
    bool            dma_alloc_staging_locked(VkDeviceSize bytes, VkDeviceSize align,
                                             VkDeviceSize *out_off, uint8_t **out_ptr,
                                             bool has_pending_batch = false);
    VkCommandBuffer dma_begin_cmd_locked(uint32_t *out_slot);
    uint64_t        dma_submit_cmd_locked(uint32_t slot, VkDeviceSize end_off);
    uint64_t        dma_upload_buffer(VkBuffer dst, VkDeviceSize dst_off, const void *src, VkDeviceSize bytes);
    void            dma_wait(uint64_t value);

    /* Swapchain lifecycle */
    bool create_or_recreate_swapchain(ANativeWindow *native_win, uint32_t win_gen,
                                      uint32_t req_w, uint32_t req_h);
    bool create_or_recreate_swapchain(void *native_win, uint32_t req_w, uint32_t req_h) {
        return create_or_recreate_swapchain(static_cast<ANativeWindow *>(native_win), 0u, req_w, req_h);
    }
    void destroy_swapchain();
    void recreate_frame_acquire_semaphores();

    /* Shader & non-blocking PSO compilation */
    bool create_shader_from_sm3(const uint32_t *bytecode, uint32_t max_dwords, int is_ps,
                                uint32_t ps_allowed_loc_mask, uint32_t ps_fp32_rt_mask,
                                VkAdrenoShader *out_shader, char *err_buf, size_t err_cap,
                                const gta4_vk_spv_options_t *extra_opts = nullptr,
                                uint64_t variant_vkey = 0ull,
                                uint64_t expected_hash64 = 0ull);
    bool get_or_create_global_shader(const uint32_t *bytecode, uint32_t max_dwords,
                                     uint64_t bytecode_hash64, uint64_t variant_vkey,
                                     int is_ps, uint32_t ps_allowed_loc_mask, uint32_t ps_fp32_rt_mask,
                                     VkAdrenoShader *out_shader, char *err_buf, size_t err_cap,
                                     const gta4_vk_spv_options_t *extra_opts = nullptr);
    VkShaderModule resolve_builtin_mod(uint64_t hash, bool is_ps) const;
    VkShaderModule get_or_materialize_spv_mod(uint64_t hash64, uint64_t vkey, bool is_ps);
    VkPipeline get_or_queue_pso(const VkAdrenoPsoJob &job, bool allow_sync_fallback,
                                uint64_t raw_vs_hash = 0ull, uint64_t vs_vkey = 0ull,
                                uint64_t raw_ps_hash = 0ull, uint64_t ps_vkey = 0ull);
    void prewarm_builtin_helper_psos(VkFormat hist_fmt);
    void save_pipeline_cache(bool flush_spv_disk = true, bool force_spv_save = true);
    void request_save_pipeline_cache();
    void load_spv_cache();
    void save_spv_cache(bool force = true);
    void load_pso_recipes();
    void save_pso_recipes();
    void prewarm_saved_recipes();
    void start_byog_fxc_scan_if_needed();

private:
    bool load_vulkan_symbols();
    bool create_instance();
    bool pick_physical_device_and_create_device();
    bool init_layouts_and_helpers();
    bool init_frame_slices();
    bool init_dma_queue();
    void start_pso_workers();
    void stop_pso_workers();
    VkPipeline build_pipeline_internal(const VkAdrenoPsoJob &job, bool fail_on_compile_req);
};

} /* namespace gta4::vk */

#ifdef __cplusplus
extern "C" {
#endif

void gta4_vulkan_notify_display_rate_changed(void);
void gta4_vulkan_flush_caches_on_pause(void);
void gta4_vulkan_set_drs_tier(int tier);
int  gta4_vulkan_get_drs_tier(void);
void gta4_vulkan_set_render_phase(int phase);
void gta4_vulkan_set_guest_camera(const float view16[16], const float proj16[16],
                                  const float cam_pos3[3], float fov_rad);
void gta4_vulkan_set_visual_knobs(int filter_taps, float softness, float bias,
                                  float blend_range, float tree_alpha,
                                  int auto_exposure, int rain_fix, float corona_refl);
void gta4_vulkan_set_reflection_cap(int max_dim);
void gta4_vk_get_prewarm_progress(uint32_t *done_out, uint32_t *total_out);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_ENABLE_VULKAN_BACKEND */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Phase E (D-E2 / ME.1.2 & ME.3.1): VK_GOOGLE_display_timing presentation delta
 * telemetry snapshot & post-ThermalGovernor cutscene 60Hz overlay C ABI.
 * Declared outside GTA4_ENABLE_VULKAN_BACKEND so jni_bridge.cpp and host tests
 * can include vulkan_adreno_backend.h without pulling in NDK Vulkan headers. */
typedef struct gta4_vk_display_timing_snapshot_s {
    uint64_t sample_count;                 /* Active samples in 131072 ring window (0..131072) */
    uint64_t total_samples_seen;           /* Total monotonic valid deltas recorded since reset */
    uint64_t skipped_zero_count;           /* Samples skipped due to actualPresentTime == 0 */
    uint64_t skipped_non_monotonic_count;  /* Samples skipped due to actualPresentTime <= prev */
    uint64_t drain_batches_total;          /* Total vkGetPastPresentationTimingGOOGLE calls */
    uint64_t drain_capped_events;          /* Times 4-batch drain cap was hit on VK_INCOMPLETE */
    uint64_t window_duration_ns;           /* Sum of delta_ns in active 131072 ring window */
    uint64_t last_actual_present_ns;       /* Most recent valid actualPresentTime */
    uint64_t last_refresh_duration_ns;     /* Active swapchain refresh cycle duration */
    double   dt_mean_ms;                   /* Mean presentation interval in ms */
    double   dt_p50_ms;                    /* Median presentation interval in ms */
    double   dt_p95_ms;                    /* P95 presentation interval in ms */
    double   dt_p99_ms;                    /* P99 presentation interval in ms */
    double   dt_p99_9_ms;                  /* P99.9 presentation interval in ms */
    double   dt_max_ms;                    /* Max presentation interval in ms (active window) */
    double   dt_jank_25ms_per_min;         /* Frames > 25.0 ms per minute */
    double   dt_jank_18ms_per_min;         /* Frames > 18.0 ms per minute */
    uint64_t dt_jank_25ms_count;           /* Raw count of frames > 25.0 ms in active window */
    uint64_t dt_jank_18ms_count;           /* Raw count of frames > 18.0 ms in active window */
    uint64_t dt_total_missed_vsyncs;       /* Total missed VSyncs (single + consecutive) */
    uint64_t dt_max_missed_vsync_streak;   /* Longest unbroken run of missed VSyncs */
    uint64_t dt_consecutive_missed_vsyncs; /* Consecutive missed VSync count (0 for isolated single drops) */
    uint32_t display_target_fps;           /* Current post-governor target FPS (30/60/90/120) */
    int      exact_sorted;                 /* 1 if sorted percentiles (DONE), 0 if 1Hz O(1) 0.1ms histogram */
} gta4_vk_display_timing_snapshot_t;

int      gta4_vk_adreno_is_display_timing_active(void);
void     gta4_vk_adreno_reset_display_timing_stats(void);
int      gta4_vk_adreno_get_display_timing_snapshot(gta4_vk_display_timing_snapshot_t *out_snap, int exact_sort);
uint64_t gta4_vk_adreno_get_display_timing_sample_count(void);
uint32_t gta4_vk_adreno_get_display_target_fps(void);
uint32_t gta4_vk_compute_display_target_fps(uint32_t eff_cap, int is_load, int is_cutscene);

/* In-Game Interactive Blackbox Capture + Zero-Stall Async GPU Black-Frame Detector */
int  gta4_vk_capture_start(const char *capture_dir, const char *meta_json);
int  gta4_vk_capture_stop(char *summary_buf, size_t summary_cap);
int  gta4_vk_capture_mark(const char *tag);
void gta4_vk_capture_get_status(int *out_active, uint32_t *out_frames,
                                uint32_t *out_black_flashes, uint32_t *out_marks,
                                uint32_t *out_fused_exits, uint32_t *out_elapsed_ms);
void gta4_vk_capture_set_host_telemetry(int therm_stage, float soc_c, float skin_c, uint32_t disp_fps);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace gta4::display_timing {

static constexpr uint32_t kDtRingCapacity            = 131072u; /* 2^17 samples (>24 min @ 90Hz) */
static constexpr uint32_t kDtRingMask                = kDtRingCapacity - 1u;
static constexpr uint64_t kDtHistBinNs               = 100000ull; /* 0.1 ms = 100,000 ns */
static constexpr uint32_t kDtHistBins                = 2501u;     /* 0.0 ms .. 250.0+ ms */
static constexpr uint64_t kDtJank25msNs              = 25000000ull;
static constexpr uint64_t kDtJank18msNs              = 18000000ull;
static constexpr uint32_t kMaxPastTimingDrainBatches = 4u;
static constexpr uint32_t kPastTimingBatchSize       = 16u;
static constexpr uint32_t kMaxDrainedDeltasPerCall   = kMaxPastTimingDrainBatches * kPastTimingBatchSize;
static constexpr int32_t  kVkResultSuccess           = 0; /* VK_SUCCESS */
static constexpr int32_t  kVkResultIncomplete        = 5; /* VK_INCOMPLETE */

/* BUG-E1: Dynamic DRS frame budget (90Hz -> 11,111,111.11 ns = 11.111 ms). */
inline double compute_drs_budget_ns(uint32_t cfg_fps) {
    return 1e9 / std::max(30u, cfg_fps);
}

/* BUG-E2: 90u included alongside 30u / 60u / 120u for sc_ref refresh-rate snapping. */
inline bool is_snappable_target_fps(uint32_t pace_target_fps) {
    return pace_target_fps == 30u ||
           pace_target_fps == 60u ||
           pace_target_fps == 90u ||
           pace_target_fps == 120u;
}

inline bool is_refresh_harmonic_for_target(uint64_t target_period_ns, uint64_t sc_ref_ns) {
    if (target_period_ns == 0ull || sc_ref_ns < 4000000ull) {
        return false;
    }
    const uint64_t mult = std::max<uint64_t>(1ull, (target_period_ns + sc_ref_ns / 2ull) / sc_ref_ns);
    const uint64_t snapped_ns = mult * sc_ref_ns;
    const uint64_t diff_ns = (snapped_ns > target_period_ns)
        ? (snapped_ns - target_period_ns)
        : (target_period_ns - snapped_ns);
    /* Permit <= 8.33% panel clock tolerance while rejecting non-integer harmonics (e.g. 90Hz vs 60Hz = 33.3%). */
    return diff_ns <= (target_period_ns / 12ull);
}

inline uint64_t snap_pace_period_ns(uint32_t pace_target_fps, uint64_t sc_ref_ns, bool use_dt) {
    if (pace_target_fps == 0u) {
        return 0ull;
    }
    const uint64_t period_ns = 1000000000ull / pace_target_fps;
    if (use_dt && sc_ref_ns >= 4000000ull && is_snappable_target_fps(pace_target_fps)) {
        const uint64_t mult = std::max<uint64_t>(1ull, (period_ns + sc_ref_ns / 2ull) / sc_ref_ns);
        if (is_refresh_harmonic_for_target(period_ns, sc_ref_ns)) {
            return mult * sc_ref_ns;
        }
    }
    return period_ns;
}

/* BUG-E3: Post-ThermalGovernor::Update() cutscene/loading overlay without latching stepdown_to_60hz. */
inline uint32_t compute_display_target_fps(uint32_t eff_cap, bool is_load, bool is_cutscene) {
    const uint32_t base_cap = (eff_cap > 0u) ? eff_cap : 60u;
    return is_load ? 30u : (is_cutscene ? std::min(base_cap, 60u) : base_cap);
}

struct PostGovernorDisplayOverlay {
    uint32_t display_target_fps = 60u;
    float    window_target_hz   = 60.0f;
    int      live_pacer_fps     = 0;
    bool     cutscene_clamped   = false;
    bool     loading_clamped    = false;
};

inline PostGovernorDisplayOverlay evaluate_post_governor_display_overlay(
    uint32_t governor_eff_cap,
    bool is_load,
    bool is_cutscene,
    bool panel_supports_60hz = true,
    int actual_panel_hz = 0,
    bool vk_dt_active = true,
    bool prefer_120hz_2to1_outside_eco = false) {
    PostGovernorDisplayOverlay out{};
    const uint32_t eff_cap = (governor_eff_cap > 0u) ? governor_eff_cap : 60u;
    out.loading_clamped = is_load;
    out.cutscene_clamped = (!is_load && is_cutscene && eff_cap > 60u);
    out.display_target_fps = compute_display_target_fps(eff_cap, is_load, is_cutscene);

    if (is_cutscene && !is_load && out.display_target_fps == 60u) {
        /* 90Hz -> cutscene clamp: request 60.0f directly (or 120.0f 2:1 when 60Hz mode is unavailable). */
        out.window_target_hz = panel_supports_60hz ? 60.0f : 120.0f;
    } else if (out.display_target_fps == 60u && (!panel_supports_60hz || prefer_120hz_2to1_outside_eco)) {
        out.window_target_hz = 120.0f;
    } else {
        out.window_target_hz = static_cast<float>(out.display_target_fps);
    }

    if (!is_load && is_cutscene) {
        /* Engage live_pacer_fps = 60 during cutscenes so cutscene pacing locks to 58..62 FPS immediately. */
        out.live_pacer_fps = static_cast<int>(out.display_target_fps);
    } else if (out.display_target_fps > 0u) {
        const int tfps = static_cast<int>(out.display_target_fps);
        bool hw_matches = false;
        if (actual_panel_hz > 0) {
            const int mult = (actual_panel_hz + tfps / 2) / tfps;
            const bool exact_mult = (mult >= 1 && std::abs(actual_panel_hz - mult * tfps) <= 3);
            hw_matches = (mult == 1 && exact_mult) || (vk_dt_active && exact_mult && tfps <= 120);
        } else {
            hw_matches = (vk_dt_active && tfps <= 120);
        }
        out.live_pacer_fps = hw_matches ? 0 : tfps;
    }
    return out;
}

/* MISSING-E4: Bounded 4-batch vkGetPastPresentationTimingGOOGLE drain helper. */
struct DrainedPresentBatch {
    uint64_t deltas_ns[kMaxDrainedDeltasPerCall]{};
    uint32_t delta_count              = 0u;
    uint32_t batches_executed         = 0u;
    uint32_t skipped_zero             = 0u;
    uint32_t skipped_non_monotonic    = 0u;
    bool     hit_batch_cap_incomplete = false;
    uint64_t latest_actual_present_ns = 0ull;
};

template <typename FetchBatchFn>
inline DrainedPresentBatch drain_past_presentation_timings(
    uint64_t &io_prev_actual_ns,
    bool &io_reanchor_next_valid,
    FetchBatchFn &&fetch_batch) {
    DrainedPresentBatch out{};
    for (uint32_t batch = 0u; batch < kMaxPastTimingDrainBatches; ++batch) {
        uint64_t batch_times[kPastTimingBatchSize]{};
        uint32_t cnt = kPastTimingBatchSize;
        const int32_t vr = fetch_batch(&cnt, batch_times);
        ++out.batches_executed;
        if (vr != kVkResultSuccess && vr != kVkResultIncomplete) {
            break;
        }
        if (cnt > kPastTimingBatchSize) {
            cnt = kPastTimingBatchSize;
        }
        for (uint32_t i = 0u; i < cnt; ++i) {
            const uint64_t actual_ns = batch_times[i];
            if (actual_ns == 0ull) {
                ++out.skipped_zero;
                continue;
            }
            if (actual_ns <= io_prev_actual_ns) {
                ++out.skipped_non_monotonic;
                continue;
            }
            if (io_reanchor_next_valid || io_prev_actual_ns == 0ull) {
                io_prev_actual_ns = actual_ns;
                io_reanchor_next_valid = false;
                out.latest_actual_present_ns = actual_ns;
                continue;
            }
            const uint64_t delta_ns = actual_ns - io_prev_actual_ns;
            io_prev_actual_ns = actual_ns;
            out.latest_actual_present_ns = actual_ns;
            if (out.delta_count < kMaxDrainedDeltasPerCall) {
                out.deltas_ns[out.delta_count++] = delta_ns;
            }
        }
        if (vr == kVkResultSuccess) {
            break;
        }
        if (cnt == 0u) {
            break;
        }
        if (batch + 1u == kMaxPastTimingDrainBatches) {
            out.hit_batch_cap_incomplete = true;
        }
    }
    return out;
}

/* Nearest-rank percentile index: ceil((num / den) * N) - 1 on sorted array of length N >= 1. */
inline size_t nearest_rank_index(size_t n, uint64_t pct_num, uint64_t pct_den) {
    if (n <= 1u) {
        return 0u;
    }
    const uint64_t rank1 = (pct_num * static_cast<uint64_t>(n) + (pct_den - 1ull)) / pct_den;
    if (rank1 <= 1ull) {
        return 0u;
    }
    const size_t idx = static_cast<size_t>(rank1 - 1ull);
    return (idx < n) ? idx : (n - 1u);
}

/* MISSING-E4: 131072-entry presentation delta ring + O(1) 0.1ms histogram + exact sorted percentiles. */
class DisplayTimingRing131k {
public:
    DisplayTimingRing131k()
        : ring_ns_(kDtRingCapacity, 0ull),
          max_dq_val_(kDtRingCapacity, 0ull),
          max_dq_seq_(kDtRingCapacity, 0ull) {
        reset();
    }

    void reset() {
        write_seq_ = 0ull;
        window_sum_ns_ = 0ull;
        window_jank_25ms_ = 0ull;
        window_jank_18ms_ = 0ull;
        skipped_zero_count_ = 0ull;
        skipped_non_monotonic_count_ = 0ull;
        drain_batches_total_ = 0ull;
        drain_capped_events_ = 0ull;
        last_actual_present_ns_ = 0ull;
        last_refresh_duration_ns_ = 0ull;
        prev_expected_cadence_ns_ = 0ull;
        cur_missed_streak_ = 0ull;
        max_missed_vsync_streak_ = 0ull;
        total_missed_vsyncs_ = 0ull;
        consecutive_missed_vsyncs_ = 0ull;
        display_target_fps_ = 60u;
        max_dq_head_ = 0u;
        max_dq_size_ = 0u;
        std::memset(hist_0p1ms_, 0, sizeof(hist_0p1ms_));
    }

    void record_drain_metadata(uint32_t batches_executed,
                               uint32_t skipped_zero,
                               uint32_t skipped_non_monotonic,
                               bool hit_cap_incomplete,
                               uint64_t latest_actual_ns,
                               uint64_t refresh_duration_ns,
                               uint32_t target_fps) {
        drain_batches_total_ += batches_executed;
        skipped_zero_count_ += skipped_zero;
        skipped_non_monotonic_count_ += skipped_non_monotonic;
        if (hit_cap_incomplete) {
            ++drain_capped_events_;
        }
        if (latest_actual_ns > 0ull) {
            last_actual_present_ns_ = latest_actual_ns;
        }
        if (refresh_duration_ns > 0ull) {
            last_refresh_duration_ns_ = refresh_duration_ns;
        }
        if (target_fps > 0u) {
            display_target_fps_ = target_fps;
        }
    }

    void push_delta_ns(uint64_t delta_ns, uint64_t expected_cadence_ns) {
        if (write_seq_ >= kDtRingCapacity) {
            const uint64_t evicted_seq = write_seq_ - kDtRingCapacity;
            const uint64_t old_ns = ring_ns_[static_cast<size_t>(evicted_seq & kDtRingMask)];
            const uint32_t old_bin = hist_bin_of(old_ns);
            if (hist_0p1ms_[old_bin] > 0u) {
                --hist_0p1ms_[old_bin];
            }
            window_sum_ns_ = (window_sum_ns_ >= old_ns) ? (window_sum_ns_ - old_ns) : 0ull;
            if (old_ns > kDtJank25msNs && window_jank_25ms_ > 0ull) {
                --window_jank_25ms_;
            }
            if (old_ns > kDtJank18msNs && window_jank_18ms_ > 0ull) {
                --window_jank_18ms_;
            }
            while (max_dq_size_ > 0u && max_dq_seq_[max_dq_head_] <= evicted_seq) {
                max_dq_head_ = (max_dq_head_ + 1u) & kDtRingMask;
                --max_dq_size_;
            }
        }

        const uint64_t cur_seq = write_seq_;
        ring_ns_[static_cast<size_t>(cur_seq & kDtRingMask)] = delta_ns;
        ++write_seq_;

        ++hist_0p1ms_[hist_bin_of(delta_ns)];
        window_sum_ns_ += delta_ns;
        if (delta_ns > kDtJank25msNs) {
            ++window_jank_25ms_;
        }
        if (delta_ns > kDtJank18msNs) {
            ++window_jank_18ms_;
        }

        /* Maintain O(1) sliding-window monotonic max deque (zero heap allocation). */
        while (max_dq_size_ > 0u) {
            const uint32_t back_idx = (max_dq_head_ + max_dq_size_ - 1u) & kDtRingMask;
            if (max_dq_val_[back_idx] <= delta_ns) {
                --max_dq_size_;
            } else {
                break;
            }
        }
        const uint32_t push_idx = (max_dq_head_ + max_dq_size_) & kDtRingMask;
        max_dq_val_[push_idx] = delta_ns;
        max_dq_seq_[push_idx] = cur_seq;
        ++max_dq_size_;

        /* Missed-VSync tracking (single vs consecutive at 60Hz / 90Hz / active cadence). */
        const uint64_t raw_cadence_ns = (expected_cadence_ns >= 2000000ull) ? expected_cadence_ns : 16666667ull;
        const uint64_t eff_cadence_ns = (prev_expected_cadence_ns_ > raw_cadence_ns)
            ? prev_expected_cadence_ns_
            : raw_cadence_ns;
        prev_expected_cadence_ns_ = raw_cadence_ns;

        const uint64_t miss_threshold_ns = eff_cadence_ns + (eff_cadence_ns / 2ull);
        if (delta_ns > miss_threshold_ns) {
            const uint64_t vsync_span = (delta_ns + (eff_cadence_ns / 2ull)) / eff_cadence_ns;
            const uint64_t missed_in_frame = (vsync_span > 1ull) ? (vsync_span - 1ull) : 1ull;
            const uint64_t prev_streak = cur_missed_streak_;
            cur_missed_streak_ += missed_in_frame;
            total_missed_vsyncs_ += missed_in_frame;
            if (cur_missed_streak_ > max_missed_vsync_streak_) {
                max_missed_vsync_streak_ = cur_missed_streak_;
            }
            const uint64_t newly_consecutive = (prev_streak > 0ull) ? missed_in_frame : (missed_in_frame - 1ull);
            consecutive_missed_vsyncs_ += newly_consecutive;
        } else {
            cur_missed_streak_ = 0ull;
        }
    }

    void record_drained_batch(const DrainedPresentBatch &batch,
                              uint64_t expected_cadence_ns,
                              uint64_t refresh_duration_ns = 0ull,
                              uint32_t target_fps = 0u) {
        record_drain_metadata(batch.batches_executed,
                              batch.skipped_zero,
                              batch.skipped_non_monotonic,
                              batch.hit_batch_cap_incomplete,
                              batch.latest_actual_present_ns,
                              refresh_duration_ns,
                              target_fps);
        for (uint32_t i = 0u; i < batch.delta_count; ++i) {
            push_delta_ns(batch.deltas_ns[i], expected_cadence_ns);
        }
    }

    uint64_t active_sample_count() const {
        return std::min<uint64_t>(write_seq_, kDtRingCapacity);
    }

    /* O(1) 1Hz live snapshot using 0.1ms histogram + sliding window max deque (zero sorting / zero alloc). */
    void fill_snapshot_histogram_o1(gta4_vk_display_timing_snapshot_t *out) const {
        if (!out) return;
        std::memset(out, 0, sizeof(*out));
        fill_common_metadata(out);
        out->exact_sorted = 0;

        const uint64_t n = out->sample_count;
        if (n == 0ull) {
            return;
        }
        const uint64_t rank50  = static_cast<uint64_t>(nearest_rank_index(static_cast<size_t>(n), 50ull, 100ull)) + 1ull;
        const uint64_t rank95  = static_cast<uint64_t>(nearest_rank_index(static_cast<size_t>(n), 95ull, 100ull)) + 1ull;
        const uint64_t rank99  = static_cast<uint64_t>(nearest_rank_index(static_cast<size_t>(n), 99ull, 100ull)) + 1ull;
        const uint64_t rank999 = static_cast<uint64_t>(nearest_rank_index(static_cast<size_t>(n), 999ull, 1000ull)) + 1ull;

        uint64_t cum = 0ull;
        bool got50 = false, got95 = false, got99 = false, got999 = false;
        for (uint32_t b = 0u; b < kDtHistBins; ++b) {
            const uint32_t c = hist_0p1ms_[b];
            if (c == 0u) continue;
            cum += c;
            const double bin_ms = (static_cast<double>(b) + 0.5) * 0.1;
            if (!got50 && cum >= rank50)   { out->dt_p50_ms   = bin_ms; got50 = true; }
            if (!got95 && cum >= rank95)   { out->dt_p95_ms   = bin_ms; got95 = true; }
            if (!got99 && cum >= rank99)   { out->dt_p99_ms   = bin_ms; got99 = true; }
            if (!got999 && cum >= rank999) { out->dt_p99_9_ms = bin_ms; got999 = true; break; }
        }
        const uint64_t win_max_ns = (max_dq_size_ > 0u) ? max_dq_val_[max_dq_head_] : 0ull;
        out->dt_max_ms = static_cast<double>(win_max_ns) / 1e6;
        if (out->dt_p99_9_ms > out->dt_max_ms) out->dt_p99_9_ms = out->dt_max_ms;
        if (out->dt_p99_ms > out->dt_p99_9_ms) out->dt_p99_ms = out->dt_p99_9_ms;
        if (out->dt_p95_ms > out->dt_p99_ms)   out->dt_p95_ms = out->dt_p99_ms;
        if (out->dt_p50_ms > out->dt_p95_ms)   out->dt_p50_ms = out->dt_p95_ms;
    }

    /* Step 1 of exact sorted snapshot (called under leaf lock g_dt_ring_mtx: fast contiguous copy only). */
    void copy_active_samples_locked(std::vector<uint64_t> *out_samples,
                                    gta4_vk_display_timing_snapshot_t *out_meta) const {
        if (out_meta) {
            std::memset(out_meta, 0, sizeof(*out_meta));
            fill_common_metadata(out_meta);
            out_meta->exact_sorted = 1;
        }
        if (!out_samples) return;
        const size_t n = static_cast<size_t>(active_sample_count());
        out_samples->resize(n);
        if (n == 0u) return;
        if (write_seq_ <= kDtRingCapacity) {
            std::memcpy(out_samples->data(), ring_ns_.data(), n * sizeof(uint64_t));
        } else {
            const size_t start = static_cast<size_t>((write_seq_ - kDtRingCapacity) & kDtRingMask);
            const size_t first_chunk = kDtRingCapacity - start;
            std::memcpy(out_samples->data(), ring_ns_.data() + start, first_chunk * sizeof(uint64_t));
            if (start > 0u) {
                std::memcpy(out_samples->data() + first_chunk, ring_ns_.data(), start * sizeof(uint64_t));
            }
        }
    }

    /* Step 2 of exact sorted snapshot (can run OUTSIDE g_dt_ring_mtx so sorting never blocks Present). */
    static void finalize_exact_sorted_snapshot(std::vector<uint64_t> &samples,
                                               gta4_vk_display_timing_snapshot_t *inout_snap) {
        if (!inout_snap) return;
        inout_snap->exact_sorted = 1;
        const size_t n = samples.size();
        if (n == 0u) return;
        std::sort(samples.begin(), samples.end());
        inout_snap->dt_p50_ms   = static_cast<double>(samples[nearest_rank_index(n, 50ull, 100ull)]) / 1e6;
        inout_snap->dt_p95_ms   = static_cast<double>(samples[nearest_rank_index(n, 95ull, 100ull)]) / 1e6;
        inout_snap->dt_p99_ms   = static_cast<double>(samples[nearest_rank_index(n, 99ull, 100ull)]) / 1e6;
        inout_snap->dt_p99_9_ms = static_cast<double>(samples[nearest_rank_index(n, 999ull, 1000ull)]) / 1e6;
        inout_snap->dt_max_ms   = static_cast<double>(samples[n - 1u]) / 1e6;
    }

    void fill_snapshot_exact_sorted(gta4_vk_display_timing_snapshot_t *out) const {
        if (!out) return;
        std::vector<uint64_t> copy;
        copy_active_samples_locked(&copy, out);
        finalize_exact_sorted_snapshot(copy, out);
    }

    uint32_t hist_bin_count(uint32_t bin_idx) const {
        return (bin_idx < kDtHistBins) ? hist_0p1ms_[bin_idx] : 0u;
    }

private:
    static uint32_t hist_bin_of(uint64_t delta_ns) {
        const uint64_t b = delta_ns / kDtHistBinNs;
        return (b < static_cast<uint64_t>(kDtHistBins)) ? static_cast<uint32_t>(b) : (kDtHistBins - 1u);
    }

    void fill_common_metadata(gta4_vk_display_timing_snapshot_t *out) const {
        const uint64_t n = active_sample_count();
        out->sample_count                = n;
        out->total_samples_seen          = write_seq_;
        out->skipped_zero_count          = skipped_zero_count_;
        out->skipped_non_monotonic_count = skipped_non_monotonic_count_;
        out->drain_batches_total         = drain_batches_total_;
        out->drain_capped_events         = drain_capped_events_;
        out->window_duration_ns          = window_sum_ns_;
        out->last_actual_present_ns      = last_actual_present_ns_;
        out->last_refresh_duration_ns    = last_refresh_duration_ns_;
        out->dt_jank_25ms_count          = window_jank_25ms_;
        out->dt_jank_18ms_count          = window_jank_18ms_;
        out->dt_total_missed_vsyncs      = total_missed_vsyncs_;
        out->dt_max_missed_vsync_streak  = max_missed_vsync_streak_;
        out->dt_consecutive_missed_vsyncs = consecutive_missed_vsyncs_;
        out->display_target_fps          = display_target_fps_;
        if (n > 0ull) {
            out->dt_mean_ms = (static_cast<double>(window_sum_ns_) / static_cast<double>(n)) / 1e6;
        }
        if (window_sum_ns_ > 0ull) {
            const double elapsed_min = static_cast<double>(window_sum_ns_) / 60e9;
            if (elapsed_min > 0.0) {
                out->dt_jank_25ms_per_min = static_cast<double>(window_jank_25ms_) / elapsed_min;
                out->dt_jank_18ms_per_min = static_cast<double>(window_jank_18ms_) / elapsed_min;
            }
        }
    }

    std::vector<uint64_t> ring_ns_;
    std::vector<uint64_t> max_dq_val_;
    std::vector<uint64_t> max_dq_seq_;
    uint32_t              max_dq_head_                 = 0u;
    uint32_t              max_dq_size_                 = 0u;
    uint32_t              hist_0p1ms_[kDtHistBins]{};
    uint64_t              write_seq_                   = 0ull;
    uint64_t              window_sum_ns_               = 0ull;
    uint64_t              window_jank_25ms_            = 0ull;
    uint64_t              window_jank_18ms_            = 0ull;
    uint64_t              skipped_zero_count_          = 0ull;
    uint64_t              skipped_non_monotonic_count_ = 0ull;
    uint64_t              drain_batches_total_         = 0ull;
    uint64_t              drain_capped_events_         = 0ull;
    uint64_t              last_actual_present_ns_      = 0ull;
    uint64_t              last_refresh_duration_ns_    = 0ull;
    uint64_t              prev_expected_cadence_ns_    = 0ull;
    uint64_t              cur_missed_streak_           = 0ull;
    uint64_t              max_missed_vsync_streak_     = 0ull;
    uint64_t              total_missed_vsyncs_         = 0ull;
    uint64_t              consecutive_missed_vsyncs_   = 0ull;
    uint32_t              display_target_fps_          = 60u;
};

} /* namespace gta4::display_timing */

namespace gta4::vk_cache_guard {

struct G4CacheIdentity {
    uint32_t translator_abi = 0u;
    uint32_t vendor_id      = 0u;
    uint32_t device_id      = 0u;
    uint32_t driver_version = 0u;
    uint8_t  pipeline_cache_uuid[16]{};
};

inline std::atomic<bool> &qa_uuid_mismatch_consumed_flag() {
    static std::atomic<bool> s_consumed{false};
    return s_consumed;
}

inline bool env_simulate_uuid_mismatch_requested() {
    const char *v = std::getenv("GTA4_QA_SIMULATE_UUID_MISMATCH");
    return v && v[0] && v[0] != '0';
}

/* One-shot per process consumption of GTA4_QA_SIMULATE_UUID_MISMATCH=1 */
inline bool consume_qa_simulate_uuid_mismatch() {
    if (!env_simulate_uuid_mismatch_requested()) {
        return false;
    }
    return !qa_uuid_mismatch_consumed_flag().exchange(true, std::memory_order_acq_rel);
}

inline void reset_qa_simulate_uuid_mismatch_for_test() {
    qa_uuid_mismatch_consumed_flag().store(false, std::memory_order_release);
}

inline void effective_validation_uuid(const uint8_t real_uuid[16],
                                      bool sim_mismatch,
                                      uint8_t out_uuid[16]) {
    std::memcpy(out_uuid, real_uuid, 16u);
    if (sim_mismatch) {
        out_uuid[0] ^= 0xFFu;
    }
}

inline bool check_g4_cache_identity(uint32_t got_abi,
                                    uint32_t got_vendor,
                                    uint32_t got_device,
                                    uint32_t got_driver,
                                    const uint8_t got_uuid[16],
                                    const G4CacheIdentity &want,
                                    bool sim_mismatch) {
    uint8_t want_uuid[16];
    effective_validation_uuid(want.pipeline_cache_uuid, sim_mismatch, want_uuid);
    return got_abi == want.translator_abi &&
           got_vendor == want.vendor_id &&
           got_device == want.device_id &&
           got_driver == want.driver_version &&
           std::memcmp(got_uuid, want_uuid, 16u) == 0;
}

/* Portable disk-level .g4spv / .g4vk / VkPipelineCache validator & self-healer
 * sharing exact binary header offsets with VkAdrenoContext (D-D7). */
inline uint32_t validate_or_heal_cache_dir(const char *cache_dir,
                                           const G4CacheIdentity &want,
                                           bool sim_mismatch) {
    if (!cache_dir || !cache_dir[0]) return 0u;
    const std::string base(cache_dir);
    const std::string spv_path = base + "/shaders_v1.g4spv";
    const std::string wal_path = spv_path + ".wal";
    const std::string vk_path  = base + "/gta4_vk_recipes_v1.g4vk";
    const std::string pso_path = base + "/gta4_vk_pso_v7.cache";
    uint32_t purged = 0u;

    uint8_t want_uuid[16];
    effective_validation_uuid(want.pipeline_cache_uuid, sim_mismatch, want_uuid);

    /* 1. shaders_v1.g4spv (G4SpvHeader = 56 bytes: magic=0x56505334, ver=1) */
    if (FILE *fp = std::fopen(spv_path.c_str(), "rb")) {
        uint8_t hdr[56]{};
        const size_t n = std::fread(hdr, 1u, sizeof(hdr), fp);
        std::fclose(fp);
        uint32_t magic = 0u, ver = 0u, abi = 0u, ven = 0u, dev = 0u, drv = 0u;
        if (n == sizeof(hdr)) {
            std::memcpy(&magic, hdr + 0u, 4u);
            std::memcpy(&ver,   hdr + 4u, 4u);
            std::memcpy(&abi,   hdr + 8u, 4u);
            std::memcpy(&ven,   hdr + 16u, 4u);
            std::memcpy(&dev,   hdr + 20u, 4u);
            std::memcpy(&drv,   hdr + 24u, 4u);
        }
        const bool ok = (n == sizeof(hdr)) &&
                        (magic == 0x56505334u) &&
                        (ver == 1u) &&
                        check_g4_cache_identity(abi, ven, dev, drv, hdr + 32u, want, sim_mismatch);
        if (!ok) {
            if (std::remove(spv_path.c_str()) == 0) ++purged;
            (void)std::remove(wal_path.c_str());
        }
    }

    /* 2. gta4_vk_recipes_v1.g4vk (G4VkHeader = 64 bytes: magic=0x4B563447, ver=1, layout=2) */
    if (FILE *fp = std::fopen(vk_path.c_str(), "rb")) {
        uint8_t hdr[64]{};
        const size_t n = std::fread(hdr, 1u, sizeof(hdr), fp);
        std::fclose(fp);
        uint32_t magic = 0u, ver = 0u, abi = 0u, lay = 0u, ven = 0u, dev = 0u, drv = 0u;
        if (n == sizeof(hdr)) {
            std::memcpy(&magic, hdr + 0u, 4u);
            std::memcpy(&ver,   hdr + 4u, 4u);
            std::memcpy(&abi,   hdr + 8u, 4u);
            std::memcpy(&lay,   hdr + 12u, 4u);
            std::memcpy(&ven,   hdr + 16u, 4u);
            std::memcpy(&dev,   hdr + 20u, 4u);
            std::memcpy(&drv,   hdr + 24u, 4u);
        }
        const bool ok = (n == sizeof(hdr)) &&
                        (magic == 0x4B563447u) &&
                        (ver == 1u) &&
                        (lay == 2u) &&
                        check_g4_cache_identity(abi, ven, dev, drv, hdr + 32u, want, sim_mismatch);
        if (!ok) {
            if (std::remove(vk_path.c_str()) == 0) ++purged;
        }
    }

    /* 3. VkPipelineCache HeaderVersionOne (32 bytes) */
    if (FILE *fp = std::fopen(pso_path.c_str(), "rb")) {
        uint8_t hdr[32]{};
        const size_t n = std::fread(hdr, 1u, sizeof(hdr), fp);
        std::fclose(fp);
        uint32_t hlen = 0u, hver = 0u, ven = 0u, dev = 0u;
        if (n == sizeof(hdr)) {
            std::memcpy(&hlen, hdr + 0u, 4u);
            std::memcpy(&hver, hdr + 4u, 4u);
            std::memcpy(&ven,  hdr + 8u, 4u);
            std::memcpy(&dev,  hdr + 12u, 4u);
        }
        const bool ok = (n == sizeof(hdr)) &&
                        (hlen >= 32u) &&
                        (hver == 1u) &&
                        (ven == want.vendor_id) &&
                        (dev == want.device_id) &&
                        (std::memcmp(hdr + 16u, want_uuid, 16u) == 0);
        if (!ok) {
            if (std::remove(pso_path.c_str()) == 0) ++purged;
        }
    }

    return purged;
}

} /* namespace gta4::vk_cache_guard */
#endif /* __cplusplus */

#endif /* GTA4_VULKAN_ADRENO_BACKEND_H */
