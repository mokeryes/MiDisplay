#pragma once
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
#ifdef __cplusplus
}
#endif
