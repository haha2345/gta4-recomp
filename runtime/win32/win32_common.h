/*
 * runtime/win32/win32_common.h
 *
 * Shared Win32 HLE contracts for gta4-recomp:
 *   - Win32 error codes, HRESULTs, and wait return codes
 *   - Case-insensitive VFS path resolution & memory-backed overlay hook
 *     (hud.dat / frontend_360.dat / RadioLogo.dat / fonts.dat)
 *   - 4-step atomic save commit (.tmp -> fflush+fsync -> .bak -> rename) & recovery
 *   - Per-thread LastError (FS:[0x34]), GUID helpers, COM factory delegation
 *   - Portable deterministic CRYPT32 ("GTA4RP6C" AES-128-CBC + HMAC-SHA256)
 *   - Clean-room offline Trilogy episode selection (IV / TLAD / TBoGT)
 */
#ifndef GTA4_WIN32_COMMON_H
#define GTA4_WIN32_COMMON_H

#include <stddef.h>
#include <stdint.h>
#include "../core/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Win32 error codes ---- */
#define GTA4_ERROR_SUCCESS             0u
#define GTA4_ERROR_FILE_NOT_FOUND      2u
#define GTA4_ERROR_PATH_NOT_FOUND      3u
#define GTA4_ERROR_ACCESS_DENIED       5u
#define GTA4_ERROR_INVALID_HANDLE      6u
#define GTA4_ERROR_NOT_ENOUGH_MEMORY   8u
#define GTA4_ERROR_INVALID_DATA        13u
#define GTA4_ERROR_NO_MORE_FILES       18u
#define GTA4_ERROR_WRITE_FAULT         29u
#define GTA4_ERROR_READ_FAULT          30u
#define GTA4_ERROR_SHARING_VIOLATION   32u
#define GTA4_ERROR_FILE_EXISTS         80u
#define GTA4_ERROR_INVALID_PARAMETER   87u
#define GTA4_ERROR_BROKEN_PIPE         109u
#define GTA4_ERROR_DISK_FULL           112u
#define GTA4_ERROR_INSUFFICIENT_BUFFER 122u
#define GTA4_ERROR_MOD_NOT_FOUND       126u
#define GTA4_ERROR_PROC_NOT_FOUND      127u
#define GTA4_ERROR_ALREADY_EXISTS      183u
#define GTA4_ERROR_MORE_DATA           234u
#define GTA4_ERROR_NO_MORE_ITEMS       259u
#define GTA4_ERROR_IO_INCOMPLETE       996u
#define GTA4_ERROR_IO_PENDING          997u

/* ---- Win32 HRESULTs ---- */
#define GTA4_S_OK                      0x00000000u
#define GTA4_S_FALSE                   0x00000001u
#define GTA4_E_NOTIMPL                 0x80004001u
#define GTA4_E_NOINTERFACE             0x80004002u
#define GTA4_E_POINTER                 0x80004003u
#define GTA4_E_FAIL                    0x80004005u
#define GTA4_CO_E_CLASSSTRING          0x800401F3u
#define GTA4_CLASS_E_CLASSNOTAVAILABLE 0x80040111u
#define GTA4_E_INVALIDARG              0x80070057u

/* ---- Win32 wait return codes ---- */
#define GTA4_WAIT_OBJECT_0             0x00000000u
#define GTA4_WAIT_TIMEOUT              0x00000102u
#define GTA4_WAIT_FAILED               0xFFFFFFFFu

/* ---- Standard 16-byte COM GUID ---- */
typedef struct {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t  data4[8];
} gta4_guid_t;

/* ---- Episode & UI scale configuration ---- */
typedef enum {
    GTA4_EPISODE_IV    = 0,
    GTA4_EPISODE_TLAD  = 1,
    GTA4_EPISODE_TBOGT = 2
} gta4_episode_t;

#ifndef GTA4_UI_SCALE_MODE_DEFINED
#define GTA4_UI_SCALE_MODE_DEFINED
typedef enum {
    GTA4_UI_SCALE_ORIGINAL    = 0, /* 1.0x */
    GTA4_UI_SCALE_RP6_DEFAULT = 1, /* 1.25x */
    GTA4_UI_SCALE_LARGE       = 2  /* 1.40x */
} gta4_ui_scale_mode_t;
#endif

/* ---- Directory & command-line configuration ---- */
void        gta4_win32_set_game_dir(const char *dir);
const char *gta4_win32_get_game_dir(void);
void        gta4_win32_set_writable_base_dir(const char *dir);
const char *gta4_win32_get_writable_base_dir(void);
void        gta4_win32_set_docs_dir(const char *dir);
const char *gta4_win32_get_docs_dir(char *out_dir, size_t cap);
const char *gta4_win32_get_save_dir(char *out_dir, size_t cap);
void        gta4_win32_set_save_override_dir(const char *dir);
const char *gta4_win32_get_save_override_dir(void);
const char *gta4_win32_get_profile_save_dir(char *out_dir, size_t cap,
                                            char *out_prof_id8, size_t id_cap,
                                            int create_if_missing);
void        gta4_win32_set_exe_path(const char *win_path);
void        gta4_win32_set_command_line(const char *cmdline);
const char *gta4_win32_get_command_line(void);
int         gta4_win32_get_benchmark_txt_written(void);

void           gta4_trilogy_set_episode(gta4_episode_t ep);
gta4_episode_t gta4_trilogy_get_episode(void);
void           gta4_win32_set_ui_scale(gta4_ui_scale_mode_t mode);
gta4_ui_scale_mode_t gta4_win32_get_ui_scale(void);

