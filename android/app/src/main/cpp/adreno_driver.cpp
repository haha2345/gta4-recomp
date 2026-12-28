// android/app/src/main/cpp/adreno_driver.cpp
//
// Vulkan driver loader for Lenovo Legion Y700 Gen 5 (TB323FU) (Adreno (TM) 840).
// Configures stock Android Adreno (TM) 840 system libvulkan.so + DXVK environment
// variables (with optional archive extraction support when GTA4_HAVE_ADRENOTOOLS=1)
// before Vulkan / D3D9 initialization.

#include "adreno_driver.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>

#ifdef __ANDROID__
#include <android/log.h>
#define GTA4_DRV_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "GTA4Adreno", __VA_ARGS__)
#define GTA4_DRV_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "GTA4Adreno", __VA_ARGS__)
#define GTA4_DRV_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "GTA4Adreno", __VA_ARGS__)
#else
#define GTA4_DRV_LOGI(...) do { std::fprintf(stdout, "[GTA4Adreno] " __VA_ARGS__); std::fputc('\n', stdout); } while (0)
#define GTA4_DRV_LOGW(...) do { std::fprintf(stderr, "[GTA4Adreno WARN] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#define GTA4_DRV_LOGE(...) do { std::fprintf(stderr, "[GTA4Adreno ERR] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#endif

#if defined(GTA4_HAVE_ADRENOTOOLS) && defined(__ANDROID__) && defined(__aarch64__)
#include <adrenotools/bcenabler.h>
#include <adrenotools/driver.h>
#define GTA4_USE_ADRENOTOOLS 1
#else
#define GTA4_USE_ADRENOTOOLS 0
#endif

extern "C" __attribute__((weak)) int gta4_android_is_game_running(void);

namespace gta4::android {

namespace {

std::mutex g_driver_mutex;
AdrenoDriverState g_active_state;
std::string g_active_driver_key;
bool g_dxvk_in_use = false;

std::string MakeDriverKey(const AdrenoDriverConfig &cfg) {
    return (cfg.use_custom_driver ? "1|" : "0|") + cfg.driver_zip_path + "|" +
           cfg.custom_driver_dir + "|" + cfg.custom_driver_name;
}

void ApplyTurboLocked(bool enable_turbo) {
#if GTA4_USE_ADRENOTOOLS
    if (g_active_state.using_turnip) {
        if (enable_turbo != g_active_state.turbo_enabled) {
            adrenotools_set_turbo(enable_turbo);
            g_active_state.turbo_enabled = enable_turbo;
            GTA4_DRV_LOGI("Adreno (TM) 840 KGSL turbo clocks %s", enable_turbo ? "ENABLED" : "DISABLED");
        }
    } else {
        g_active_state.turbo_enabled = false;
    }
#else
    (void)enable_turbo;
    g_active_state.turbo_enabled = false;
#endif
}

std::string EnsureTrailingSlash(const std::string &path) {
    if (path.empty() || path.back() == '/') {
        return path;
    }
    return path + "/";
}

bool MakeDirsRecursive(const std::string &dir) {
    if (dir.empty()) {
        return false;
    }
    std::string cur;
    cur.reserve(dir.size());
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
                return false;
            }
        }
    }
    if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

uint16_t ReadLe16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t ReadLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

std::string ExtractJsonStringField(const std::string &json, const std::string &key) {
    const std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) {
        return {};
    }
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) {
        return {};
    }
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) {
        return {};
    }
    ++pos;
    std::string out;
    while (pos < json.size() && json[pos] != '"') {
        if (json[pos] == '\\' && pos + 1 < json.size()) {
            ++pos;
        }
        out.push_back(json[pos++]);
    }
    return out;
}

int ExtractJsonIntField(const std::string &json, const std::string &key, int fallback) {
    const std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) {
        return fallback;
    }
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) {
        return fallback;
    }
    ++pos;
    while (pos < json.size() &&
           (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\n' || json[pos] == '\r')) {
        ++pos;
    }
    char *endptr = nullptr;
    long val = std::strtol(json.c_str() + pos, &endptr, 10);
    return (endptr != json.c_str() + pos) ? static_cast<int>(val) : fallback;
}

struct ZipEntry {
    std::string name;
    uint16_t method = 0;
    uint32_t comp_size = 0;
    uint32_t uncomp_size = 0;
    uint32_t local_header_offset = 0;
};

