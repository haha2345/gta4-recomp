/*
 * runtime/core/pe_loader.c
 *
 * Clean-room portable PE32 loader for GTAIV.exe (v1.2.0.59) into the flat
 * 4 GiB guest window at 0x00D90000. Uses explicit little-endian reads so it
 * works identically on x86_64 and ARM64.
 */
#include "pe_loader.h"
#include "dispatch.h"
#include "mem.h"
#include "tls_seh.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t get_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_u32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

int gta4_pe_load_from_memory(const uint8_t *buf, size_t fsize, gta4_pe_info_t *out_info) {
    if (!buf || fsize <= 0x100u || !g_gta4_mem_base) return -1;

    /* Validate DOS + PE signatures */
    if (get_u16(buf) != 0x5A4Du) { /* "MZ" */
        fprintf(stderr, "[pe_loader] Not an MZ executable\n");
        return -1;
    }
    uint32_t pe_off = get_u32(buf + 0x3Cu);
    if ((size_t)pe_off + 0xF8u > fsize || get_u32(buf + pe_off) != 0x00004550u) { /* "PE\0\0" */
        fprintf(stderr, "[pe_loader] Invalid PE header\n");
        return -1;
    }

    const uint8_t *coff = buf + pe_off + 4u;
    uint16_t machine      = get_u16(coff + 0);
    uint16_t num_sections = get_u16(coff + 2);
    uint16_t opt_hdr_size = get_u16(coff + 16);

    if (machine != 0x014Cu) { /* IMAGE_FILE_MACHINE_I386 */
        fprintf(stderr, "[pe_loader] Unsupported PE machine 0x%04X (expected i386)\n", machine);
        return -1;
    }

    const uint8_t *opt = coff + 20u;
    if (pe_off + 24u + opt_hdr_size > fsize || opt_hdr_size < 96u) {
        fprintf(stderr, "[pe_loader] Truncated optional header\n");
        return -1;
    }
    uint16_t opt_magic = get_u16(opt + 0);
    if (opt_magic != 0x010Bu) { /* PE32 */
        fprintf(stderr, "[pe_loader] Unsupported PE optional header magic 0x%04X\n", opt_magic);
        return -1;
    }

    uint32_t entry_rva       = get_u32(opt + 16);
    uint32_t image_base      = get_u32(opt + 28);
    uint32_t size_of_image   = get_u32(opt + 56);
    uint32_t size_of_headers = get_u32(opt + 60);
    uint32_t num_data_dirs   = get_u32(opt + 92);

    uint32_t import_dir_rva  = 0u, import_dir_size  = 0u;
    uint32_t tls_dir_rva     = 0u, tls_dir_size     = 0u;
    uint32_t loadcfg_dir_rva = 0u, loadcfg_dir_size = 0u;

    if (num_data_dirs >= 2u && opt_hdr_size >= 96u + 2u * 8u) {
        import_dir_rva  = get_u32(opt + 96u + 1u * 8u);
        import_dir_size = get_u32(opt + 96u + 1u * 8u + 4u);
    }
    if (num_data_dirs >= 10u && opt_hdr_size >= 96u + 10u * 8u) {
        tls_dir_rva  = get_u32(opt + 96u + 9u * 8u);
        tls_dir_size = get_u32(opt + 96u + 9u * 8u + 4u);
    }
    if (num_data_dirs >= 11u && opt_hdr_size >= 96u + 11u * 8u) {
        loadcfg_dir_rva  = get_u32(opt + 96u + 10u * 8u);
        loadcfg_dir_size = get_u32(opt + 96u + 10u * 8u + 4u);
    }

    gta4_pe_info_t info;
    memset(&info, 0, sizeof(info));
    info.image_base     = image_base;
    info.image_size     = size_of_image;
    /* Clean-room binding: if PE header AddressOfEntryPoint lies >= RVA 0x00A72EFA,
     * bind directly to the genuine MSVC CRT entry point RVA 0x009F922B (VA 0x0178922B). */
    if (entry_rva >= GTA4_TEXT_MAX_RVA) {
        info.entry_point_va = image_base + GTA4_ENTRY_POINT_RVA;
    } else {
        info.entry_point_va = image_base + entry_rva;
    }
    info.section_count  = num_sections;

    g_image_delta = 0u;
#ifndef GTA4_DYNAMIC_IMAGE_DELTA
    if (image_base != GTA4_IMAGE_BASE) {
        fprintf(stderr, "[pe_loader] FATAL: expected fixed ImageBase 0x%08X, got 0x%08X\n",
                GTA4_IMAGE_BASE, image_base);
        return -1;
    }
#endif

    /* Commit and copy PE headers */
    if (gta4_mem_commit(image_base, size_of_headers, GTA4_PROT_RW) != 0) {
        return -1;
    }
    size_t hdr_copy = size_of_headers < fsize ? size_of_headers : fsize;
    memcpy(GTA4_PTR(image_base), buf, hdr_copy);

    /* Load sections (skip .bind and discardable .reloc; enforce .text ceiling RVA 0x00A72EFA) */
    const uint8_t *sec_tbl = opt + opt_hdr_size;
    if (pe_off + 24u + opt_hdr_size + (size_t)num_sections * 40u > fsize) {
        fprintf(stderr, "[pe_loader] Truncated section table\n");
        return -1;
    }

    for (uint16_t i = 0; i < num_sections; ++i) {
        const uint8_t *sec = sec_tbl + (size_t)i * 40u;
        char sec_name[9];
        memcpy(sec_name, sec, 8);
        sec_name[8] = '\0';

        uint32_t vsize    = get_u32(sec + 8);
        uint32_t vaddr    = get_u32(sec + 12);
        uint32_t raw_size = get_u32(sec + 16);
        uint32_t raw_off  = get_u32(sec + 20);
        uint32_t chars    = get_u32(sec + 36);

        if (strcmp(sec_name, ".bind") == 0 ||
            (strcmp(sec_name, ".reloc") == 0 && (chars & 0x02000000u) != 0u)) {
            info.skipped_sections++;
            continue;
        }

        uint32_t map_size = vsize > raw_size ? vsize : raw_size;
        if (map_size == 0u) continue;

        if (gta4_mem_commit(image_base + vaddr, map_size, GTA4_PROT_RW) != 0) {
            fprintf(stderr, "[pe_loader] Failed to commit section %s at 0x%08X\n",
                    sec_name, image_base + vaddr);
            return -1;
        }
        memset(GTA4_PTR(image_base + vaddr), 0, map_size);

        if (raw_size > 0u && raw_off < fsize) {
            size_t to_copy = raw_size;
            if (raw_off + to_copy > fsize) to_copy = fsize - raw_off;

            /* Strict clean-room .text ceiling: never copy bytes at RVA >= 0x00A72EFA */
            if (strcmp(sec_name, ".text") == 0) {
                info.text_rva_start = vaddr;
                if (vaddr < GTA4_TEXT_MAX_RVA) {
                    size_t allowed = (size_t)(GTA4_TEXT_MAX_RVA - vaddr);
                    if (to_copy > allowed) to_copy = allowed;
                    info.text_rva_end = vaddr + (uint32_t)to_copy;
                } else {
                    to_copy = 0u;
                    info.text_rva_end = vaddr;
                }
            }

            if (to_copy > 0u) {
                memcpy(GTA4_PTR(image_base + vaddr), buf + raw_off, to_copy);
            }
        }
        info.loaded_sections++;
    }

    /* Extract IMAGE_DIRECTORY_ENTRY_TLS (0x8F0-byte static .tls template & callbacks) */
    if (tls_dir_rva != 0u && tls_dir_size >= 24u) {
        uint32_t tls_va       = image_base + tls_dir_rva;
        uint32_t start_va     = rd32(tls_va + 0u);
        uint32_t end_va       = rd32(tls_va + 4u);
        uint32_t index_va     = rd32(tls_va + 8u);
        uint32_t callbacks_va = rd32(tls_va + 12u);
        uint32_t zero_fill    = rd32(tls_va + 16u);

        gta4_tls_register_pe_directory(start_va, end_va, index_va, callbacks_va, zero_fill);
        info.tls_raw_size     = (end_va > start_va) ? (end_va - start_va) : 0u;
        info.tls_index_va     = index_va;
        info.tls_callbacks_va = callbacks_va;
    }

    /* Extract LoadConfig SecurityCookie & SafeSEH handler table
     * Note: MSVC linkers sometimes set DataDirectory[10].Size to 0x40 even when
     * IMAGE_LOAD_CONFIG_DIRECTORY32.Size (first dword) is 0x48. */
    if (loadcfg_dir_rva != 0u && loadcfg_dir_size >= 4u) {
        uint32_t lc_va = image_base + loadcfg_dir_rva;
        uint32_t lc_size = rd32(lc_va + 0u);
        if (lc_size >= 0x48u) {
            uint32_t sec_cookie  = rd32(lc_va + 0x3Cu);
            uint32_t seh_tbl_va  = rd32(lc_va + 0x40u);
            uint32_t seh_cnt     = rd32(lc_va + 0x44u);
            info.security_cookie_va = sec_cookie;
            info.safeseh_table_va   = seh_tbl_va;
            info.safeseh_count      = seh_cnt;

            if (seh_tbl_va >= image_base && seh_tbl_va < image_base + size_of_image &&
                seh_cnt > 0u && seh_cnt <= 256u) {
                uint32_t handlers[256];
                for (uint32_t k = 0u; k < seh_cnt; ++k) {
                    handlers[k] = image_base + rd32(seh_tbl_va + k * 4u);
                }
                gta4_safeseh_register_table(handlers, seh_cnt);
            }
        }
    }

    /* Walk PE Import Directory and patch guest IAT slots with synthetic thunks */
    if (import_dir_rva != 0u && import_dir_size >= 20u) {
        uint32_t desc_va = image_base + import_dir_rva;
        while (1) {
            uint32_t orig_first_thunk = rd32(desc_va + 0u);
            uint32_t name_rva         = rd32(desc_va + 12u);
            uint32_t first_thunk      = rd32(desc_va + 16u);

            if (orig_first_thunk == 0u && name_rva == 0u && first_thunk == 0u) {
                break;
            }
            info.dll_count++;

            char dll_name[128];
            gta4_read_cstr(image_base + name_rva, dll_name, sizeof(dll_name));

            uint32_t lookup_rva = orig_first_thunk ? orig_first_thunk : first_thunk;
            uint32_t idx = 0u;
            while (1) {
                uint32_t thunk_val = rd32(image_base + lookup_rva + idx * 4u);
                if (thunk_val == 0u) break;

                char func_name[192];
                if (thunk_val & 0x80000000u) {
                    snprintf(func_name, sizeof(func_name), "Ordinal_%u", thunk_val & 0xFFFFu);
                } else {
                    gta4_read_cstr(image_base + thunk_val + 2u, func_name, sizeof(func_name));
                }

                uint32_t synth_va = 0u;
                int resolved = gta4_resolve_import(dll_name, func_name, &synth_va);
                wr32(image_base + first_thunk + idx * 4u, synth_va);

                info.total_imports++;
                if (resolved) {
                    info.resolved_imports++;
                } else {
                    info.unresolved_imports++;
                    fprintf(stderr, "[pe_loader] UNRESOLVED IMPORT: %s!%s (IAT=0x%08X -> stub 0x%08X)\n",
                            dll_name, func_name, image_base + first_thunk + idx * 4u, synth_va);
                }
                idx++;
            }

            desc_va += 20u;
        }
    }

    if (out_info) *out_info = info;
    return 0;
}

int gta4_pe_load(const char *exe_path, gta4_pe_info_t *out_info) {
    if (!exe_path || !g_gta4_mem_base) return -1;

    FILE *fp = fopen(exe_path, "rb");
    if (!fp) {
        fprintf(stderr, "[pe_loader] Failed to open %s: %s\n", exe_path, strerror(errno));
        return -1;
    }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -1; }
    long fsize_l = ftell(fp);
    if (fsize_l <= 0x100) { fclose(fp); return -1; }
    size_t fsize = (size_t)fsize_l;
    rewind(fp);

    uint8_t *buf = (uint8_t *)malloc(fsize);
    if (!buf) { fclose(fp); return -1; }
    if (fread(buf, 1u, fsize, fp) != fsize) {
        fprintf(stderr, "[pe_loader] Short read on %s\n", exe_path);
        free(buf);
        fclose(fp);
        return -1;
    }
    fclose(fp);

    int rc = gta4_pe_load_from_memory(buf, fsize, out_info);
    free(buf);
    return rc;
}
