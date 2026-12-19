#include "midisplay_opus.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "celt.h"
#include "modes.h"
#include "opus_defines.h"

#define MD_OPUS_SAMPLE_RATE_HZ 48000
#define MD_OPUS_FRAME_SIZE_5MS 240
#define MD_OPUS_DEFAULT_COMPLEXITY 5
#define MD_OPUS_FULLBAND_END_BAND 21
#define MD_OPUS_MIN_BITRATE_BPS 16000
#define MD_OPUS_MAX_BITRATE_BPS 510000
#define MD_OPUS_MAX_CELT_BYTES 1275

/* RFC 6716 Section 3.1 Table 2:
 * Config 29 = Fullband CELT-only 5 ms, frame-count code c = 0 (1 frame).
 * Mono: (29 << 3) | (0 << 2) | 0 = 0xE8
 * Stereo: (29 << 3) | (1 << 2) | 0 = 0xEC
 */
#define MD_OPUS_TOC_FB_5MS_MONO 0xE8u
#define MD_OPUS_TOC_FB_5MS_STEREO 0xECu
#define MD_OPUS_TOC_STEREO_BIT 0x04u
#define MD_OPUS_TOC_CONFIG_MASK 0xFBu

#define MD_OPUS_ALIGN16(n) (((size_t)(n) + 15u) & ~(size_t)15u)

struct MdOpusEncoder {
    int32_t sample_rate_hz;
    int32_t channels;
    int32_t bitrate_bps;
    int32_t lookahead;
    CELTEncoder* celt;
};

struct MdOpusDecoder {
    int32_t sample_rate_hz;
    int32_t channels;
    CELTDecoder* celt;
};

static int md_opus_valid_channels(int32_t channels) {
    return (channels == 1) || (channels == 2);
}

static int md_opus_valid_bitrate(int32_t bitrate_bps) {
    return (bitrate_bps >= MD_OPUS_MIN_BITRATE_BPS) &&
           (bitrate_bps <= MD_OPUS_MAX_BITRATE_BPS);
}

int32_t md_opus_encoder_size(int32_t channels) {
    int celt_size;
    size_t total;
    if (!md_opus_valid_channels(channels)) {
        return OPUS_BAD_ARG;
    }
    celt_size = celt_encoder_get_size((int)channels);
    if (celt_size <= 0) {
        return OPUS_INTERNAL_ERROR;
    }
    total = MD_OPUS_ALIGN16(sizeof(MdOpusEncoder)) + (size_t)celt_size;
    return (int32_t)total;
}

int32_t md_opus_decoder_size(int32_t channels) {
    int celt_size;
    size_t total;
    if (!md_opus_valid_channels(channels)) {
        return OPUS_BAD_ARG;
    }
    celt_size = celt_decoder_get_size((int)channels);
    if (celt_size <= 0) {
        return OPUS_INTERNAL_ERROR;
    }
    total = MD_OPUS_ALIGN16(sizeof(MdOpusDecoder)) + (size_t)celt_size;
    return (int32_t)total;
}

