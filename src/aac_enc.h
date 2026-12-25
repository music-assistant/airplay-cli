/*
 * AAC-LC encoder for the buffered stream: 256 kbit/s stereo, as raw access
 * units (no ADTS headers).
 *
 * Copyright (C) 2024-2026 Music Assistant Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AAC_ENC_H
#define AAC_ENC_H

#include <stdbool.h>
#include <stdint.h>

/* Audio frames in one access unit. */
#define AAC_ENC_UNIT_FRAMES 1024

/* The encoder holds back up to this many frames of what it was given: this
 * much silence after the last chunk brings all of the audio out. */
#define AAC_ENC_TAIL_FRAMES (3 * AAC_ENC_UNIT_FRAMES)

struct aac_enc;

/*
 * Create an encoder for stereo PCM, or NULL when it cannot be set up.
 *
 * :param sample_rate: 44100 or 48000.
 * :param bit_depth: 16 (s16) or 24 (packed s24), little-endian interleaved.
 */
struct aac_enc *aac_enc_create(int sample_rate, int bit_depth);

void aac_enc_destroy(struct aac_enc *enc);

/*
 * Feed one chunk of PCM and take the access unit it completes, if any. A chunk
 * that does not continue the previous one (its rtp is not where that one
 * ended) starts a new stream: audio still held back from before is dropped.
 *
 * :param pcm: the chunk, at most AAC_ENC_UNIT_FRAMES frames.
 * :param rtp: RTP timestamp of the chunk's first frame.
 * :param unit: receives the access unit (caller frees), or NULL when this
 *              chunk completed none.
 * :param size: receives its size in bytes.
 * :param unit_rtp: receives the RTP timestamp of the first frame a decoder
 *                  gets out of the unit. The first unit of a stream lies one
 *                  unit before the audio: decoders need it to start cleanly.
 * :return: false when encoding failed.
 */
bool aac_enc_encode(struct aac_enc *enc, const uint8_t *pcm, int frames,
                    uint32_t rtp, uint8_t **unit, int *size,
                    uint32_t *unit_rtp);

#endif /* AAC_ENC_H */
