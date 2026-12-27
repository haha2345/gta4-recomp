/*
 * runtime/qa/qa_autopilot.h
 *
 * Zero-cheat S00 ("roman1") autopilot prototype for Phase 0 Spike 3A.
 * Strictly READ-ONLY guest memory observation; ALL actions injected via
 * virtual XInput (gta4_input_inject_pad_*).
 *
 * Gated by env var GTA4_QA_AUTOPILOT=roman1.
 * Output JSON path configured via GTA4_QA_AUTOPILOT_JSON.
 */
#ifndef GTA4_QA_AUTOPILOT_H
#define GTA4_QA_AUTOPILOT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize autopilot from environment variables (idempotent, safe to call multiple times). */
void gta4_qa_autopilot_init(void);

/* Called once per D3D9 Present() frame from d3d9_shim.c. */
void gta4_qa_autopilot_on_present(uint32_t frame);

/* Atomic JSON flush (.tmp + rename) to explicit path or GTA4_QA_AUTOPILOT_JSON. */
int  gta4_qa_autopilot_flush_json(const char *path);
int  gta4_qa_autopilot_flush_env(void);

/* Shutdown observer thread and flush final JSON. */
void gta4_qa_autopilot_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_QA_AUTOPILOT_H */