MdOpusEncoder* md_opus_encoder_create(
    int32_t sample_rate_hz,
    int32_t channels,
    int32_t bitrate_bps) {
    int32_t total_size;
    uint8_t* raw;
    MdOpusEncoder* enc;
    CELTEncoder* celt;
    const CELTMode* mode = NULL;
    int err;

    if (sample_rate_hz != MD_OPUS_SAMPLE_RATE_HZ ||
        !md_opus_valid_channels(channels) ||
        !md_opus_valid_bitrate(bitrate_bps)) {
        return NULL;
    }

    total_size = md_opus_encoder_size(channels);
    if (total_size <= 0) {
        return NULL;
    }

    raw = (uint8_t*)calloc(1u, (size_t)total_size);
    if (raw == NULL) {
        return NULL;
    }

    enc = (MdOpusEncoder*)raw;
    celt = (CELTEncoder*)(raw + MD_OPUS_ALIGN16(sizeof(MdOpusEncoder)));

    err = celt_encoder_init(celt, MD_OPUS_SAMPLE_RATE_HZ, (int)channels, 0);
    if (err != OPUS_OK) {
        free(raw);
        return NULL;
    }

    /* Configure RFC 6716 standard Fullband 5 ms CELT-only (RESTRICTED_LOWDELAY). */
    err = celt_encoder_ctl(celt, CELT_SET_SIGNALLING(0));
    if (err == OPUS_OK) {
        err = celt_encoder_ctl(celt, OPUS_SET_COMPLEXITY(MD_OPUS_DEFAULT_COMPLEXITY));
    }
    if (err == OPUS_OK) {
        err = celt_encoder_ctl(celt, CELT_SET_START_BAND(0));
    }
    if (err == OPUS_OK) {
        err = celt_encoder_ctl(celt, CELT_SET_END_BAND(MD_OPUS_FULLBAND_END_BAND));
    }
    if (err == OPUS_OK) {
        err = celt_encoder_ctl(celt, OPUS_SET_VBR(1));
    }
    if (err == OPUS_OK) {
        err = celt_encoder_ctl(celt, OPUS_SET_VBR_CONSTRAINT(1));
    }
    if (err == OPUS_OK) {
        err = celt_encoder_ctl(celt, OPUS_SET_BITRATE((opus_int32)bitrate_bps));
    }
    if (err == OPUS_OK) {
        err = celt_encoder_ctl(celt, OPUS_SET_LSB_DEPTH(24));
    }
    if (err == OPUS_OK) {
        err = celt_encoder_ctl(celt, CELT_GET_MODE(&mode));
    }
    if (err != OPUS_OK || mode == NULL) {
        free(raw);
        return NULL;
    }

    enc->sample_rate_hz = sample_rate_hz;
    enc->channels = channels;
    enc->bitrate_bps = bitrate_bps;
    enc->lookahead = (int32_t)mode->overlap;
    enc->celt = celt;
    return enc;
}

void md_opus_encoder_destroy(MdOpusEncoder* enc) {
    if (enc != NULL) {
        free(enc);
    }
}

int32_t md_opus_encoder_set_bitrate(MdOpusEncoder* enc, int32_t bitrate_bps) {
    int err;
    if (enc == NULL || enc->celt == NULL || !md_opus_valid_bitrate(bitrate_bps)) {
        return OPUS_BAD_ARG;
    }
    err = celt_encoder_ctl(enc->celt, OPUS_SET_BITRATE((opus_int32)bitrate_bps));
    if (err != OPUS_OK) {
        return (int32_t)err;
    }
    enc->bitrate_bps = bitrate_bps;
    return OPUS_OK;
}

int32_t md_opus_encoder_reset(MdOpusEncoder* enc) {
    if (enc == NULL || enc->celt == NULL) {
        return OPUS_BAD_ARG;
    }
    return (int32_t)celt_encoder_ctl(enc->celt, OPUS_RESET_STATE);
}

int32_t md_opus_encoder_lookahead(const MdOpusEncoder* enc) {
    if (enc == NULL || enc->celt == NULL) {
        return OPUS_BAD_ARG;
    }
    return enc->lookahead;
}

int32_t md_opus_encode_float(
    MdOpusEncoder* enc,
    const float* pcm,
    int32_t frame_size,
    uint8_t* out_data,
    int32_t max_data_bytes) {
    int max_celt_bytes;
    int encoded;

    if (enc == NULL || enc->celt == NULL || pcm == NULL || out_data == NULL ||
        frame_size != MD_OPUS_FRAME_SIZE_5MS) {
        return OPUS_BAD_ARG;
    }
    if (max_data_bytes < 3) {
        return OPUS_BUFFER_TOO_SMALL;
    }

    max_celt_bytes = (int)(max_data_bytes - 1);
    if (max_celt_bytes > MD_OPUS_MAX_CELT_BYTES) {
        max_celt_bytes = MD_OPUS_MAX_CELT_BYTES;
    }

    out_data[0] = (enc->channels == 2)
        ? (uint8_t)MD_OPUS_TOC_FB_5MS_STEREO
        : (uint8_t)MD_OPUS_TOC_FB_5MS_MONO;

    encoded = celt_encode_with_ec(
        enc->celt,
        pcm,
        (int)frame_size,
        (unsigned char*)(out_data + 1),
        max_celt_bytes,
        NULL);
    if (encoded < 0) {
        return (int32_t)encoded;
    }
    return (int32_t)(encoded + 1);
}

