// tools/android/day1_y700_probe.cpp
//
// Standalone Day-1 hardware, Vulkan 1.4 / VK_QCOM_* extension, ARMv9.2 ISA
// (SIGILL-guarded), THP/HugePage, RLIMIT_MEMLOCK, execmem, forked
// io_uring_setup seccomp probe, AND Spike 2 headless VkDevice 4x5x3=60
// tile_memory_heap / tile_shading matrix probe for Lenovo Legion Y700 Gen 5
// (TB323FU / SM8850P).
//
// Build (NDK 28.2+):
//   $NDK_TOOLCHAIN_BIN/aarch64-linux-android35-clang++ -O2 -std=c++20 \
//       -Wall -Wextra -Werror \
//       -march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4 \
//       tools/android/day1_y700_probe.cpp -ldl -o build/android_arm64/gta4_day1_probe

#include <cerrno>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <set>
#include <string>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include <vulkan/vulkan.h>

#ifndef AT_HWCAP
#define AT_HWCAP 16
#endif
#ifndef AT_HWCAP2
#define AT_HWCAP2 26
#endif
#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif
#ifndef __NR_io_uring_setup
#define __NR_io_uring_setup 425
#endif
#ifndef VK_API_VERSION_1_4
#define VK_API_VERSION_1_4 VK_MAKE_API_VERSION(0, 1, 4, 0)
#endif

// Reused from runtime/d3d9_bridge/vulkan_adreno_backend.h (sType 1000547000..1000547004)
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
#endif

// VK_QCOM_tile_shading (sType 1000309000..1000309001)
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

static void print_file_line(const char *label, const char *path) {
    FILE *fp = std::fopen(path, "r");
    if (!fp) {
        std::printf("  %s: <unreadable: %s>\n", label, std::strerror(errno));
        return;
    }
    char buf[512]{};
    if (std::fgets(buf, sizeof(buf), fp)) {
        size_t len = std::strlen(buf);
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
            buf[--len] = '\0';
        }
        std::printf("  %s: %s\n", label, buf);
    } else {
        std::printf("  %s: <empty>\n", label);
    }
    std::fclose(fp);
}

static std::string json_escape(const char *s) {
    std::string out;
    if (!s) return out;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s); *p; ++p) {
        switch (*p) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (*p < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", *p);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(*p));
                }
                break;
        }
    }
    return out;
}

static VkDeviceSize align_up(VkDeviceSize val, VkDeviceSize align) {
    if (align <= 1u) return val;
    const VkDeviceSize rem = val % align;
    return (rem == 0u) ? val : (val + (align - rem));
}