bool ParseZipCentralDirectory(const std::vector<uint8_t> &buf,
                              std::vector<ZipEntry> *out_entries,
                              std::string *out_error) {
    if (buf.size() < 22) {
        if (out_error) *out_error = "ZIP file too small";
        return false;
    }
    const size_t min_offset = (buf.size() > 65557) ? (buf.size() - 65557) : 0;
    size_t eocd = std::string::npos;
    for (size_t i = buf.size() - 22;; --i) {
        if (ReadLe32(buf.data() + i) == 0x06054b50u) {
            eocd = i;
            break;
        }
        if (i == min_offset) {
            break;
        }
    }
    if (eocd == std::string::npos) {
        if (out_error) *out_error = "ZIP EOCD signature not found";
        return false;
    }

    const uint16_t entry_count = ReadLe16(buf.data() + eocd + 10);
    const uint32_t cd_size = ReadLe32(buf.data() + eocd + 12);
    const uint32_t cd_offset = ReadLe32(buf.data() + eocd + 16);
    if (static_cast<uint64_t>(cd_offset) + cd_size > buf.size()) {
        if (out_error) *out_error = "ZIP Central Directory exceeds file bounds";
        return false;
    }

    out_entries->clear();
    out_entries->reserve(entry_count);

    size_t off = cd_offset;
    for (uint16_t i = 0; i < entry_count; ++i) {
        if (off + 46 > buf.size() || ReadLe32(buf.data() + off) != 0x02014b50u) {
            if (out_error) *out_error = "Invalid ZIP Central Directory entry";
            return false;
        }
        ZipEntry e;
        e.method = ReadLe16(buf.data() + off + 10);
        e.comp_size = ReadLe32(buf.data() + off + 20);
        e.uncomp_size = ReadLe32(buf.data() + off + 24);
        const uint16_t name_len = ReadLe16(buf.data() + off + 28);
        const uint16_t extra_len = ReadLe16(buf.data() + off + 30);
        const uint16_t comment_len = ReadLe16(buf.data() + off + 32);
        e.local_header_offset = ReadLe32(buf.data() + off + 42);
        if (off + 46 + name_len + extra_len + comment_len > buf.size()) {
            if (out_error) *out_error = "Truncated ZIP Central Directory entry";
            return false;
        }
        e.name.assign(reinterpret_cast<const char *>(buf.data() + off + 46), name_len);
        out_entries->push_back(std::move(e));
        off += 46u + name_len + extra_len + comment_len;
    }
    return true;
}

bool ExtractZipEntryData(const std::vector<uint8_t> &buf,
                         const ZipEntry &e,
                         std::vector<uint8_t> *out_data,
                         std::string *out_error) {
    if (e.local_header_offset + 30u > buf.size() ||
        ReadLe32(buf.data() + e.local_header_offset) != 0x04034b50u) {
        if (out_error) *out_error = "Invalid ZIP local file header for " + e.name;
        return false;
    }
    const uint16_t name_len = ReadLe16(buf.data() + e.local_header_offset + 26);
    const uint16_t extra_len = ReadLe16(buf.data() + e.local_header_offset + 28);
    const size_t data_off = static_cast<size_t>(e.local_header_offset) + 30u + name_len + extra_len;
    if (data_off + e.comp_size > buf.size()) {
        if (out_error) *out_error = "Truncated ZIP entry payload for " + e.name;
        return false;
    }

    out_data->resize(e.uncomp_size);
    if (e.method == 0) {
        if (e.comp_size != e.uncomp_size) {
            if (out_error) *out_error = "ZIP stored size mismatch for " + e.name;
            return false;
        }
        if (e.uncomp_size > 0) {
            std::memcpy(out_data->data(), buf.data() + data_off, e.uncomp_size);
        }
        return true;
    }
    if (e.method == 8) {
        z_stream zs{};
        zs.next_in = const_cast<Bytef *>(reinterpret_cast<const Bytef *>(buf.data() + data_off));
        zs.avail_in = e.comp_size;
        zs.next_out = reinterpret_cast<Bytef *>(out_data->data());
        zs.avail_out = e.uncomp_size;

        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
            if (out_error) *out_error = "zlib inflateInit2 failed for " + e.name;
            return false;
        }
        const int ret = inflate(&zs, Z_FINISH);
        inflateEnd(&zs);
        if (ret != Z_STREAM_END || zs.total_out != e.uncomp_size) {
            if (out_error) *out_error = "zlib inflate failed for " + e.name;
            return false;
        }
        return true;
    }

    if (out_error) *out_error = "Unsupported ZIP compression method for " + e.name;
    return false;
}

