/**
 * @file	savestate_profile.h
 * @brief	Per-game save-state profiles and frontend IPC (Windows build)
 *
 * The Windows build of NP2kai keeps the original statsave engine but, by
 * default, stores slots next to the INI file.  When the frontend starts the
 * emulator with /ssprofile:<id>, slots are redirected to
 * <root>\<id>\slotNN.nst and a small file-based IPC bridge is enabled.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** Read /ssprofile:, /ssroot: and /ssipc: from the command line. */
void savestate_profile_initialize(void);

/** Called once per emulated frame (emulation thread). */
void savestate_profile_process(void);

/** Best-effort status update on shutdown. */
void savestate_profile_terminate(void);

/** TRUE when per-game profiles are active (/ssprofile: was supplied). */
BOOL savestate_profile_enabled(void);

/**
 * Map a legacy statsave extension ("S00".."S09" or "00".."09") to the
 * current profile slot file.  Returns FALSE when not applicable, in which
 * case the caller must keep the legacy INI-relative behaviour.
 */
BOOL savestate_profile_stat_path(OEMCHAR *path, const OEMCHAR *ext, int size);

#ifdef __cplusplus
}
#endif