// ============================================================================
// Part A: Vulkan Driver / Extension / Memory Heap + Spike 2 4x5x3=60 Matrix
// ============================================================================
static int run_tile_matrix_probe(
    PFN_vkGetInstanceProcAddr gipa,
    VkInstance instance,
    VkPhysicalDevice phys,
    const VkPhysicalDeviceProperties &props,
    const VkPhysicalDeviceDriverProperties &drv,
    const VkPhysicalDeviceMemoryProperties &mp,
    const std::set<std::string> &ext_map,
    const char *json_out_path) {
    const bool has_tile_heap_ext = ext_map.count(VK_QCOM_TILE_MEMORY_HEAP_EXTENSION_NAME) > 0;
    const bool has_tile_shading_ext = ext_map.count(VK_QCOM_TILE_SHADING_EXTENSION_NAME) > 0;

    auto vkGetFeats2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
        gipa(instance, "vkGetPhysicalDeviceFeatures2"));
    auto vkGetProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        gipa(instance, "vkGetPhysicalDeviceProperties2"));
    auto vkGetQProps = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    auto vkCreateDevice_fn = reinterpret_cast<PFN_vkCreateDevice>(
        gipa(instance, "vkCreateDevice"));
    auto vkGetDeviceProcAddr_fn = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        gipa(instance, "vkGetDeviceProcAddr"));

    VkPhysicalDeviceTileMemoryHeapFeaturesQCOM tmh_feat{};
    tmh_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_FEATURES_QCOM;
    VkPhysicalDeviceTileShadingFeaturesQCOM ts_feat{};
    ts_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_SHADING_FEATURES_QCOM;
    void *feat_chain = nullptr;
    if (has_tile_heap_ext) {
        tmh_feat.pNext = feat_chain;
        feat_chain = &tmh_feat;
    }
    if (has_tile_shading_ext) {
        ts_feat.pNext = feat_chain;
        feat_chain = &ts_feat;
    }
    VkPhysicalDeviceFeatures2 feats2{};
    feats2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    feats2.pNext = feat_chain;
    if (vkGetFeats2) {
        vkGetFeats2(phys, &feats2);
    }

    VkPhysicalDeviceTileMemoryHeapPropertiesQCOM tmh_props{};
    tmh_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_PROPERTIES_QCOM;
    VkPhysicalDeviceTileShadingPropertiesQCOM ts_props{};
    ts_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_SHADING_PROPERTIES_QCOM;
    void *prop_chain = nullptr;
    if (has_tile_heap_ext) {
        tmh_props.pNext = prop_chain;
        prop_chain = &tmh_props;
    }
    if (has_tile_shading_ext) {
        ts_props.pNext = prop_chain;
        prop_chain = &ts_props;
    }
    VkPhysicalDeviceProperties2 qprops2{};
    qprops2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    qprops2.pNext = prop_chain;
    if (vkGetProps2) {
        vkGetProps2(phys, &qprops2);
    }

    int32_t tile_heap_idx = -1;
    VkDeviceSize tile_heap_size = 0;
    for (uint32_t h = 0; h < mp.memoryHeapCount; ++h) {
        if (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM) {
            tile_heap_idx = static_cast<int32_t>(h);
            tile_heap_size = mp.memoryHeaps[h].size;
            break;
        }
    }
    int32_t tile_mem_type_idx = -1;
    for (uint32_t t = 0; t < mp.memoryTypeCount; ++t) {
        if (tile_heap_idx >= 0 && mp.memoryTypes[t].heapIndex == static_cast<uint32_t>(tile_heap_idx)) {
            tile_mem_type_idx = static_cast<int32_t>(t);
            break;
        }
    }

    uint32_t qcnt = 0;
    vkGetQProps(phys, &qcnt, nullptr);
    std::vector<VkQueueFamilyProperties> qps(qcnt);
    vkGetQProps(phys, &qcnt, qps.data());
    uint32_t gfx_qf = 0;
    for (uint32_t i = 0; i < qcnt; ++i) {
        if (qps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            gfx_qf = i;
            break;
        }
    }

    std::vector<const char *> enabled_exts;
    if (has_tile_heap_ext) enabled_exts.push_back(VK_QCOM_TILE_MEMORY_HEAP_EXTENSION_NAME);
    if (has_tile_shading_ext) enabled_exts.push_back(VK_QCOM_TILE_SHADING_EXTENSION_NAME);

    VkPhysicalDeviceTileMemoryHeapFeaturesQCOM en_tmh{};
    en_tmh.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_FEATURES_QCOM;
    en_tmh.tileMemoryHeap = tmh_feat.tileMemoryHeap;
    VkPhysicalDeviceTileShadingFeaturesQCOM en_ts{};
    en_ts.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_SHADING_FEATURES_QCOM;
    en_ts = ts_feat;
    en_ts.pNext = nullptr;

    void *dev_pnext = nullptr;
    if (has_tile_heap_ext && tmh_feat.tileMemoryHeap) {
        en_tmh.pNext = dev_pnext;
        dev_pnext = &en_tmh;
    }
    if (has_tile_shading_ext && ts_feat.tileShading) {
        en_ts.pNext = dev_pnext;
        dev_pnext = &en_ts;
    }

    const float qprio = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = gfx_qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &qprio;

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = dev_pnext;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(enabled_exts.size());
    dci.ppEnabledExtensionNames = enabled_exts.empty() ? nullptr : enabled_exts.data();

    VkDevice device = VK_NULL_HANDLE;
    const VkResult dev_rc = vkCreateDevice_fn(phys, &dci, nullptr, &device);
    if (dev_rc != VK_SUCCESS || !device) {
        std::printf("  [ERR] headless vkCreateDevice failed: %d\n", static_cast<int>(dev_rc));
        return 1;
    }

    auto vkDestroyDevice_fn = reinterpret_cast<PFN_vkDestroyDevice>(
        vkGetDeviceProcAddr_fn(device, "vkDestroyDevice"));
    auto vkCreateImage_fn = reinterpret_cast<PFN_vkCreateImage>(
        vkGetDeviceProcAddr_fn(device, "vkCreateImage"));
    auto vkDestroyImage_fn = reinterpret_cast<PFN_vkDestroyImage>(
        vkGetDeviceProcAddr_fn(device, "vkDestroyImage"));
    auto vkGetImageMemReq2_fn = reinterpret_cast<PFN_vkGetImageMemoryRequirements2>(
        vkGetDeviceProcAddr_fn(device, "vkGetImageMemoryRequirements2"));
    auto vkAllocateMemory_fn = reinterpret_cast<PFN_vkAllocateMemory>(
        vkGetDeviceProcAddr_fn(device, "vkAllocateMemory"));
    auto vkFreeMemory_fn = reinterpret_cast<PFN_vkFreeMemory>(
        vkGetDeviceProcAddr_fn(device, "vkFreeMemory"));
    auto vkBindImageMemory_fn = reinterpret_cast<PFN_vkBindImageMemory>(
        vkGetDeviceProcAddr_fn(device, "vkBindImageMemory"));

    struct FmtEntry { const char *name; VkFormat fmt; };
    struct ResEntry { uint32_t w; uint32_t h; };
    struct UsageEntry { const char *name; VkImageUsageFlags flags; };

    const FmtEntry kFormats[] = {
        {"VK_FORMAT_A2R10G10B10_UNORM_PACK32", VK_FORMAT_A2R10G10B10_UNORM_PACK32},
        {"VK_FORMAT_B10G11R11_UFLOAT_PACK32",  VK_FORMAT_B10G11R11_UFLOAT_PACK32},
        {"VK_FORMAT_R8G8B8A8_UNORM",           VK_FORMAT_R8G8B8A8_UNORM},
        {"VK_FORMAT_R16G16B16A16_SFLOAT",      VK_FORMAT_R16G16B16A16_SFLOAT},
    };
    const ResEntry kResolutions[] = {
        {1398u, 876u},
        {1520u, 952u},
        {1702u, 1066u},
        {2128u, 1332u},
        {3040u, 1904u},
    };
    const UsageEntry kUsages[] = {
        {"COLOR|INPUT",   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT},
        {"COLOR",         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT},
        {"COLOR|SAMPLED", VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT},
    };

    FILE *fp = std::fopen(json_out_path, "w");
    if (!fp) {
        std::printf("  [ERR] Failed to open %s for writing: %s\n", json_out_path, std::strerror(errno));
        vkDestroyDevice_fn(device, nullptr);
        return 1;
    }

    std::fprintf(fp, "{\n");
    std::fprintf(fp, "  \"device_name\": \"%s\",\n", json_escape(props.deviceName).c_str());
    std::fprintf(fp, "  \"vendor_id\": \"0x%04X\",\n", props.vendorID);
    std::fprintf(fp, "  \"device_id\": \"0x%04X\",\n", props.deviceID);
    std::fprintf(fp, "  \"driver_version\": \"0x%08X\",\n", props.driverVersion);
    std::fprintf(fp, "  \"driver_info\": \"%s\",\n", json_escape(drv.driverInfo).c_str());
    std::fprintf(fp, "  \"tile_memory_heap_ext\": %s,\n", has_tile_heap_ext ? "true" : "false");
    std::fprintf(fp, "  \"tile_shading_ext\": %s,\n", has_tile_shading_ext ? "true" : "false");
    std::fprintf(fp, "  \"tile_memory_heap_index\": %d,\n", tile_heap_idx);
    std::fprintf(fp, "  \"tile_memory_type_index\": %d,\n", tile_mem_type_idx);
    std::fprintf(fp, "  \"tile_memory_heap_size_bytes\": %llu,\n", static_cast<unsigned long long>(tile_heap_size));
    std::fprintf(fp, "  \"tile_memory_heap_features\": {\"tileMemoryHeap\": %s},\n",
                 tmh_feat.tileMemoryHeap ? "true" : "false");
    std::fprintf(fp, "  \"tile_memory_heap_properties\": {\"queueSubmitBoundary\": %s, \"tileBufferTransfers\": %s},\n",
                 tmh_props.queueSubmitBoundary ? "true" : "false",
                 tmh_props.tileBufferTransfers ? "true" : "false");
    std::fprintf(fp, "  \"tile_shading_features\": {\n");
    std::fprintf(fp, "    \"tileShading\": %s,\n", ts_feat.tileShading ? "true" : "false");
    std::fprintf(fp, "    \"tileShadingFragmentStage\": %s,\n", ts_feat.tileShadingFragmentStage ? "true" : "false");
    std::fprintf(fp, "    \"tileShadingColorAttachments\": %s,\n", ts_feat.tileShadingColorAttachments ? "true" : "false");
    std::fprintf(fp, "    \"tileShadingDepthAttachments\": %s,\n", ts_feat.tileShadingDepthAttachments ? "true" : "false");
    std::fprintf(fp, "    \"tileShadingInputAttachments\": %s,\n", ts_feat.tileShadingInputAttachments ? "true" : "false");
    std::fprintf(fp, "    \"tileShadingSampledAttachments\": %s,\n", ts_feat.tileShadingSampledAttachments ? "true" : "false");
    std::fprintf(fp, "    \"tileShadingPerTileDraw\": %s,\n", ts_feat.tileShadingPerTileDraw ? "true" : "false");
    std::fprintf(fp, "    \"tileShadingPerTileDispatch\": %s,\n", ts_feat.tileShadingPerTileDispatch ? "true" : "false");
    std::fprintf(fp, "    \"tileShadingApron\": %s\n", ts_feat.tileShadingApron ? "true" : "false");
    std::fprintf(fp, "  },\n");
    std::fprintf(fp, "  \"tile_shading_properties\": {\n");
    std::fprintf(fp, "    \"maxApronSize\": %u,\n", ts_props.maxApronSize);
    std::fprintf(fp, "    \"preferNonCoherent\": %s,\n", ts_props.preferNonCoherent ? "true" : "false");
    std::fprintf(fp, "    \"tileGranularity\": [%u, %u],\n", ts_props.tileGranularity.width, ts_props.tileGranularity.height);
    std::fprintf(fp, "    \"maxTileShadingRate\": [%u, %u]\n", ts_props.maxTileShadingRate.width, ts_props.maxTileShadingRate.height);
    std::fprintf(fp, "  },\n");
    std::fprintf(fp, "  \"matrix\": [\n");

    const uint32_t kTotalEntries = 4u * 5u * 3u;
    uint32_t entry_idx = 0u;
    for (const auto &f : kFormats) {
        for (const auto &r : kResolutions) {
            for (const auto &u : kUsages) {
                VkImageUsageFlags usage = u.flags;
                if (has_tile_heap_ext && tmh_feat.tileMemoryHeap) {
                    usage |= VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM;
                }

                VkImageCreateInfo ici{};
                ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
                ici.imageType = VK_IMAGE_TYPE_2D;
                ici.format = f.fmt;
                ici.extent = {r.w, r.h, 1u};
                ici.mipLevels = 1u;
                ici.arrayLayers = 1u;
                ici.samples = VK_SAMPLE_COUNT_1_BIT;
                ici.tiling = VK_IMAGE_TILING_OPTIMAL;
                ici.usage = usage;
                ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
                ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

                VkImage img = VK_NULL_HANDLE;
                VkResult crc = vkCreateImage_fn(device, &ici, nullptr, &img);
                VkDeviceSize req_size = 0, req_align = 0, tile_size = 0, tile_align = 0;
                uint32_t type_bits = 0;
                bool type_ok = false;
                int32_t slots_fit_heap2 = 0;
                VkResult bind_rc_3 = VK_ERROR_UNKNOWN;
                VkResult bind_rc_2 = VK_ERROR_UNKNOWN;
                VkResult bind_rc_1 = VK_ERROR_UNKNOWN;

                if (crc == VK_SUCCESS && img != VK_NULL_HANDLE) {
                    VkTileMemoryRequirementsQCOM tmr{};
                    tmr.sType = VK_STRUCTURE_TYPE_TILE_MEMORY_REQUIREMENTS_QCOM;
                    VkMemoryRequirements2 mr2{};
                    mr2.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
                    mr2.pNext = has_tile_heap_ext ? &tmr : nullptr;

                    VkImageMemoryRequirementsInfo2 info2{};
                    info2.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2;
                    info2.image = img;
                    vkGetImageMemReq2_fn(device, &info2, &mr2);

                    req_size = mr2.memoryRequirements.size;
                    req_align = mr2.memoryRequirements.alignment;
                    type_bits = mr2.memoryRequirements.memoryTypeBits;
                    tile_size = tmr.size;
                    tile_align = tmr.alignment;
                    type_ok = (tile_mem_type_idx >= 0) && ((type_bits & (1u << tile_mem_type_idx)) != 0u);
                    vkDestroyImage_fn(device, img, nullptr);

                    // Real 3 -> 2 -> 1 simultaneous vkAllocateMemory + vkBindImageMemory on tile heap type
                    if (type_ok && tile_mem_type_idx >= 0 && has_tile_heap_ext && tmh_feat.tileMemoryHeap) {
                        const VkDeviceSize slot_sz = (tile_size > 0) ? tile_size : req_size;
                        const VkDeviceSize slot_al = (tile_align > 0) ? tile_align : req_align;
                        for (int32_t count = 3; count >= 1; --count) {
                            std::vector<VkImage> imgs(static_cast<size_t>(count), VK_NULL_HANDLE);
                            VkResult test_rc = VK_SUCCESS;
                            VkDeviceSize total_sz = 0;
                            std::vector<VkDeviceSize> offsets(static_cast<size_t>(count), 0);
                            for (int32_t i = 0; i < count; ++i) {
                                test_rc = vkCreateImage_fn(device, &ici, nullptr, &imgs[static_cast<size_t>(i)]);
                                if (test_rc != VK_SUCCESS) break;
                                total_sz = align_up(total_sz, slot_al);
                                offsets[static_cast<size_t>(i)] = total_sz;
                                total_sz += slot_sz;
                            }
                            VkDeviceMemory mem = VK_NULL_HANDLE;
                            if (test_rc == VK_SUCCESS) {
                                VkMemoryAllocateInfo mai{};
                                mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                                mai.allocationSize = total_sz;
                                mai.memoryTypeIndex = static_cast<uint32_t>(tile_mem_type_idx);
                                test_rc = vkAllocateMemory_fn(device, &mai, nullptr, &mem);
                            }
                            if (test_rc == VK_SUCCESS && mem != VK_NULL_HANDLE) {
                                for (int32_t i = 0; i < count; ++i) {
                                    test_rc = vkBindImageMemory_fn(
                                        device, imgs[static_cast<size_t>(i)], mem, offsets[static_cast<size_t>(i)]);
                                    if (test_rc != VK_SUCCESS) break;
                                }
                            }
                            if (mem != VK_NULL_HANDLE) {
                                vkFreeMemory_fn(device, mem, nullptr);
                            }
                            for (VkImage im : imgs) {
                                if (im != VK_NULL_HANDLE) vkDestroyImage_fn(device, im, nullptr);
                            }
                            if (count == 3) bind_rc_3 = test_rc;
                            else if (count == 2) bind_rc_2 = test_rc;
                            else if (count == 1) bind_rc_1 = test_rc;
                            if (test_rc == VK_SUCCESS && slots_fit_heap2 == 0) {
                                slots_fit_heap2 = count;
                            }
                        }
                    }
                }

                ++entry_idx;
                std::fprintf(
                    fp,
                    "    {\"format\":\"%s\",\"width\":%u,\"height\":%u,\"usage\":\"%s\","
                    "\"create_rc\":%d,\"mem_req_size\":%llu,\"mem_req_alignment\":%llu,"
                    "\"tile_req_size\":%llu,\"tile_req_alignment\":%llu,"
                    "\"type_bits\":\"0x%X\",\"type_ok\":%s,\"slots_fit_heap2\":%d,"
                    "\"bind_rc_3\":%d,\"bind_rc_2\":%d,\"bind_rc_1\":%d}%s\n",
                    f.name, r.w, r.h, u.name,
                    static_cast<int>(crc),
                    static_cast<unsigned long long>(req_size),
                    static_cast<unsigned long long>(req_align),
                    static_cast<unsigned long long>(tile_size),
                    static_cast<unsigned long long>(tile_align),
                    type_bits,
                    type_ok ? "true" : "false",
                    slots_fit_heap2,
                    static_cast<int>(bind_rc_3),
                    static_cast<int>(bind_rc_2),
                    static_cast<int>(bind_rc_1),
                    (entry_idx < kTotalEntries) ? "," : "");
            }
        }
    }

    std::fprintf(fp, "  ]\n}\n");
    std::fclose(fp);
    vkDestroyDevice_fn(device, nullptr);
    std::printf("  [OK] Wrote %u tile matrix entries to %s\n", entry_idx, json_out_path);
    return 0;
}