bool EndsWith(const std::string &s, const std::string &suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string Basename(const std::string &path) {
    const size_t slash = path.find_last_of("/\\");
    return (slash == std::string::npos) ? path : path.substr(slash + 1);
}

bool WriteBinaryFile(const std::string &path, const std::vector<uint8_t> &data, mode_t mode) {
    const std::string tmp_path = path + ".tmp";
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }
    if (!data.empty()) {
        ofs.write(reinterpret_cast<const char *>(data.data()),
                  static_cast<std::streamsize>(data.size()));
    }
    ofs.flush();
    if (!ofs.good()) {
        ofs.close();
        unlink(tmp_path.c_str());
        return false;
    }
    ofs.close();
    chmod(tmp_path.c_str(), mode);
    if (rename(tmp_path.c_str(), path.c_str()) != 0) {
        unlink(tmp_path.c_str());
        return false;
    }
    return true;
}

void SetOrUnsetEnv(const char *name, const std::string &val) {
    if (val.empty()) {
        unsetenv(name);
    } else {
        setenv(name, val.c_str(), 1);
    }
}

void GetStatMtime(const struct stat &st, int64_t *out_sec, int64_t *out_nsec) {
#if defined(__ANDROID__) || defined(__linux__)
    *out_sec = static_cast<int64_t>(st.st_mtim.tv_sec);
    *out_nsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
#else
    *out_sec = static_cast<int64_t>(st.st_mtime);
    *out_nsec = 0;
#endif
}

bool TryReuseExtractionStamp(const std::string &zip_path,
                             uint64_t zip_size,
                             int64_t zip_mtime_sec,
                             int64_t zip_mtime_nsec,
                             const std::string &dest_dir,
                             AdrenoPackageMeta *out_meta) {
    const std::string stamp_path = EnsureTrailingSlash(dest_dir) + ".extracted_stamp";
    std::ifstream ifs(stamp_path);
    if (!ifs.is_open()) {
        return false;
    }

    std::string s_zip_path;
    uint64_t s_zip_size = 0;
    int64_t s_mtime_sec = -1;
    int64_t s_mtime_nsec = -1;
    uint64_t s_so_size = 0;
    AdrenoPackageMeta meta;

    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        const std::string v = line.substr(eq + 1);
        if (k == "zip_path") s_zip_path = v;
        else if (k == "zip_size") s_zip_size = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "zip_mtime_sec") s_mtime_sec = std::strtoll(v.c_str(), nullptr, 10);
        else if (k == "zip_mtime_nsec") s_mtime_nsec = std::strtoll(v.c_str(), nullptr, 10);
        else if (k == "so_size") s_so_size = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "library_name") meta.library_name = v;
        else if (k == "name") meta.name = v;
        else if (k == "driver_version") meta.driver_version = v;
        else if (k == "vendor") meta.vendor = v;
        else if (k == "min_api") meta.min_api = static_cast<int>(std::strtol(v.c_str(), nullptr, 10));
    }

    if (s_zip_path != zip_path || s_zip_size != zip_size ||
        s_mtime_sec != zip_mtime_sec || s_mtime_nsec != zip_mtime_nsec ||
        meta.library_name.empty() || s_so_size == 0) {
        return false;
    }

    const std::string so_path = EnsureTrailingSlash(dest_dir) + meta.library_name;
    struct stat so_st{};
    if (stat(so_path.c_str(), &so_st) != 0 || !S_ISREG(so_st.st_mode) ||
        static_cast<uint64_t>(so_st.st_size) != s_so_size) {
        return false;
    }

    GTA4_DRV_LOGI("Reusing cached Turnip driver '%s' (%s) -> %s (%llu bytes)",
                  meta.name.c_str(), meta.driver_version.c_str(),
                  so_path.c_str(), static_cast<unsigned long long>(s_so_size));
    if (out_meta) {
        *out_meta = std::move(meta);
    }
    return true;
}

