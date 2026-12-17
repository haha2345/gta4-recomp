/*
 * tools/macos/precompile_metal_shaders.mm
 *
 * Offline/CLI SM3.0 -> Metal 3.0 MSL precompiler and MTLBinaryArchive warmer.
 * Parses .fxc (rgxa) shader packages under:
 *   - <game_dir>/common/shaders/win32_30_atidx10
 *   - <game_dir>/update/common/shaders/win32_30
 * Translates every unique VS/PS via gta4_mtl_translate_sm3(), compiles each
 * MTLLibrary via [MTLDevice newLibraryWithSource:options:error:] (MTLMathModeFast),
 * and optionally populates an MTLBinaryArchive under ~/Library/Caches/gta4_recomp/.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "../../runtime/d3d9_bridge/metal_shader.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unordered_map>
#include <vector>

namespace {

struct ShaderStream {
    std::string file_name;
    uint32_t stream_idx = 0;
    bool is_ps = false;
    std::vector<uint32_t> dwords;
    uint64_t hash64 = 0;
};

struct CompiledShader {
    ShaderStream stream;
    gta4_mtl_shader_info_t info{};
    id<MTLLibrary> library = nil;
    id<MTLFunction> function = nil;
    bool translate_ok = false;
    bool compile_ok = false;
    std::string error_msg;
};

static bool read_file_bytes(const std::string &path, std::vector<uint8_t> &out) {
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    if (std::fseek(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return false;
    }
    long sz = std::ftell(fp);
    if (sz <= 0) {
        std::fclose(fp);
        return false;
    }
    std::rewind(fp);
    out.resize(static_cast<size_t>(sz));
    size_t n = std::fread(out.data(), 1, static_cast<size_t>(sz), fp);
    std::fclose(fp);
    return n == static_cast<size_t>(sz);
}

static bool parse_rgxa_fxc(const std::string &path,
                           const std::string &fname,
                           std::vector<ShaderStream> &out_streams,
                           std::string &err) {
    std::vector<uint8_t> data;
    if (!read_file_bytes(path, data)) {
        err = "failed to read file";
        return false;
    }
    if (data.size() < 6 || std::memcmp(data.data(), "rgxa", 4) != 0) {
        err = "missing rgxa magic";
        return false;
    }

    size_t p = 4;
    uint32_t stream_idx = 0;
    for (int stage = 0; stage < 2; ++stage) {
        if (p >= data.size()) {
            err = "truncated rgxa stage header";
            return false;
        }
        const uint8_t cnt = data[p++];
        for (uint8_t k = 0; k < cnt; ++k) {
            if (p >= data.size()) {
                err = "truncated rgxa var count";
                return false;
            }
            const uint8_t nvars = data[p++];
            for (uint8_t v = 0; v < nvars; ++v) {
                if (p + 5 > data.size()) {
                    err = "truncated rgxa var header";
                    return false;
                }
                p += 4;
                const uint8_t slen = data[p++];
                if (p + slen > data.size()) {
                    err = "truncated rgxa var name";
                    return false;
                }
                p += slen;
            }
            if (p + 4 > data.size()) {
                err = "truncated rgxa bytecode header";
                return false;
            }
            uint16_t bc_len = static_cast<uint16_t>(data[p]) |
                              (static_cast<uint16_t>(data[p + 1]) << 8);
            p += 4;
            if (p + bc_len > data.size()) {
                err = "truncated rgxa bytecode payload";
                return false;
            }
            if (bc_len >= 8 && (bc_len % 4) == 0) {
                ShaderStream s;
                s.file_name = fname;
                s.stream_idx = stream_idx++;
                s.is_ps = (stage == 1);
                s.dwords.resize(bc_len / 4);
                std::memcpy(s.dwords.data(), data.data() + p, bc_len);
                uint32_t dw_cnt = 0;
                s.hash64 = gta4_mtl_hash_bytecode(s.dwords.data(),
                                                  static_cast<uint32_t>(s.dwords.size()),
                                                  &dw_cnt);
                out_streams.push_back(std::move(s));
            }
            p += bc_len;
        }
    }
    return true;
}

static std::vector<std::string> list_fxc_files(const std::string &dir_path) {
    std::vector<std::string> files;
    DIR *d = opendir(dir_path.c_str());
    if (!d) return files;
    struct dirent *ent = nullptr;
    while ((ent = readdir(d)) != nullptr) {
        std::string name = ent->d_name;
        if (name.size() > 4 && name.compare(name.size() - 4, 4, ".fxc") == 0) {
            files.push_back(name);
        }
    }
    closedir(d);
    std::sort(files.begin(), files.end());
    return files;
}

static std::string sanitize_token(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out.push_back(c);
        } else if (c == ' ' || c == '.') {
            out.push_back('_');
        }
    }
    return out;
}

static std::string get_macos_build_version() {
    char buf[128] = {};
    size_t sz = sizeof(buf);
    if (sysctlbyname("kern.osversion", buf, &sz, nullptr, 0) == 0 && buf[0] != '\0') {
        return std::string(buf);
    }
    return "unknown";
}

static void mkdir_p(const std::string &dir) {
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    mkdir(cur.c_str(), 0755);
}

static void print_usage(const char *argv0) {
    std::fprintf(stderr,
                 "Usage: %s --game-dir <path> [options]\n"
                 "Options:\n"
                 "  --game-dir <path>   Path to Grand Theft Auto IV-TCE directory\n"
                 "  --fxc-dir <path>    Additional/custom .fxc directory (repeatable)\n"
                 "  --out <file>        Output MTLBinaryArchive path\n"
                 "  --no-archive        Skip MTLBinaryArchive PSO population/write\n"
                 "  --verbose, -v       Print per-shader progress/details\n",
                 argv0);
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        std::string game_dir;
        std::vector<std::string> custom_fxc_dirs;
        std::string archive_path;
        bool write_archive = true;
        bool verbose = false;

        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            if (arg == "--game-dir" && i + 1 < argc) {
                game_dir = argv[++i];
            } else if (arg == "--fxc-dir" && i + 1 < argc) {
                custom_fxc_dirs.push_back(argv[++i]);
            } else if (arg == "--out" && i + 1 < argc) {
                archive_path = argv[++i];
            } else if (arg == "--no-archive") {
                write_archive = false;
            } else if (arg == "--verbose" || arg == "-v") {
                verbose = true;
            } else if (arg == "--help" || arg == "-h") {
                print_usage(argv[0]);
                return 0;
            } else if (arg[0] != '-' && game_dir.empty()) {
                game_dir = arg;
            } else {
                std::fprintf(stderr, "Unknown argument: %s\n", arg.c_str());
                print_usage(argv[0]);
                return 2;
            }
        }

        std::vector<std::string> fxc_dirs = custom_fxc_dirs;
        if (!game_dir.empty()) {
            fxc_dirs.push_back(game_dir + "/common/shaders/win32_30_atidx10");
            fxc_dirs.push_back(game_dir + "/update/common/shaders/win32_30");
        }
        if (fxc_dirs.empty()) {
            print_usage(argv[0]);
            return 2;
        }

        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::fprintf(stderr, "[precompile] ERROR: no Metal device available\n");
            return 1;
        }

        if (archive_path.empty()) {
            const char *home = std::getenv("HOME");
            std::string cache_dir = std::string(home ? home : "/tmp") + "/Library/Caches/gta4_recomp";
            mkdir_p(cache_dir);
            std::string gpu = sanitize_token([device.name UTF8String]);
            std::string osb = sanitize_token(get_macos_build_version());
            archive_path = cache_dir + "/gta4_mtl_v1_" + gpu + "_" + osb + ".metallib_archive";
        }

        // 1. Parse all .fxc containers
        std::vector<ShaderStream> all_streams;
        size_t fxc_count = 0;
        size_t fxc_parse_fail = 0;
        for (const auto &dir : fxc_dirs) {
            auto files = list_fxc_files(dir);
            if (files.empty()) {
                std::fprintf(stderr, "[precompile] WARNING: no .fxc files in %s\n", dir.c_str());
                continue;
            }
            for (const auto &fn : files) {
                ++fxc_count;
                std::string perr;
                if (!parse_rgxa_fxc(dir + "/" + fn, fn, all_streams, perr)) {
                    ++fxc_parse_fail;
                    std::fprintf(stderr, "[precompile] FXC parse failed %s/%s: %s\n",
                                 dir.c_str(), fn.c_str(), perr.c_str());
                }
            }
        }

        if (all_streams.empty() || fxc_parse_fail > 0) {
            std::fprintf(stderr, "[precompile] ERROR: parsed %zu streams across %zu .fxc files (%zu failed)\n",
                         all_streams.size(), fxc_count, fxc_parse_fail);
            return 1;
        }

        // 2. Deduplicate by (is_ps, hash64)
        std::unordered_map<uint64_t, size_t> unique_map;
        std::vector<CompiledShader> unique_shaders;
        std::vector<std::pair<std::string, std::vector<size_t>>> fxc_groups;
        std::unordered_map<std::string, size_t> fxc_group_idx;

        for (auto &st : all_streams) {
            uint64_t key = st.hash64 ^ (st.is_ps ? 0x9E3779B97F4A7C15ULL : 0ULL);
            auto it = unique_map.find(key);
            size_t uidx = 0;
            if (it == unique_map.end()) {
                uidx = unique_shaders.size();
                unique_map[key] = uidx;
                CompiledShader cs;
                cs.stream = st;
                unique_shaders.push_back(std::move(cs));
            } else {
                uidx = it->second;
            }
            auto git = fxc_group_idx.find(st.file_name);
            if (git == fxc_group_idx.end()) {
                size_t g = fxc_groups.size();
                fxc_group_idx[st.file_name] = g;
                fxc_groups.push_back({st.file_name, {uidx}});
            } else {
                fxc_groups[git->second].second.push_back(uidx);
            }
        }

        std::printf("[precompile] Device: %s | FXC files: %zu | Total streams: %zu | Unique shaders: %zu\n",
                    [device.name UTF8String], fxc_count, all_streams.size(), unique_shaders.size());

        // 3. Compile built-in helper library first
        MTLCompileOptions *compileOpts = [[MTLCompileOptions alloc] init];
        if (@available(macOS 15.0, *)) {
            compileOpts.mathMode = MTLMathModeFast;
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            compileOpts.fastMathEnabled = YES;
#pragma clang diagnostic pop
        }

        {
            NSError *nsErr = nil;
            NSString *helperSrc = [NSString stringWithUTF8String:gta4_mtl_get_builtin_helper_msl()];
            id<MTLLibrary> helperLib = [device newLibraryWithSource:helperSrc options:compileOpts error:&nsErr];
            if (!helperLib) {
                std::fprintf(stderr, "[precompile] FAIL builtin helpers: %s\n",
                             nsErr ? [[nsErr localizedDescription] UTF8String] : "unknown");
                return 1;
            }
            const char *helperNames[] = {
                "vs_passthru_rhw", "vs_fullscreen_quad", "vs_stretch_rect", "fs_blit_copy", "fs_easu_rcas"
            };
            for (const char *hn : helperNames) {
                id<MTLFunction> fn = [helperLib newFunctionWithName:[NSString stringWithUTF8String:hn]];
                if (!fn) {
                    std::fprintf(stderr, "[precompile] FAIL missing builtin helper entry: %s\n", hn);
                    return 1;
                }
            }
            std::printf("[precompile] Built-in helper MSL compiled OK (5/5 entrypoints)\n");
        }

        // 4. Translate & compile all unique shaders in parallel
        std::atomic<size_t> trans_ok{0}, trans_fail{0}, comp_ok{0}, comp_fail{0};
        std::mutex err_mtx;
        const size_t n_unique = unique_shaders.size();
        auto *shaders_ptr = &unique_shaders;
        auto *trans_ok_p = &trans_ok;
        auto *trans_fail_p = &trans_fail;
        auto *comp_ok_p = &comp_ok;
        auto *comp_fail_p = &comp_fail;
        auto *err_mtx_p = &err_mtx;

        dispatch_apply(n_unique, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t idx) {
            @autoreleasepool {
                CompiledShader &cs = (*shaders_ptr)[idx];
                char err_buf[512] = {};
                int rc = gta4_mtl_translate_sm3(cs.stream.dwords.data(),
                                                static_cast<uint32_t>(cs.stream.dwords.size()),
                                                cs.stream.is_ps ? 1 : 0,
                                                0u,
                                                &cs.info,
                                                err_buf,
                                                sizeof(err_buf));
                if (rc != 0 || !cs.info.msl_source) {
                    cs.translate_ok = false;
                    cs.error_msg = err_buf[0] ? err_buf : "translation failed";
                    ++(*trans_fail_p);
                    std::lock_guard<std::mutex> lk(*err_mtx_p);
                    std::fprintf(stderr, "[precompile] TRANSLATE FAIL %s[%u] (%s): %s\n",
                                 cs.stream.file_name.c_str(), cs.stream.stream_idx,
                                 cs.stream.is_ps ? "PS" : "VS", cs.error_msg.c_str());
                    return;
                }
                cs.translate_ok = true;
                ++(*trans_ok_p);

                NSString *src = [NSString stringWithUTF8String:cs.info.msl_source];
                NSError *nsErr = nil;
                id<MTLLibrary> lib = [device newLibraryWithSource:src options:compileOpts error:&nsErr];
                if (!lib) {
                    cs.compile_ok = false;
                    cs.error_msg = nsErr ? [[nsErr localizedDescription] UTF8String] : "Metal compile error";
                    ++(*comp_fail_p);
                    std::lock_guard<std::mutex> lk(*err_mtx_p);
                    std::fprintf(stderr, "[precompile] METAL COMPILE FAIL %s[%u] (%s, entry=%s): %s\n",
                                 cs.stream.file_name.c_str(), cs.stream.stream_idx,
                                 cs.stream.is_ps ? "PS" : "VS",
                                 cs.info.entry_name, cs.error_msg.c_str());
                    gta4_mtl_free_shader_info(&cs.info);
                    return;
                }

                NSString *ename = [NSString stringWithUTF8String:cs.info.entry_name];
                id<MTLFunction> fn = nil;
                if (cs.stream.is_ps) {
                    MTLFunctionConstantValues *fcv = [[MTLFunctionConstantValues alloc] init];
                    uint32_t alphaOff = GTA4_MTL_ALPHA_DISABLED;
                    [fcv setConstantValue:&alphaOff type:MTLDataTypeUInt atIndex:GTA4_MTL_FC_ALPHA_FUNC];
                    fn = [lib newFunctionWithName:ename constantValues:fcv error:&nsErr];
                } else {
                    fn = [lib newFunctionWithName:ename];
                }

                if (!fn) {
                    cs.compile_ok = false;
                    cs.error_msg = nsErr ? [[nsErr localizedDescription] UTF8String] : "missing function";
                    ++(*comp_fail_p);
                    std::lock_guard<std::mutex> lk(*err_mtx_p);
                    std::fprintf(stderr, "[precompile] FUNCTION FAIL %s[%u] (%s): %s\n",
                                 cs.stream.file_name.c_str(), cs.stream.stream_idx,
                                 cs.info.entry_name, cs.error_msg.c_str());
                    gta4_mtl_free_shader_info(&cs.info);
                    return;
                }

                cs.library = lib;
                cs.function = fn;
                cs.compile_ok = true;
                ++(*comp_ok_p);
                gta4_mtl_free_shader_info(&cs.info);

                if (verbose && (idx % 250 == 0)) {
                    std::lock_guard<std::mutex> lk(*err_mtx_p);
                    std::printf("[precompile] Progress: %zu / %zu\n", idx, n_unique);
                }
            }
        });

        // 5. Populate MTLBinaryArchive with representative VS/PS PSOs per .fxc
        size_t archive_psos = 0;
        if (write_archive && trans_fail == 0 && comp_fail == 0) {
            MTLBinaryArchiveDescriptor *archDesc = [[MTLBinaryArchiveDescriptor alloc] init];
            NSURL *archURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:archive_path.c_str()]];
            if ([[NSFileManager defaultManager] fileExistsAtPath:archURL.path]) {
                archDesc.url = archURL;
            }
            NSError *archErr = nil;
            id<MTLBinaryArchive> archive = [device newBinaryArchiveWithDescriptor:archDesc error:&archErr];
            if (archive) {
                for (const auto &grp : fxc_groups) {
                    std::vector<size_t> vs_list, ps_list;
                    for (size_t uidx : grp.second) {
                        if (unique_shaders[uidx].stream.is_ps) ps_list.push_back(uidx);
                        else vs_list.push_back(uidx);
                    }
                    if (vs_list.empty() || ps_list.empty()) continue;

                    // Add one representative compatible pair per PS in this .fxc
                    for (size_t p_idx : ps_list) {
                        const CompiledShader &ps = unique_shaders[p_idx];
                        const CompiledShader &vs = unique_shaders[vs_list[0]];
                        if (!ps.function || !vs.function) continue;

                        MTLRenderPipelineDescriptor *rp = [[MTLRenderPipelineDescriptor alloc] init];
                        rp.vertexFunction = vs.function;
                        rp.fragmentFunction = ps.function;

                        MTLVertexDescriptor *vd = [[MTLVertexDescriptor alloc] init];
                        uint32_t offset = 0;
                        for (uint32_t a = 0; a < 16u; ++a) {
                            if (vs.info.input_mask & (1u << a)) {
                                vd.attributes[a].format = MTLVertexFormatFloat4;
                                vd.attributes[a].offset = offset;
                                vd.attributes[a].bufferIndex = 0;
                                offset += 16u;
                            }
                        }
                        if (offset > 0) {
                            vd.layouts[0].stride = offset;
                            vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
                        }
                        rp.vertexDescriptor = vd;

                        bool any_rt = false;
                        for (uint32_t rt = 0; rt < 4u; ++rt) {
                            if (ps.info.output_mask & (1u << rt)) {
                                rp.colorAttachments[rt].pixelFormat = MTLPixelFormatBGRA8Unorm;
                                any_rt = true;
                            }
                        }
                        if (!any_rt && !ps.info.writes_depth) {
                            rp.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
                        }
                        if (ps.info.writes_depth) {
                            rp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
                        }

                        NSError *addErr = nil;
                        if ([archive addRenderPipelineFunctionsWithDescriptor:rp error:&addErr]) {
                            ++archive_psos;
                        }
                    }
                }
                NSError *serErr = nil;
                if ([archive serializeToURL:archURL error:&serErr]) {
                    std::printf("[precompile] Serialized MTLBinaryArchive (%zu PSOs) -> %s\n",
                                archive_psos, archive_path.c_str());
                } else {
                    std::fprintf(stderr, "[precompile] WARNING: serializeToURL failed: %s\n",
                                 serErr ? [[serErr localizedDescription] UTF8String] : "unknown");
                }
            } else {
                std::fprintf(stderr, "[precompile] WARNING: newBinaryArchiveWithDescriptor failed: %s\n",
                             archErr ? [[archErr localizedDescription] UTF8String] : "unknown");
            }
        }

        std::printf("[precompile] Summary: total_streams=%zu unique=%zu translate_ok=%zu translate_fail=%zu compile_ok=%zu compile_fail=%zu\n",
                    all_streams.size(), n_unique,
                    trans_ok.load(), trans_fail.load(),
                    comp_ok.load(), comp_fail.load());

        return (trans_fail == 0 && comp_fail == 0) ? 0 : 1;
    }
}