MdOpusDecoder* md_opus_decoder_create(int32_t sample_rate_hz, int32_t channels) {
    int32_t total_size;
    uint8_t* raw;
    MdOpusDecoder* dec;
    CELTDecoder* celt;
    int err;

    if (sample_rate_hz != MD_OPUS_SAMPLE_RATE_HZ || !md_opus_valid_channels(channels)) {
        return NULL;
    }

    total_size = md_opus_decoder_size(channels);
    if (total_size <= 0) {
        return NULL;
    }

    raw = (uint8_t*)calloc(1u, (size_t)total_size);
    if (raw == NULL) {
        return NULL;
    }

    dec = (MdOpusDecoder*)raw;
    celt = (CELTDecoder*)(raw + MD_OPUS_ALIGN16(sizeof(MdOpusDecoder)));

    err = celt_decoder_init(celt, MD_OPUS_SAMPLE_RATE_HZ, (int)channels);
    if (err != OPUS_OK) {
        free(raw);
        return NULL;
    }

    err = celt_decoder_ctl(celt, CELT_SET_SIGNALLING(0));
    if (err == OPUS_OK) {
        err = celt_decoder_ctl(celt, CELT_SET_START_BAND(0));
    }
    if (err == OPUS_OK) {
        err = celt_decoder_ctl(celt, CELT_SET_END_BAND(MD_OPUS_FULLBAND_END_BAND));
    }
    if (err != OPUS_OK) {
        free(raw);
        return NULL;
    }

    dec->sample_rate_hz = sample_rate_hz;
    dec->channels = channels;
    dec->celt = celt;
    return dec;
}

void md_opus_decoder_destroy(MdOpusDecoder* dec) {
    if (dec != NULL) {
        free(dec);
    }
}

int32_t md_opus_decoder_reset(MdOpusDecoder* dec) {
    if (dec == NULL || dec->celt == NULL) {
        return OPUS_BAD_ARG;
    }
    return (int32_t)celt_decoder_ctl(dec->celt, OPUS_RESET_STATE);
}

int32_t md_opus_decode_float(
    MdOpusDecoder* dec,
    const uint8_t* data,
    int32_t len,
    float* out_pcm,
    int32_t frame_size) {
    if (dec == NULL || dec->celt == NULL || out_pcm == NULL ||
        frame_size != MD_OPUS_FRAME_SIZE_5MS) {
        return OPUS_BAD_ARG;
    }

    if (data == NULL || len == 0) {
        /* Native CELT packet loss concealment (PLC). */
        return (int32_t)celt_decode_with_ec(
            dec->celt,
            NULL,
            0,
            out_pcm,
            (int)frame_size,
            NULL,
            0);
    }

    if (len < 2 || len > (MD_OPUS_MAX_CELT_BYTES + 1)) {
        return OPUS_INVALID_PACKET;
    }

    {
        uint8_t toc = data[0];
        int stereo_bit = (toc & MD_OPUS_TOC_STEREO_BIT) != 0 ? 2 : 1;
        if ((toc & MD_OPUS_TOC_CONFIG_MASK) != MD_OPUS_TOC_FB_5MS_MONO ||
            stereo_bit != dec->channels) {
            return OPUS_INVALID_PACKET;
        }
    }

    return (int32_t)celt_decode_with_ec(
        dec->celt,
        (const unsigned char*)(data + 1),
        (int)(len - 1),
        out_pcm,
        (int)frame_size,
        NULL,
        0);
}