void WriteExtractionStamp(const std::string &dest_dir,
                          const std::string &zip_path,
                          uint64_t zip_size,
                          int64_t zip_mtime_sec,
                          int64_t zip_mtime_nsec,
                          uint64_t so_size,
                          const AdrenoPackageMeta &meta) {
    std::string content;
    content.reserve(512);
    content += "zip_path=" + zip_path + "\n";
    content += "zip_size=" + std::to_string(zip_size) + "\n";
    content += "zip_mtime_sec=" + std::to_string(zip_mtime_sec) + "\n";
    content += "zip_mtime_nsec=" + std::to_string(zip_mtime_nsec) + "\n";
    content += "so_size=" + std::to_string(so_size) + "\n";
    content += "library_name=" + meta.library_name + "\n";
    content += "name=" + meta.name + "\n";
    content += "driver_version=" + meta.driver_version + "\n";
    content += "vendor=" + meta.vendor + "\n";
    content += "min_api=" + std::to_string(meta.min_api) + "\n";

    const std::vector<uint8_t> bytes(content.begin(), content.end());
    const std::string stamp_path = EnsureTrailingSlash(dest_dir) + ".extracted_stamp";
    (void)WriteBinaryFile(stamp_path, bytes, 0644);
}

}  // namespace

bool ExtractAdrenoToolsZip(const std::string &zip_path,
                           const std::string &dest_dir,
                           AdrenoPackageMeta *out_meta,
                           std::string *out_error) {
    struct stat zip_st{};
    if (stat(zip_path.c_str(), &zip_st) != 0 || !S_ISREG(zip_st.st_mode)) {
        if (out_error) *out_error = "Cannot stat Turnip driver zip: " + zip_path;
        return false;
    }
    const uint64_t zip_size = static_cast<uint64_t>(zip_st.st_size);
    int64_t zip_mtime_sec = 0;
    int64_t zip_mtime_nsec = 0;
    GetStatMtime(zip_st, &zip_mtime_sec, &zip_mtime_nsec);

    if (TryReuseExtractionStamp(zip_path, zip_size, zip_mtime_sec, zip_mtime_nsec, dest_dir, out_meta)) {
        return true;
    }

    std::ifstream ifs(zip_path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        if (out_error) *out_error = "Cannot open Turnip driver zip: " + zip_path;
        return false;
    }
    const std::streamsize file_size = ifs.tellg();
    if (file_size <= 0 || file_size > 128 * 1024 * 1024) {
        if (out_error) *out_error = "Invalid Turnip driver zip size";
        return false;
    }
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> zip_bytes(static_cast<size_t>(file_size));
    if (!ifs.read(reinterpret_cast<char *>(zip_bytes.data()), file_size)) {
        if (out_error) *out_error = "Failed reading Turnip driver zip";
        return false;
    }

    std::vector<ZipEntry> entries;
    if (!ParseZipCentralDirectory(zip_bytes, &entries, out_error)) {
        return false;
    }

    AdrenoPackageMeta meta;
    for (const auto &e : entries) {
        if (Basename(e.name) == "meta.json") {
            std::vector<uint8_t> meta_bytes;
            if (ExtractZipEntryData(zip_bytes, e, &meta_bytes, out_error)) {
                const std::string json(meta_bytes.begin(), meta_bytes.end());
                meta.name = ExtractJsonStringField(json, "name");
                meta.driver_version = ExtractJsonStringField(json, "driverVersion");
                meta.library_name = ExtractJsonStringField(json, "libraryName");
                meta.vendor = ExtractJsonStringField(json, "vendor");
                meta.min_api = ExtractJsonIntField(json, "minApi", 27);
            }
            break;
        }
    }

    const ZipEntry *driver_entry = nullptr;
    if (!meta.library_name.empty()) {
        for (const auto &e : entries) {
            if (Basename(e.name) == meta.library_name) {
                driver_entry = &e;
                break;
            }
        }
    }
    if (!driver_entry) {
        for (const auto &e : entries) {
            const std::string base = Basename(e.name);
            if (base == "vulkan.ad07xx.so" || base == "libvulkan_freedreno.so" || EndsWith(base, ".so")) {
                driver_entry = &e;
                meta.library_name = base;
                break;
            }
        }
    }
    if (!driver_entry) {
        if (out_error) *out_error = "No Vulkan .so library found in " + zip_path;
        return false;
    }

    if (meta.name.empty()) {
        meta.name = Basename(zip_path);
    }

    if (!MakeDirsRecursive(dest_dir)) {
        if (out_error) *out_error = "Failed to create driver extraction directory: " + dest_dir;
        return false;
    }

    std::vector<uint8_t> so_bytes;
    if (!ExtractZipEntryData(zip_bytes, *driver_entry, &so_bytes, out_error)) {
        return false;
    }

    const std::string out_so_path = EnsureTrailingSlash(dest_dir) + meta.library_name;
    if (!WriteBinaryFile(out_so_path, so_bytes, 0755)) {
        if (out_error) *out_error = "Failed to write extracted driver library: " + out_so_path;
        return false;
    }

    WriteExtractionStamp(dest_dir, zip_path, zip_size, zip_mtime_sec, zip_mtime_nsec,
                         static_cast<uint64_t>(so_bytes.size()), meta);

    GTA4_DRV_LOGI("Extracted Turnip driver '%s' (%s) -> %s (%zu bytes)",
                  meta.name.c_str(), meta.driver_version.c_str(),
                  out_so_path.c_str(), so_bytes.size());

    if (out_meta) {
        *out_meta = std::move(meta);
    }
    return true;
}