static int run_vk_probe(const char *tile_matrix_json_path) {
    std::printf("=== [PART A] Vulkan Driver / Extension / Heap Probe ===\n");
    void *vk = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!vk) {
        std::printf("  [ERR] dlopen(libvulkan.so) failed: %s\n", dlerror());
        return tile_matrix_json_path ? 1 : 0;
    }
    auto vkGetInstanceProcAddr_fn =
        reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(vk, "vkGetInstanceProcAddr"));
    if (!vkGetInstanceProcAddr_fn) {
        std::printf("  [ERR] vkGetInstanceProcAddr missing\n");
        dlclose(vk);
        return tile_matrix_json_path ? 1 : 0;
    }

    auto vkEnumInstVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        vkGetInstanceProcAddr_fn(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
    uint32_t inst_ver = VK_API_VERSION_1_0;
    if (vkEnumInstVer) {
        vkEnumInstVer(&inst_ver);
    }
    std::printf("  Instance API version: %u.%u.%u (0x%08X)\n",
                VK_API_VERSION_MAJOR(inst_ver),
                VK_API_VERSION_MINOR(inst_ver),
                VK_API_VERSION_PATCH(inst_ver),
                inst_ver);

    auto vkEnumInstExt = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        vkGetInstanceProcAddr_fn(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
    if (vkEnumInstExt) {
        uint32_t cnt = 0;
        if (vkEnumInstExt(nullptr, &cnt, nullptr) == VK_SUCCESS && cnt > 0) {
            std::vector<VkExtensionProperties> exts(cnt);
            vkEnumInstExt(nullptr, &cnt, exts.data());
            std::printf("  Instance extensions (%u):", cnt);
            for (const auto &e : exts) {
                std::printf(" %s", e.extensionName);
            }
            std::printf("\n");
        }
    }

    uint32_t req_ver = (inst_ver >= VK_API_VERSION_1_4) ? VK_API_VERSION_1_4
                     : (inst_ver >= VK_API_VERSION_1_3) ? VK_API_VERSION_1_3
                     : VK_API_VERSION_1_1;

    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "gta4_day1_probe";
    app_info.applicationVersion = 1;
    app_info.pEngineName = "gta4_day1_probe";
    app_info.engineVersion = 1;
    app_info.apiVersion = req_ver;

    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app_info;

    auto vkCreateInstance_fn = reinterpret_cast<PFN_vkCreateInstance>(
        vkGetInstanceProcAddr_fn(VK_NULL_HANDLE, "vkCreateInstance"));
    VkInstance instance = VK_NULL_HANDLE;
    VkResult res = vkCreateInstance_fn(&ici, nullptr, &instance);
    if (res != VK_SUCCESS) {
        app_info.apiVersion = VK_API_VERSION_1_3;
        res = vkCreateInstance_fn(&ici, nullptr, &instance);
    }
    if (res != VK_SUCCESS || !instance) {
        std::printf("  [ERR] vkCreateInstance failed: %d\n", static_cast<int>(res));
        dlclose(vk);
        return tile_matrix_json_path ? 1 : 0;
    }

    auto vkDestroyInstance_fn = reinterpret_cast<PFN_vkDestroyInstance>(
        vkGetInstanceProcAddr_fn(instance, "vkDestroyInstance"));
    auto vkEnumPhys = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        vkGetInstanceProcAddr_fn(instance, "vkEnumeratePhysicalDevices"));
    auto vkGetProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        vkGetInstanceProcAddr_fn(instance, "vkGetPhysicalDeviceProperties2"));
    auto vkGetMemProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(
        vkGetInstanceProcAddr_fn(instance, "vkGetPhysicalDeviceMemoryProperties2"));
    auto vkEnumDevExt = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        vkGetInstanceProcAddr_fn(instance, "vkEnumerateDeviceExtensionProperties"));
    auto vkGetQProps = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        vkGetInstanceProcAddr_fn(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));

    uint32_t dev_cnt = 0;
    vkEnumPhys(instance, &dev_cnt, nullptr);
    std::vector<VkPhysicalDevice> devs(dev_cnt);
    if (dev_cnt > 0) {
        vkEnumPhys(instance, &dev_cnt, devs.data());
    }
    std::printf("  Physical devices: %u\n", dev_cnt);

    const char *kHighlightExts[] = {
        "VK_QCOM_tile_memory_heap",
        "VK_QCOM_tile_properties",
        "VK_QCOM_tile_shading",
        "VK_QCOM_render_pass_transform",
        "VK_QCOM_render_pass_shader_resolve",
        "VK_QCOM_render_pass_store_ops",
        "VK_QCOM_fragment_density_map_offset",
        "VK_EXT_fragment_density_map",
        "VK_EXT_fragment_density_map2",
        "VK_EXT_shader_object",
        "VK_EXT_graphics_pipeline_library",
        "VK_KHR_pipeline_library",
        "VK_KHR_dynamic_rendering_local_read",
        "VK_KHR_load_store_op_none",
        "VK_EXT_swapchain_maintenance1",
        "VK_KHR_swapchain_maintenance1",
        "VK_EXT_present_timing",
        "VK_GOOGLE_display_timing",
        "VK_KHR_present_wait",
        "VK_KHR_present_wait2",
        "VK_EXT_descriptor_buffer",
        "VK_EXT_multi_draw",
        "VK_EXT_extended_dynamic_state3",
        "VK_KHR_maintenance5",
        "VK_KHR_maintenance6",
        "VK_KHR_maintenance7",
        "VK_KHR_maintenance8",
        "VK_EXT_shader_stencil_export",
        "VK_KHR_shader_float_controls2",
        "VK_EXT_attachment_feedback_loop_layout",
        "VK_KHR_unified_image_layouts",
    };

    int matrix_rc = tile_matrix_json_path ? 1 : 0;
    for (uint32_t d = 0; d < dev_cnt; ++d) {
        VkPhysicalDeviceDriverProperties drv{};
        drv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        VkPhysicalDeviceProperties2 props2{};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &drv;
        vkGetProps2(devs[d], &props2);

        const auto &p = props2.properties;
        std::printf("\n  [Device %u] %s\n", d, p.deviceName);
        std::printf("    vendorID=0x%04X deviceID=0x%04X driverVersion=0x%08X\n",
                    p.vendorID, p.deviceID, p.driverVersion);
        std::printf("    apiVersion=%u.%u.%u (0x%08X)\n",
                    VK_API_VERSION_MAJOR(p.apiVersion),
                    VK_API_VERSION_MINOR(p.apiVersion),
                    VK_API_VERSION_PATCH(p.apiVersion),
                    p.apiVersion);
        std::printf("    driverID=%u driverName='%s' driverInfo='%s'\n",
                    static_cast<unsigned>(drv.driverID), drv.driverName, drv.driverInfo);
        std::printf("    conformanceVersion=%u.%u.%u.%u\n",
                    drv.conformanceVersion.major, drv.conformanceVersion.minor,
                    drv.conformanceVersion.subminor, drv.conformanceVersion.patch);

        uint32_t qcnt = 0;
        vkGetQProps(devs[d], &qcnt, nullptr);
        std::vector<VkQueueFamilyProperties> qps(qcnt);
        vkGetQProps(devs[d], &qcnt, qps.data());
        for (uint32_t qi = 0; qi < qcnt; ++qi) {
            std::printf("    QueueFamily[%u]: count=%u flags=0x%X (G=%d C=%d T=%d S=%d)\n",
                        qi, qps[qi].queueCount, qps[qi].queueFlags,
                        !!(qps[qi].queueFlags & VK_QUEUE_GRAPHICS_BIT),
                        !!(qps[qi].queueFlags & VK_QUEUE_COMPUTE_BIT),
                        !!(qps[qi].queueFlags & VK_QUEUE_TRANSFER_BIT),
                        !!(qps[qi].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT));
        }

        VkPhysicalDeviceMemoryProperties2 mprops2{};
        mprops2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
        vkGetMemProps2(devs[d], &mprops2);
        const auto &mp = mprops2.memoryProperties;
        std::printf("    MemoryHeaps (%u):\n", mp.memoryHeapCount);
        for (uint32_t h = 0; h < mp.memoryHeapCount; ++h) {
            const double mib = static_cast<double>(mp.memoryHeaps[h].size) / (1024.0 * 1024.0);
            const VkMemoryHeapFlags hf = mp.memoryHeaps[h].flags;
            std::printf("      Heap[%u]: %.2f MiB (flags=0x%X%s%s)\n",
                        h, mib, hf,
                        (hf & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? " DEVICE_LOCAL" : "",
                        (hf & VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM) ? " TILE_MEMORY_BIT_QCOM" : "");
        }
        std::printf("    MemoryTypes (%u):\n", mp.memoryTypeCount);
        for (uint32_t t = 0; t < mp.memoryTypeCount; ++t) {
            const auto &mt = mp.memoryTypes[t];
            std::printf("      Type[%u]: heap=%u flags=0x%X (%s%s%s%s%s%s)\n",
                        t, mt.heapIndex, mt.propertyFlags,
                        (mt.propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? "DL " : "",
                        (mt.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? "HV " : "",
                        (mt.propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? "HCOH " : "",
                        (mt.propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? "HC " : "",
                        (mt.propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) ? "LAZY " : "",
                        (mt.propertyFlags & VK_MEMORY_PROPERTY_PROTECTED_BIT) ? "PROT " : "");
        }

        uint32_t ecnt = 0;
        vkEnumDevExt(devs[d], nullptr, &ecnt, nullptr);
        std::vector<VkExtensionProperties> dev_exts(ecnt);
        vkEnumDevExt(devs[d], nullptr, &ecnt, dev_exts.data());
        std::set<std::string> ext_map;
        std::vector<std::string> qcom_exts;
        for (const auto &e : dev_exts) {
            ext_map.insert(e.extensionName);
            if (std::strncmp(e.extensionName, "VK_QCOM_", 8) == 0) {
                qcom_exts.emplace_back(std::string(e.extensionName) + " (v" + std::to_string(e.specVersion) + ")");
            }
        }
        std::printf("    Device extensions total: %u\n", ecnt);
        std::printf("    --- Target Extension Matrix ---\n");
        for (const char *name : kHighlightExts) {
            std::printf("      %-42s : %s\n", name, ext_map.count(name) ? "YES" : "NO");
        }
        std::printf("    --- All VK_QCOM_* Extensions (%zu) ---\n", qcom_exts.size());
        for (const auto &qe : qcom_exts) {
            std::printf("      %s\n", qe.c_str());
        }

        if (tile_matrix_json_path && d == 0) {
            matrix_rc = run_tile_matrix_probe(
                vkGetInstanceProcAddr_fn, instance, devs[d], p, drv, mp, ext_map, tile_matrix_json_path);
        }
    }

    vkDestroyInstance_fn(instance, nullptr);
    dlclose(vk);
    return matrix_rc;
}

// ============================================================================
// Part B: ARMv9.2 ISA (SIGILL-guarded), THP, MEMLOCK, execmem, io_uring Probe
// ============================================================================
static sigjmp_buf g_sigill_env;
static volatile sig_atomic_t g_in_probe = 0;

static void sigill_handler(int /*sig*/) {
    if (g_in_probe) {
        siglongjmp(g_sigill_env, 1);
    }
    _exit(128 + SIGILL);
}

template <typename Fn>
static bool test_insn_no_sigill(Fn &&fn) {
    struct sigaction sa{}, old_sa{};
    sa.sa_handler = sigill_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGILL, &sa, &old_sa);
    bool ok = false;
    g_in_probe = 1;
    if (sigsetjmp(g_sigill_env, 1) == 0) {
        fn();
        ok = true;
    }
    g_in_probe = 0;
    sigaction(SIGILL, &old_sa, nullptr);
    return ok;
}

static void run_sys_probe() {
    std::printf("\n=== [PART B] ARMv9.2 ISA / THP / execmem / io_uring Probe ===\n");
    unsigned long hwcap = getauxval(AT_HWCAP);
    unsigned long hwcap2 = getauxval(AT_HWCAP2);
    std::printf("  AT_HWCAP  = 0x%016lX\n", hwcap);
    std::printf("  AT_HWCAP2 = 0x%016lX\n", hwcap2);

    struct HwBit { const char *name; unsigned long bit; };
    const HwBit bits[] = {
        {"SVE2",       1UL << 1},
        {"AFP",        1UL << 20},
        {"RPRES",      1UL << 21},
        {"SME",        1UL << 23},
        {"SME_F32F32", 1UL << 29},
        {"CSSC",       1UL << 34},
        {"SME2",       1UL << 37},
        {"MOPS",       1UL << 43},
        {"LRCPC3",     1UL << 46},
    };
    for (const auto &b : bits) {
        std::printf("    HWCAP2.%-11s : %d\n", b.name, (hwcap2 & b.bit) ? 1 : 0);
    }

#ifdef GTA4_PROBE_WITH_FORBIDDEN_ISA
    bool cssc_ok = test_insn_no_sigill([]() {
        uint64_t in = 0xF0F055AAULL, out = 0;
        __asm__ volatile(".arch armv9.2-a+cssc\n cnt %0, %1\n" : "=r"(out) : "r"(in));
        volatile uint64_t sink = out;
        (void)sink;
    });
    bool mops_ok = test_insn_no_sigill([]() {
        alignas(16) uint8_t src[64]{}, dst[64]{};
        src[0] = 0x5A;
        void *d = dst;
        const void *s = src;
        uint64_t n = 64;
        __asm__ volatile(
            ".arch armv9.2-a+mops\n"
            "cpyfp [%0]!, [%1]!, %2!\n"
            "cpyfm [%0]!, [%1]!, %2!\n"
            "cpyfe [%0]!, [%1]!, %2!\n"
            : "+r"(d), "+r"(s), "+r"(n)
            :
            : "memory", "cc");
        volatile uint8_t sink = dst[0];
        (void)sink;
    });
#endif
    bool rcpc3_ok = test_insn_no_sigill([]() {
        alignas(8) uint32_t val = 123;
        uint32_t out = 0;
        __asm__ volatile(".arch armv9.2-a+rcpc3\n ldapur %w0, [%1]\n" : "=r"(out) : "r"(&val));
        volatile uint32_t sink = out;
        (void)sink;
    });
    uint64_t fpcr_orig = 0, fpcr_readback = 0;
    bool afp_fpcr_ok = test_insn_no_sigill([&]() {
        __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr_orig));
        uint64_t want = fpcr_orig | (1UL << 0) | (1UL << 1) | (1UL << 2);
        __asm__ volatile("msr fpcr, %0\n isb" : : "r"(want));
        __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr_readback));
        __asm__ volatile("msr fpcr, %0\n isb" : : "r"(fpcr_orig));
    });