/* ---- Process lifecycle & subsystem resets ---- */
void gta4_win32_request_process_exit(int exit_code);
int  gta4_win32_is_shutting_down(void);
void gta4_win32_set_main_exit_jmpbuf(void *jmpbuf_ptr, int valid);
void gta4_win32_shutdown(void);
void gta4_win32_set_app_paused(int paused);
int  gta4_win32_is_app_paused(void);

void gta4_user32_reset(void);
void gta4_misc_win32_reset(void);
void gta4_crypt_ws2_reset(void);
void gta4_offline_trilogy_reset(void);
void gta4_reg_reload_config_ini(void);

/* ---- Case-insensitive VFS & memory-backed overlay hook ---- */
int  gta4_win32_resolve_path(const char *win_path, char *out_host, size_t cap, int for_write);
void gta4_win32_invalidate_path_cache(void);
void gta4_win32_get_path_cache_stats(uint64_t *out_lookups, uint64_t *out_hits, uint32_t *out_fadv_willneed);

/*
 * Callback invoked on read-only file open/stat for VFS overlay targets such as
 * common/data/hud.dat, common/data/frontend_360.dat, common/data/RadioLogo.dat,
 * and common/data/fonts.dat.
 * Return 1 if handled and out_buf/out_size are populated; 0 to fall through.
 */
typedef int (*gta4_vfs_overlay_cb)(const char *norm_rel_path,
                                    const char *host_path,
                                    uint8_t   **out_buf,
                                    size_t     *out_size,
                                    int        *out_need_free,
                                    void       *user);

void gta4_vfs_register_overlay_hook(gta4_vfs_overlay_cb cb, void *user);
int  gta4_vfs_set_virtual_file(const char *rel_path, const void *data, size_t size);
void gta4_vfs_clear_virtual_files(void);

/* ---- 4-step atomic save commit (.tmp -> fflush+fsync -> .bak -> rename) ---- */
int gta4_atomic_write_file(const char *target_path, const void *data, size_t size);
int gta4_atomic_recover_file(const char *target_path);

/* ---- Per-thread LastError (stored in FS:[0x34] when fs_base is valid) ---- */
void     gta4_set_last_error(CPU *c, uint32_t err);
uint32_t gta4_get_last_error(CPU *c);

/* ---- GUID helpers ---- */
void gta4_read_guid(uint32_t va, gta4_guid_t *out);
int  gta4_guid_eq(const gta4_guid_t *a, const gta4_guid_t *b);
void gta4_guid_format(const gta4_guid_t *g, char *buf, size_t cap);

/* ---- Synchronizable handle waits (shared with MsgWaitForMultipleObjects) ---- */
uint32_t gta4_wait_handle(uint32_t handle, uint32_t timeout_ms);
uint32_t gta4_wait_multiple(uint32_t count, const uint32_t *handles, int wait_all, uint32_t timeout_ms);
void     gta4_kernel32_signal_event(uint32_t handle);
int      gta4_kernel32_is_event_signaled(uint32_t handle);
void     gta4_win32_dump_thread_waits(uint32_t stuck_frame, uint32_t stuck_secs);

/* ---- Monotonic milliseconds ---- */
uint64_t gta4_monotonic_ms(void);

/* ---- Window & input bridge hooks for USER32 ---- */
typedef struct {
    void *(*create_window)(uint32_t hwnd, int width, int height, const char *title);
    void  (*destroy_window)(uint32_t hwnd);
    void  (*resize_window)(uint32_t hwnd, int width, int height);
    void *(*get_native_window)(uint32_t hwnd);
    void  (*pump_events)(void);
    int   (*consume_quit)(int remove_msg);
    void  (*get_display_size)(uint32_t *out_w, uint32_t *out_h);
    int   (*get_window_client_size)(uint32_t hwnd, uint32_t *out_w, uint32_t *out_h);
    void  (*on_show_cursor)(int visible);
    void  (*get_vk_keyboard_state)(uint8_t out_vk[256]);
} gta4_window_hooks_t;

void  gta4_user32_set_window_hooks(const gta4_window_hooks_t *hooks);
void *gta4_host_get_native_window(uint32_t guest_hwnd);
void  gta4_host_pump_events(void);
void  gta4_user32_enqueue_message(uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam);
void  gta4_user32_get_display_size(uint32_t *out_w, uint32_t *out_h);

/* ---- COM CoCreateInstance delegation hooks (for DSound / WMVCore / DInput8) ---- */
typedef uint32_t (*gta4_com_factory_fn)(const gta4_guid_t *clsid, const gta4_guid_t *riid);
int  gta4_ole32_register_com_factory(const gta4_guid_t *clsid, gta4_com_factory_fn factory);
void gta4_ole32_set_com_fallback_hook(gta4_com_factory_fn fallback);

/* ---- Portable deterministic CRYPT32 ("GTA4RP6C") API for tests & HLE ---- */
int gta4_crypt_protect_bytes(const uint8_t *in, uint32_t in_len,
                             const uint8_t *entropy, uint32_t entropy_len,
                             uint8_t **out_buf, uint32_t *out_len);
int gta4_crypt_unprotect_bytes(const uint8_t *in, uint32_t in_len,
                               const uint8_t *entropy, uint32_t entropy_len,
                               uint8_t **out_buf, uint32_t *out_len,
                               int *out_used_fallback);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_WIN32_COMMON_H */