void ApplyAdreno740Environment(const AdrenoDriverConfig &cfg) {
    if (cfg.use_custom_driver) {
        SetOrUnsetEnv("TU_DEBUG", cfg.tu_debug);
        SetOrUnsetEnv("FD_DEV_FEATURES", cfg.fd_dev_features);
    } else {
        unsetenv("TU_DEBUG");
        unsetenv("FD_DEV_FEATURES");
    }
    SetOrUnsetEnv("DXVK_HUD", cfg.dxvk_hud);

    const std::string &persist_dir = !cfg.internal_data_dir.empty() ? cfg.internal_data_dir : cfg.cache_dir;
    if (!persist_dir.empty()) {
        const std::string dxvk_cache = EnsureTrailingSlash(persist_dir) + "dxvk_shader_cache";
        const std::string dxvk_state_cache = EnsureTrailingSlash(persist_dir) + "dxvk_state_cache";
        MakeDirsRecursive(dxvk_cache);
        MakeDirsRecursive(dxvk_state_cache);
        setenv("DXVK_SHADER_CACHE_PATH", dxvk_cache.c_str(), 1);
        setenv("DXVK_STATE_CACHE", "1", 1);
        setenv("DXVK_STATE_CACHE_PATH", dxvk_state_cache.c_str(), 1);
        if (cfg.use_custom_driver) {
            const std::string mesa_cache = EnsureTrailingSlash(persist_dir) + "mesa_shader_cache";
            MakeDirsRecursive(mesa_cache);
            setenv("MESA_SHADER_CACHE_DIR", mesa_cache.c_str(), 1);
        }
    }

    GTA4_DRV_LOGI("Applied Vulkan env (customTurnip=%d, gpu_power=%d, DXVK_HUD='%s', TU_DEBUG='%s')",
                  cfg.use_custom_driver ? 1 : 0,
                  cfg.gpu_power_mode,
                  cfg.dxvk_hud.c_str(),
                  cfg.use_custom_driver ? cfg.tu_debug.c_str() : "");
}

