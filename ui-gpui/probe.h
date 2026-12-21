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
typedef void (*MDProbeEvent)(uint32_t, uintptr_t, uint32_t);
void md_run(MDProbeEvent callback);
bool md_request(uint32_t command, uint32_t argument);
#ifdef __cplusplus
}
#endif
