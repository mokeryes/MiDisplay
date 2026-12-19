#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct MdAec3Opaque MdAec3Handle;

// 固定工作于 48000 Hz, 10ms 帧 = 480 float32 样本 (范围 [-1.0f, +1.0f])
MdAec3Handle* md_aec3_create(int sample_rate_hz, int render_channels, int capture_channels);
void md_aec3_destroy(MdAec3Handle* handle);
void md_aec3_reset(MdAec3Handle* handle);
void md_aec3_set_stream_delay_ms(MdAec3Handle* handle, int delay_ms);
void md_aec3_analyze_render(MdAec3Handle* handle, const float* render_10ms);
void md_aec3_process_capture(MdAec3Handle* handle, float* capture_10ms, int is_saturated);
void md_aec3_get_metrics(const MdAec3Handle* handle, int* out_delay_ms, float* out_erle_db);

#ifdef __cplusplus
}
#endif
