/*
 * runtime/core/pe_loader.h
 *
 * Clean-room PE32 loader for GTAIV.exe (v1.2.0.59) into the flat 4 GiB guest window.
 * Maps PE headers and valid sections, enforces the genuine .text RVA ceiling
 * (RVA 0x00A72EFA), copies 12.42 MiB .data, extracts the 0x8F0-byte .tls template,
 * binds CRT entry point 0x0178922B, registers SafeSEH handlers, and resolves all
 * 21 DLLs / 329 static imports into synthetic IAT thunks.
 */
#ifndef GTA4_RECOMP_PE_LOADER_H
#define GTA4_RECOMP_PE_LOADER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t image_base;
    uint32_t image_size;
    uint32_t entry_point_va;
    uint32_t section_count;
    uint32_t loaded_sections;
    uint32_t skipped_sections;
    uint32_t dll_count;
    uint32_t total_imports;
    uint32_t resolved_imports;
    uint32_t unresolved_imports;
    uint32_t text_rva_start;
    uint32_t text_rva_end;
    uint32_t tls_raw_size;
    uint32_t tls_index_va;
    uint32_t tls_callbacks_va;
    uint32_t safeseh_table_va;
    uint32_t safeseh_count;
    uint32_t security_cookie_va;
} gta4_pe_info_t;

/* Loads a PE32 executable from disk into guest memory at its native ImageBase. */
int gta4_pe_load(const char *exe_path, gta4_pe_info_t *out_info);

/* Loads a PE32 image directly from a host memory buffer (for VFS / tests). */
int gta4_pe_load_from_memory(const uint8_t *buf, size_t fsize, gta4_pe_info_t *out_info);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_RECOMP_PE_LOADER_H */
