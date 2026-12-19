#ifndef MIDISPLAY_OPUS_H
#define MIDISPLAY_OPUS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MdOpusEncoder MdOpusEncoder;
typedef struct MdOpusDecoder MdOpusDecoder;

int32_t md_opus_encoder_size(int32_t channels);
int32_t md_opus_decoder_size(int32_t channels);

MdOpusEncoder* md_opus_encoder_create(
    int32_t sample_rate_hz,
    int32_t channels,
    int32_t bitrate_bps);
void md_opus_encoder_destroy(MdOpusEncoder* enc);
int32_t md_opus_encoder_set_bitrate(MdOpusEncoder* enc, int32_t bitrate_bps);
int32_t md_opus_encoder_reset(MdOpusEncoder* enc);
int32_t md_opus_encoder_lookahead(const MdOpusEncoder* enc);
int32_t md_opus_encode_float(
    MdOpusEncoder* enc,
    const float* pcm,
    int32_t frame_size,
    uint8_t* out_data,
    int32_t max_data_bytes);

MdOpusDecoder* md_opus_decoder_create(int32_t sample_rate_hz, int32_t channels);
void md_opus_decoder_destroy(MdOpusDecoder* dec);
int32_t md_opus_decoder_reset(MdOpusDecoder* dec);
int32_t md_opus_decode_float(
    MdOpusDecoder* dec,
    const uint8_t* data,
    int32_t len,
    float* out_pcm,
    int32_t frame_size);

#ifdef __cplusplus
}
#endif

#endif /* MIDISPLAY_OPUS_H */
