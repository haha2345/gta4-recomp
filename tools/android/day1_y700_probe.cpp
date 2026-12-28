// tools/android/day1_y700_probe.cpp
//
// Standalone Day-1 hardware, Vulkan 1.4 / VK_QCOM_* extension, ARMv9.2 ISA
// (SIGILL-guarded), THP/HugePage, RLIMIT_MEMLOCK, execmem, and forked
// io_uring_setup seccomp probe for Lenovo Legion Y700 Gen 5 (TB323FU / SM8850P).
//
// Build (NDK 28.2+):
//   $NDK_TOOLCHAIN_BIN/aarch64-linux-android35-clang++ -O2 -std=c++20 \
//       day1_y700_probe.cpp -ldl -o gta4_day1_probe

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
#ifndef VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM
#define VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM 0x00000008u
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

// ============================================================================
// Part A: Vulkan Driver / Extension / Memory Heap Probe
// ============================================================================
static void run_vk_probe() {
    std::printf("=== [PART A] Vulkan Driver / Extension / Heap Probe ===\n");
    void *vk = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!vk) {
        std::printf("  [ERR] dlopen(libvulkan.so) failed: %s\n", dlerror());
        return;
    }
    auto vkGetInstanceProcAddr_fn =
        reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(vk, "vkGetInstanceProcAddr"));
    if (!vkGetInstanceProcAddr_fn) {
        std::printf("  [ERR] vkGetInstanceProcAddr missing\n");
        dlclose(vk);
        return;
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
        // Fallback to 1.3
        app_info.apiVersion = VK_API_VERSION_1_3;
        res = vkCreateInstance_fn(&ici, nullptr, &instance);
    }
    if (res != VK_SUCCESS || !instance) {
        std::printf("  [ERR] vkCreateInstance failed: %d\n", static_cast<int>(res));
        dlclose(vk);
        return;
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

        // Queue families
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

        // Memory heaps & types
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

        // Device extensions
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
    }

    vkDestroyInstance_fn(instance, nullptr);
    dlclose(vk);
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

    // SIGILL-guarded live execution checks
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
        uint64_t want = fpcr_orig | (1UL << 0) | (1UL << 1) | (1UL << 2); // FIZ | AH | NEP
        __asm__ volatile("msr fpcr, %0\n isb" : : "r"(want));
        __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr_readback));
        __asm__ volatile("msr fpcr, %0\n isb" : : "r"(fpcr_orig));
    });
    bool sve2_ok = test_insn_no_sigill([]() {
        uint64_t vl = 0;
        __asm__ volatile(".arch armv9-a+sve2\n rdvl %0, #1\n" : "=r"(vl));
        volatile uint64_t sink = vl;
        (void)sink;
    });
    uint64_t svl_out = 0;
    bool sme_rdsvl_ok = test_insn_no_sigill([&]() {
        __asm__ volatile(".arch armv9.2-a+sme2\n rdsvl %0, #1\n" : "=r"(svl_out));
    });
    bool sme_sm_ok = test_insn_no_sigill([]() {
        __asm__ volatile(".arch armv9.2-a+sme2\n smstart sm\n smstop sm\n" : : : "memory");
    });

    std::printf("  Live SIGILL-guarded ISA probes:\n");
    std::printf("    CSSC (cnt)          : %s\n", cssc_ok ? "OK" : "SIGILL");
    std::printf("    MOPS (cpyfp/m/e)    : %s\n", mops_ok ? "OK" : "SIGILL");
    std::printf("    LRCPC3 (ldapur)     : %s\n", rcpc3_ok ? "OK" : "SIGILL");
    std::printf("    AFP FPCR (AH|FIZ|NEP): %s (orig=0x%lX readback=0x%lX latched=%d)\n",
                afp_fpcr_ok ? "OK" : "SIGILL",
                static_cast<unsigned long>(fpcr_orig),
                static_cast<unsigned long>(fpcr_readback),
                ((fpcr_readback & 0x7UL) == 0x7UL) ? 1 : 0);
    std::printf("    SVE2 (rdvl)         : %s\n", sve2_ok ? "OK" : "SIGILL");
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

    // MADV_HUGEPAGE test on 2 MiB-aligned anonymous mapping
    size_t sz = 4u * 1024u * 1024u;
    void *p = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) {
        uintptr_t aligned = (reinterpret_cast<uintptr_t>(p) + 0x1FFFFFull) & ~0x1FFFFFull;
        int mrc = madvise(reinterpret_cast<void *>(aligned), 2u * 1024u * 1024u, MADV_HUGEPAGE);
        std::printf("  madvise(MADV_HUGEPAGE, 2MiB): rc=%d errno=%d (%s)\n",
                    mrc, (mrc == 0 ? 0 : errno), (mrc == 0 ? "OK" : std::strerror(errno)));
        munmap(p, sz);
    }

    // execmem (anon RW -> RX) test
    void *xp = mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (xp != MAP_FAILED) {
        int prc = mprotect(xp, 65536, PROT_READ | PROT_EXEC);
        std::printf("  execmem mprotect(RW->RX): rc=%d errno=%d (%s)\n",
                    prc, (prc == 0 ? 0 : errno), (prc == 0 ? "OK" : std::strerror(errno)));
        munmap(xp, 65536);
    }

    // Forked io_uring_setup seccomp test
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

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    run_vk_probe();
    run_sys_probe();
    return 0;
}
