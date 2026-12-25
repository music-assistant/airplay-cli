/*
 * AAC-LC encoder for the buffered stream, on FFmpeg's native encoder (see
 * aac_enc.h).
 *
 * Copyright (C) 2024-2026 Music Assistant Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "aac_enc.h"

#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>

#define AAC_ENC_BIT_RATE 256000

struct aac_enc {
    int sample_rate;
    int bit_depth;
    AVCodecContext *codec;
    AVFrame *frame;       /* the unit being filled, planar float */
    AVPacket *packet;
    int filled;           /* frames in it so far */
    uint32_t start_rtp;   /* RTP timestamp of the stream's first frame */
    int64_t position;     /* frames fed since then */
};

static bool aac_enc_open(struct aac_enc *enc);
static void aac_enc_fill(struct aac_enc *enc, const uint8_t *pcm, int frames);
static bool aac_enc_take(struct aac_enc *enc, uint8_t **unit, int *size,
                         uint32_t *unit_rtp);

struct aac_enc *aac_enc_create(int sample_rate, int bit_depth)
{
    struct aac_enc *enc = calloc(1, sizeof(*enc));
    if (!enc) return NULL;
    av_log_set_level(AV_LOG_ERROR);
    enc->sample_rate = sample_rate;
    enc->bit_depth = bit_depth;
    enc->frame = av_frame_alloc();
    enc->packet = av_packet_alloc();
    if (!enc->frame || !enc->packet || !aac_enc_open(enc)) {
        aac_enc_destroy(enc);
        return NULL;
    }
    return enc;
}

void aac_enc_destroy(struct aac_enc *enc)
{
    if (!enc) return;
    avcodec_free_context(&enc->codec);
    av_frame_free(&enc->frame);
    av_packet_free(&enc->packet);
    free(enc);
}

bool aac_enc_encode(struct aac_enc *enc, const uint8_t *pcm, int frames,
                    uint32_t rtp, uint8_t **unit, int *size,
                    uint32_t *unit_rtp)
{
    *unit = NULL;
    *size = 0;
    /* The encoder overlaps neighbouring units, so what it holds may only be
     * joined by the audio that follows it on the timeline. */
    if (enc->position && rtp != enc->start_rtp + (uint32_t)enc->position &&
        !aac_enc_open(enc))
        return false;
    if (!enc->position) enc->start_rtp = rtp;

    while (frames > 0) {
        int room = AAC_ENC_UNIT_FRAMES - enc->filled;
        int count = frames < room ? frames : room;
        if (!enc->filled && av_frame_make_writable(enc->frame) < 0)
            return false;
        aac_enc_fill(enc, pcm, count);
        pcm += count * 2 * (enc->bit_depth / 8);
        frames -= count;
        if (enc->filled == AAC_ENC_UNIT_FRAMES &&
            !aac_enc_take(enc, unit, size, unit_rtp))
            return false;
    }
    return true;
}

/* Open a fresh encoder, dropping whatever the current one holds. */
static bool aac_enc_open(struct aac_enc *enc)
{
    avcodec_free_context(&enc->codec);
    av_frame_unref(enc->frame);
    enc->filled = 0;
    enc->position = 0;

    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    AVCodecContext *ctx = enc->codec = avcodec_alloc_context3(codec);
    if (!ctx) return false;
    ctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
    ctx->sample_rate = enc->sample_rate;
    ctx->time_base = (AVRational){1, enc->sample_rate};
    ctx->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
    ctx->bit_rate = AAC_ENC_BIT_RATE;
    ctx->flags |= AV_CODEC_FLAG_BITEXACT;   /* no encoder name in the stream */
    if (avcodec_open2(ctx, codec, NULL) < 0) return false;

    enc->frame->format = ctx->sample_fmt;
    enc->frame->sample_rate = ctx->sample_rate;
    enc->frame->ch_layout = ctx->ch_layout;
    enc->frame->nb_samples = AAC_ENC_UNIT_FRAMES;
    return av_frame_get_buffer(enc->frame, 0) >= 0;
}

/* Add PCM to the unit being filled. */
static void aac_enc_fill(struct aac_enc *enc, const uint8_t *pcm, int frames)
{
    int bytes = enc->bit_depth / 8;
    for (int i = 0; i < frames * 2; i++, pcm += bytes) {
        uint32_t top = (uint32_t)pcm[bytes - 1] << 24 |
                       (uint32_t)pcm[bytes - 2] << 16;
        if (bytes == 3) top |= (uint32_t)pcm[0] << 8;
        float *channel = (float *)enc->frame->data[i & 1];
        channel[enc->filled + i / 2] = (float)(int32_t)top / 2147483648.0f;
    }
    enc->filled += frames;
    enc->position += frames;
}

/* Encode the filled unit and take the one it completes: the encoder looks one
 * unit ahead, so the first of a stream completes none. */
static bool aac_enc_take(struct aac_enc *enc, uint8_t **unit, int *size,
                         uint32_t *unit_rtp)
{
    enc->filled = 0;
    enc->frame->pts = enc->position - AAC_ENC_UNIT_FRAMES;
    if (avcodec_send_frame(enc->codec, enc->frame) < 0) return false;
    int result = avcodec_receive_packet(enc->codec, enc->packet);
    if (result == AVERROR(EAGAIN)) return true;
    if (result < 0) return false;
    *unit = malloc((size_t)enc->packet->size);
    if (*unit) {
        memcpy(*unit, enc->packet->data, (size_t)enc->packet->size);
        *size = enc->packet->size;
        /* The packet's own timestamp already takes off the encoder's delay. */
        *unit_rtp = enc->start_rtp + (uint32_t)enc->packet->pts;
    }
    av_packet_unref(enc->packet);
    return *unit != NULL;
}
