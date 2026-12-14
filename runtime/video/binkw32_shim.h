/*
 * runtime/video/binkw32_shim.h
 *
 * Clean-room Bink Video (binkw32.dll) 16-API ABI definitions matching the
 * exact 32-bit guest struct layouts expected by RAGE / GTAIV.exe v1.2.0.59.
 */
#ifndef GTA4_BINKW32_SHIM_H
#define GTA4_BINKW32_SHIM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* BinkOpen flags */
#define GTA4_BINK_ALPHA            0x00100000u
#define GTA4_BINK_NOFILLIOBUF      0x00800000u
#define GTA4_BINK_FROMMEM          0x04000000u
#define GTA4_BINK_FROMMEM_ALT      0x01000000u
#define GTA4_BINK_NOSKIP           0x00080000u
#define GTA4_BINK_SOUND            0x00000000u

/* BinkGoto flags */
#define GTA4_BINK_GOTO_QUICK       0x00000001u
#define GTA4_BINK_GOTO_QUICK_SOUND 0x00000002u

/*
 * 32-bit guest BINKPLANE (12 bytes):
 *   +0x00: S32 Allocate
 *   +0x04: U32 Buffer (guest 32-bit VA)
 *   +0x08: U32 BufferPitch
 */
#define GTA4_BINKPLANE_SIZE        12u
#define GTA4_BINKPLANESET_SIZE     48u /* 4 planes: Y, cR, cB, A */

/*
 * 32-bit guest BINKFRAMEBUFFERS layout (verified from GTAIV.exe 0x00F989E0..0x00F98FB0):
 *   +0x00: S32 TotalFrames
 *   +0x04: U32 YABufferWidth
 *   +0x08: U32 YABufferHeight
 *   +0x0C: U32 cRcBBufferWidth
 *   +0x10: U32 cRcBBufferHeight
 *   +0x14: U32 FrameNum
 *   +0x18: BINKFRAMEPLANESET Frames[2] (each 0x30 bytes: Y +0x00, cR +0x0C, cB +0x18, A +0x24)
 */
#define GTA4_BINKFRAMEBUFFERS_MAX_FRAMES 2u
#define GTA4_BINKFRAMEBUFFERS_SIZE       (0x18u + GTA4_BINKFRAMEBUFFERS_MAX_FRAMES * GTA4_BINKPLANESET_SIZE)

/*
 * 32-bit guest BINK struct prefix (minimum 0x40 bytes):
 *   +0x00: U32 Width
 *   +0x04: U32 Height
 *   +0x08: U32 Frames
 *   +0x0C: U32 FrameNum (1-based)
 *   +0x10: U32 LastFrameNum
 *   +0x14: U32 FrameRate
 *   +0x18: U32 FrameRateDiv
 *   +0x1C: U32 ReadError
 *   +0x20: U32 OpenFlags
 *   +0x24: U32 BinkType
 *   +0x28: U32 Size
 *   +0x2C: U32 FrameSize
 *   +0x30: U32 SndSize
 */
#define GTA4_BINK_STRUCT_SIZE      128u
#define GTA4_BINKSUMMARY_SIZE      120u

typedef struct {
    uint32_t open_calls;
    uint32_t close_calls;
    uint32_t frames_decoded;
    uint32_t frames_skipped;
    uint64_t audio_frames_decoded;
    uint32_t last_y_crc32;
    uint32_t last_u_crc32;
    uint32_t last_v_crc32;
    uint32_t last_a_crc32;
} gta4_bink_stats_t;

/* Registration entry point (defined in binkw32_ffmpeg_shim.c, called by gta4_register_media_shims) */
void gta4_register_binkw32_shims(void);

/* Teardown & diagnostics */
void gta4_bink_set_paused(int paused);
void gta4_bink_shutdown(void);
void gta4_bink_get_stats(gta4_bink_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_BINKW32_SHIM_H */
