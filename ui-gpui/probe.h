#ifndef MIDISPLAY_GPUI_PROBE_H
#define MIDISPLAY_GPUI_PROBE_H
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
// G2 in-process, one event loop. Request returns false when queue is full.
// 1 panel, 2 center, 3 HUD, 4 rulers, 5 close all, 6 quit, 7..9 dismiss
// panel/HUD/rulers, 10 capture test scene, 11 brightness, 12 page, 13 restore preferences, 14 tab, 15 toggle audio mode.
// Events 1..4 borrow NSView*/HWND, 100 ready, 101 quit, 102 dismissed,
// 103 capture ended, 104 error, 105 group opened, 106 save preferences, 107 status, 108 active tab.
// 16/17 show/hide notification, 18 modal, 19 toggle module.
// Events 109 borrowed UTF-8 display name (copy before return), 110 fullscreen, 111 modal.
// 112 calibration changed on release, 113 commit the name editor.
// G3 v1. JSON UTF-8; both ends copy before returning.
// Downlink snapshot (md_live_snapshot) capped at 512 KiB (524288 B).
// Uplink command (event 120) borrows raw = bytes, value = length, capped at 4 KiB (4096 B).
bool md_live_snapshot(const uint8_t *data, uintptr_t length);
void md_name(uint32_t index, const uint8_t *data, uintptr_t length);
typedef void (*MDProbeEvent)(uint32_t, uintptr_t, uint32_t);
#ifdef _WIN32
int32_t md_panel_radius(uint32_t client_width, uint32_t dpi);
float md_ui_scale(void);
float md_layout_scale(float width, float height);
#endif
void md_run(MDProbeEvent callback);
bool md_request(uint32_t command, uint32_t argument);

// Phase 2 IPC client adapter (JSON-RPC 2.0 over local UDS on macOS / Named Pipe on Windows).
// Both thin native shells (macOS MiDisplayUI.app and Windows MiDisplayUI.exe) share this exact C ABI.
//
// Starts the background IPC session & automatic exponential-backoff reconnect loop.
// Pass NULL or "" for config_dir_utf8 to use default OS paths (or MIDISPLAY_CONFIG_DIR).
bool md_ipc_start(const char *config_dir_utf8);
// Starts the IPC adapter with optional config_dir and explicit UDS/Named Pipe endpoint overrides.
bool md_ipc_start_with_endpoint(const char *config_dir_utf8, const char *endpoint_utf8);
// Submits an uplink GPUI command JSON payload (raw event 120 JSON or enriched by native interactive
// prompts with "text"/"text2", or native rename {"op":"profileName","key":...,"text":...}).
// Copies the UTF-8 buffer synchronously before returning.
bool md_ipc_submit_command(const uint8_t *json, uintptr_t len);
// Persists GPUI appearance bitmask (event 106 / Model::prefs()) via `config.set` over IPC.
bool md_ipc_save_prefs(uint32_t prefs_bits);
// Reports open GPUI window bitmask (bit 1=panel, 2=center, 3=hud, 4=rulers, 16=notice) and
// active control-center page index (0..11, or UINT32_MAX when center is closed) via `ui.report_state`.
void md_ipc_report_ui_state(uint32_t open_windows_mask, uint32_t active_page);
// Requests graceful headless engine shutdown (`daemon.stop`) via IPC.
bool md_ipc_request_daemon_stop(void);
// Returns true when the IPC adapter currently holds an active engine session.
bool md_ipc_is_connected(void);
// Gracefully shuts down the IPC adapter and joins its background threads.
void md_ipc_stop(void);
#ifdef __cplusplus
}
#endif
#endif /* MIDISPLAY_GPUI_PROBE_H */