bool LoadAdrenoVulkanDriver(const AdrenoDriverConfig &cfg, AdrenoDriverState *out_state) {
    std::lock_guard<std::mutex> lock(g_driver_mutex);

    if (gta4_android_is_game_running && gta4_android_is_game_running()) {
        GTA4_DRV_LOGW("LoadAdrenoVulkanDriver blocked while game is running");
        if (out_state) {
            *out_state = g_active_state;
            out_state->last_error = "Cannot reload Vulkan driver while game is running";
        }
        return false;
    }

    const std::string req_key = MakeDriverKey(cfg);
    if (g_active_state.vulkan_handle && (req_key == g_active_driver_key || g_dxvk_in_use)) {
        ApplyAdreno740Environment(cfg);
        ApplyTurboLocked(cfg.gpu_power_mode == 2);
        g_active_state.tu_debug = cfg.tu_debug;
        if (!g_active_state.using_turnip) {
            if (!getenv("GTA4_ALLOW_HOST_CACHED_VK_MEM")) {
                setenv("GTA4_ALLOW_HOST_CACHED_VK_MEM", "1", 1);
            }
        } else {
            unsetenv("GTA4_ALLOW_HOST_CACHED_VK_MEM");
        }
        if (req_key != g_active_driver_key && g_dxvk_in_use) {
            GTA4_DRV_LOGW("Reusing active Vulkan handle across relaunch (restart app to swap driver .so)");
        } else {
            GTA4_DRV_LOGI("Reusing already-loaded Vulkan handle (%s)", g_active_state.meta.name.c_str());
        }
        if (out_state) {
            *out_state = g_active_state;
        }
        return true;
    }

    if (g_active_state.vulkan_handle) {
        ApplyTurboLocked(false);
        dlclose(g_active_state.vulkan_handle);
        g_active_state.vulkan_handle = nullptr;
        g_active_driver_key.clear();
    }

    AdrenoDriverState state;
    state.tu_debug = cfg.tu_debug;
    ApplyAdreno740Environment(cfg);

    std::string driver_dir = cfg.custom_driver_dir;
    std::string driver_so = cfg.custom_driver_name;

    if (cfg.use_custom_driver && !cfg.driver_zip_path.empty()) {
        const std::string extract_dir = EnsureTrailingSlash(cfg.internal_data_dir) + "turnip_driver";
        std::string err;
        if (ExtractAdrenoToolsZip(cfg.driver_zip_path, extract_dir, &state.meta, &err)) {
            driver_dir = extract_dir;
            driver_so = state.meta.library_name;
            state.extracted_dir = extract_dir;
        } else {
            GTA4_DRV_LOGW("Turnip zip extraction failed (%s); falling back to system Vulkan", err.c_str());
            state.last_error = err;
        }
    }

#if GTA4_USE_ADRENOTOOLS
    if (cfg.use_custom_driver && !cfg.hook_lib_dir.empty() && !driver_dir.empty() && !driver_so.empty()) {
        const std::string hook_dir_slash = EnsureTrailingSlash(cfg.hook_lib_dir);
        const std::string driver_dir_slash = EnsureTrailingSlash(driver_dir);

        GTA4_DRV_LOGI("Opening Turnip via adrenotools_open_libvulkan: hookDir='%s' driverDir='%s' soname='%s'",
                      hook_dir_slash.c_str(), driver_dir_slash.c_str(), driver_so.c_str());

        void *vk_handle = adrenotools_open_libvulkan(
            RTLD_NOW | RTLD_LOCAL,
            ADRENOTOOLS_DRIVER_CUSTOM,
            nullptr,
            hook_dir_slash.c_str(),
            driver_dir_slash.c_str(),
            driver_so.c_str(),
            nullptr,
            nullptr);

        if (vk_handle) {
            void *get_proc = dlsym(vk_handle, "vkGetInstanceProcAddr");
            if (get_proc) {
                state.vulkan_handle = vk_handle;
                state.vk_get_instance_proc_addr = get_proc;
                state.using_turnip = true;
                if (state.meta.name.empty()) {
                    state.meta.name = "Custom Turnip (" + driver_so + ")";
                    state.meta.library_name = driver_so;
                }
                if (cfg.gpu_power_mode == 2) {
                    adrenotools_set_turbo(true);
                    state.turbo_enabled = true;
                    GTA4_DRV_LOGI("Enabled Adreno (TM) 840 KGSL turbo clocks (Max Turbo mode)");
                }
                GTA4_DRV_LOGI("Loaded Turnip Vulkan handle=%p (vkGetInstanceProcAddr=%p)",
                              vk_handle, get_proc);
            } else {
                GTA4_DRV_LOGE("adrenotools_open_libvulkan returned %p without vkGetInstanceProcAddr", vk_handle);
                dlclose(vk_handle);
                state.last_error = "vkGetInstanceProcAddr missing in custom Vulkan handle";
            }
        } else {
            GTA4_DRV_LOGW("adrenotools_open_libvulkan failed for %s%s; falling back to system libvulkan.so",
                          driver_dir_slash.c_str(), driver_so.c_str());
            state.last_error = "adrenotools_open_libvulkan returned nullptr";
        }
    }
#else
    if (cfg.use_custom_driver) {
        GTA4_DRV_LOGW("libadrenotools not enabled; falling back to system libvulkan.so");
    }
#endif

    if (!state.vulkan_handle) {
        void *sys_vk = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        if (!sys_vk) {
            const char *dl_err = dlerror();
            state.last_error = dl_err ? dl_err : "dlopen(libvulkan.so) failed";
            GTA4_DRV_LOGE("Fallback system Vulkan load failed: %s", state.last_error.c_str());
            g_active_state = state;
            if (out_state) *out_state = state;
            return false;
        }
        state.vulkan_handle = sys_vk;
        state.vk_get_instance_proc_addr = dlsym(sys_vk, "vkGetInstanceProcAddr");
        state.using_turnip = false;
        state.meta.name = "System Adreno (TM) 840 Vulkan";
        state.meta.library_name = "libvulkan.so";
        GTA4_DRV_LOGI("Lenovo Legion Y700 Gen 5 (TB323FU): loaded system libvulkan.so (Adreno (TM) 840) handle=%p (vkGetInstanceProcAddr=%p)",
                      sys_vk, state.vk_get_instance_proc_addr);
    }

    if (!state.using_turnip) {
        if (!getenv("GTA4_ALLOW_HOST_CACHED_VK_MEM")) {
            setenv("GTA4_ALLOW_HOST_CACHED_VK_MEM", "1", 1);
            GTA4_DRV_LOGI("Stock Adreno Vulkan active: set GTA4_ALLOW_HOST_CACHED_VK_MEM=1");
        } else {
            GTA4_DRV_LOGI("Stock Adreno Vulkan active: honoring pre-set GTA4_ALLOW_HOST_CACHED_VK_MEM=%s",
                          getenv("GTA4_ALLOW_HOST_CACHED_VK_MEM"));
        }
    } else {
        unsetenv("GTA4_ALLOW_HOST_CACHED_VK_MEM");
    }

    g_active_state = state;
    g_active_driver_key = req_key;
    if (out_state) {
        *out_state = state;
    }
    return true;
}

void SetGpuTurboEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(g_driver_mutex);
    ApplyTurboLocked(enabled);
}

void MarkVulkanInUseByDxvk(void) {
    std::lock_guard<std::mutex> lock(g_driver_mutex);
    g_dxvk_in_use = true;
}

void UnloadAdrenoVulkanDriver(AdrenoDriverState *state) {
    std::lock_guard<std::mutex> lock(g_driver_mutex);
    if (gta4_android_is_game_running && gta4_android_is_game_running()) {
        GTA4_DRV_LOGW("UnloadAdrenoVulkanDriver blocked while game is running");
        if (state) {
            *state = g_active_state;
        }
        return;
    }
#if GTA4_USE_ADRENOTOOLS
    if (g_active_state.turbo_enabled) {
        adrenotools_set_turbo(false);
        g_active_state.turbo_enabled = false;
    }
#endif
    if (g_active_state.vulkan_handle) {
        dlclose(g_active_state.vulkan_handle);
        g_active_state.vulkan_handle = nullptr;
    }
    g_active_state.vk_get_instance_proc_addr = nullptr;
    g_active_state.using_turnip = false;
    g_active_state.tu_debug.clear();
    if (state) {
        *state = g_active_state;
    }
}

void *GetActiveVulkanHandle() {
    std::lock_guard<std::mutex> lock(g_driver_mutex);
    return g_active_state.vulkan_handle;
}

void *GetActiveVkGetInstanceProcAddr() {
    std::lock_guard<std::mutex> lock(g_driver_mutex);
    return g_active_state.vk_get_instance_proc_addr;
}

const AdrenoDriverState &GetActiveDriverState() {
    return g_active_state;
}

std::string GetActiveTuDebug() {
    std::lock_guard<std::mutex> lock(g_driver_mutex);
    return g_active_state.tu_debug;
}

}  // namespace gta4::android

extern "C" {

__attribute__((visibility("default")))
void *gta4_android_get_vk_instance_proc_addr(void) {
    return gta4::android::GetActiveVkGetInstanceProcAddr();
}

__attribute__((visibility("default")))
void *gta4_android_get_vulkan_handle(void) {
    return gta4::android::GetActiveVulkanHandle();
}

__attribute__((visibility("default")))
int gta4_android_is_using_turnip(void) {
    return gta4::android::GetActiveDriverState().using_turnip ? 1 : 0;
}

}  // extern "C"