#ifdef GTA4_PROBE_WITH_FORBIDDEN_ISA
    bool sve2_ok = test_insn_no_sigill([]() {
        uint64_t vl = 0;
        __asm__ volatile(".arch armv9-a+sve2\n rdvl %0, #1\n" : "=r"(vl));
        volatile uint64_t sink = vl;
        (void)sink;
    });
#endif
    uint64_t svl_out = 0;
    bool sme_rdsvl_ok = test_insn_no_sigill([&]() {
        __asm__ volatile(".arch armv9.2-a+sme2\n rdsvl %0, #1\n" : "=r"(svl_out));
    });
    bool sme_sm_ok = test_insn_no_sigill([]() {
        __asm__ volatile(".arch armv9.2-a+sme2\n smstart sm\n smstop sm\n" : : : "memory");
    });

    std::printf("  Live SIGILL-guarded ISA probes:\n");
#ifdef GTA4_PROBE_WITH_FORBIDDEN_ISA
    std::printf("    CSSC (cnt)          : %s\n", cssc_ok ? "OK" : "SIGILL");
    std::printf("    MOPS (cpyfp/m/e)    : %s\n", mops_ok ? "OK" : "SIGILL");
#else
    std::printf("    CSSC (cnt)          : SKIPPED (built with +nosve; pass -DGTA4_PROBE_WITH_FORBIDDEN_ISA to execute live SIGILL probe)\n");
    std::printf("    MOPS (cpyfp/m/e)    : SKIPPED (built with +nosve; pass -DGTA4_PROBE_WITH_FORBIDDEN_ISA to execute live SIGILL probe)\n");
#endif
    std::printf("    LRCPC3 (ldapur)     : %s\n", rcpc3_ok ? "OK" : "SIGILL");
    std::printf("    AFP FPCR (AH|FIZ|NEP): %s (orig=0x%lX readback=0x%lX latched=%d)\n",
                afp_fpcr_ok ? "OK" : "SIGILL",
                static_cast<unsigned long>(fpcr_orig),
                static_cast<unsigned long>(fpcr_readback),
                ((fpcr_readback & 0x7UL) == 0x7UL) ? 1 : 0);
#ifdef GTA4_PROBE_WITH_FORBIDDEN_ISA
    std::printf("    SVE2 (rdvl)         : %s\n", sve2_ok ? "OK" : "SIGILL");
#else
    std::printf("    SVE2 (rdvl)         : SKIPPED (built with +nosve; pass -DGTA4_PROBE_WITH_FORBIDDEN_ISA to execute live SIGILL probe)\n");
#endif
    std::printf("    SME2 (rdsvl)        : %s (svl=%llu B)\n",
                sme_rdsvl_ok ? "OK" : "SIGILL",
                static_cast<unsigned long long>(svl_out));
    std::printf("    SME2 (smstart/stop) : %s\n", sme_sm_ok ? "OK" : "SIGILL");

    std::printf("  Page size: %ld bytes\n", sysconf(_SC_PAGESIZE));
    print_file_line("THP enabled", "/sys/kernel/mm/transparent_hugepage/enabled");
    print_file_line("THP defrag",  "/sys/kernel/mm/transparent_hugepage/defrag");

    struct rlimit rl{};
    if (getrlimit(RLIMIT_MEMLOCK, &rl) == 0) {
        std::printf("  RLIMIT_MEMLOCK: cur=%llu max=%llu bytes\n",
                    static_cast<unsigned long long>(rl.rlim_cur),
                    static_cast<unsigned long long>(rl.rlim_max));
    } else {
        std::printf("  RLIMIT_MEMLOCK: error (%s)\n", std::strerror(errno));
    }

    size_t sz = 4u * 1024u * 1024u;
    void *p = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) {
        uintptr_t aligned = (reinterpret_cast<uintptr_t>(p) + 0x1FFFFFull) & ~0x1FFFFFull;
        int mrc = madvise(reinterpret_cast<void *>(aligned), 2u * 1024u * 1024u, MADV_HUGEPAGE);
        std::printf("  madvise(MADV_HUGEPAGE, 2MiB): rc=%d errno=%d (%s)\n",
                    mrc, (mrc == 0 ? 0 : errno), (mrc == 0 ? "OK" : std::strerror(errno)));
        munmap(p, sz);
    }

    void *xp = mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (xp != MAP_FAILED) {
        int prc = mprotect(xp, 65536, PROT_READ | PROT_EXEC);
        std::printf("  execmem mprotect(RW->RX): rc=%d errno=%d (%s)\n",
                    prc, (prc == 0 ? 0 : errno), (prc == 0 ? "OK" : std::strerror(errno)));
        munmap(xp, 65536);
    }

    pid_t pid = fork();
    if (pid == 0) {
        uint8_t params[120]{};
        long fd = syscall(__NR_io_uring_setup, 4, params);
        int e = (fd < 0) ? errno : 0;
        if (fd >= 0) close(static_cast<int>(fd));
        _exit((fd >= 0) ? 0 : (e > 0 && e < 126 ? e : 126));
    } else if (pid > 0) {
        int status = 0;
        waitpid(pid, &status, 0);
        if (WIFSIGNALED(status)) {
            std::printf("  io_uring_setup (forked): BLOCKED by signal %d (%s)\n",
                        WTERMSIG(status), strsignal(WTERMSIG(status)));
        } else if (WIFEXITED(status)) {
            int code = WEXITSTATUS(status);
            if (code == 0) {
                std::printf("  io_uring_setup (forked): ALLOWED\n");
            } else {
                std::printf("  io_uring_setup (forked): DENIED errno=%d (%s)\n",
                            code, std::strerror(code));
            }
        }
    }
}

int main(int argc, char **argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char *tile_matrix_json = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--tile-matrix-json") == 0 && i + 1 < argc) {
            tile_matrix_json = argv[++i];
        } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            std::printf("Usage: %s [--tile-matrix-json <out.json>]\n", argv[0]);
            return 0;
        }
    }
    const int vk_rc = run_vk_probe(tile_matrix_json);
    if (!tile_matrix_json) {
        run_sys_probe();
    }
    return vk_rc;
}
