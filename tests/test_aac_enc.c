#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aac_enc.h"

#define CHUNK 352
#define MAX_UNITS 512

typedef struct {
    uint8_t *data;
    int size;
    uint32_t rtp;
} unit_t;

typedef struct {
    unit_t units[MAX_UNITS];
    int count;
    long bytes;
} stream_t;

/* Deterministic noise under full scale, the same for a given seed. */
static void fill_pcm(uint8_t *pcm, int frames, int bit_depth, uint32_t *seed)
{
    for (int i = 0; i < frames * 2; i++) {
        *seed = *seed * 1664525u + 1013904223u;
        uint32_t value = *seed >> 2;
        if (bit_depth == 24) *pcm++ = (uint8_t)(value >> 8);
        *pcm++ = (uint8_t)(value >> 16);
        *pcm++ = (uint8_t)(value >> 24);
    }
}

/* Feed `chunks` chunks from `rtp` on and collect the units; seed 0 feeds
 * silence. Returns the RTP timestamp after the last chunk. */
static uint32_t feed(struct aac_enc *enc, stream_t *out, int chunks,
                     int bit_depth, uint32_t rtp, uint32_t seed)
{
    uint8_t pcm[CHUNK * 2 * 3];
    memset(pcm, 0, sizeof(pcm));
    for (int i = 0; i < chunks; i++, rtp += CHUNK) {
        if (seed) fill_pcm(pcm, CHUNK, bit_depth, &seed);
        unit_t unit = {0};
        assert(aac_enc_encode(enc, pcm, CHUNK, rtp, &unit.data, &unit.size,
                              &unit.rtp));
        assert(!unit.data == !unit.size);
        if (!unit.data) continue;
        assert(out->count < MAX_UNITS);
        out->units[out->count++] = unit;
        out->bytes += unit.size;
    }
    return rtp;
}

static void clear(stream_t *stream)
{
    for (int i = 0; i < stream->count; i++) free(stream->units[i].data);
    memset(stream, 0, sizeof(*stream));
}

/* The first unit lies one unit before the audio, the rest follow without a
 * gap, and the bit rate is the one we promise. */
static void test_unit_timestamps(int sample_rate, int bit_depth)
{
    struct aac_enc *enc = aac_enc_create(sample_rate, bit_depth);
    assert(enc);
    stream_t out = {0};
    /* starts just below the wrap of the 32-bit RTP timestamp */
    uint32_t start = UINT32_MAX - 5000;
    int chunks = 3 * sample_rate / CHUNK;
    feed(enc, &out, chunks, bit_depth, start, 7);
    assert(out.count == chunks * CHUNK / AAC_ENC_UNIT_FRAMES - 1);
    for (int i = 0; i < out.count; i++)
        assert(out.units[i].rtp ==
               start + (uint32_t)((i - 1) * AAC_ENC_UNIT_FRAMES));
    double seconds = (double)out.count * AAC_ENC_UNIT_FRAMES / sample_rate;
    double kbits = (double)out.bytes * 8 / 1000 / seconds;
    assert(kbits > 240 && kbits < 272);
    clear(&out);
    aac_enc_destroy(enc);
}

/* AAC_ENC_TAIL_FRAMES of silence brings out the last frame of the audio,
 * wherever in a unit it falls. */
static void test_tail_brings_out_everything(void)
{
    for (int chunks = 30; chunks < 42; chunks++) {
        struct aac_enc *enc = aac_enc_create(44100, 16);
        assert(enc);
        stream_t out = {0};
        uint32_t end = feed(enc, &out, chunks, 16, 0, 7);
        assert(out.units[out.count - 1].rtp + AAC_ENC_UNIT_FRAMES < end);
        int tail = (AAC_ENC_TAIL_FRAMES + CHUNK - 1) / CHUNK;
        feed(enc, &out, tail, 16, end, 0);
        assert(out.units[out.count - 1].rtp + AAC_ENC_UNIT_FRAMES >= end);
        clear(&out);
        aac_enc_destroy(enc);
    }
}

/* After a jump in the timeline the units are those of an encoder that never
 * heard the audio before it: nothing old can come back. A continued timeline
 * keeps that audio. */
static void test_jump_drops_what_was_held(void)
{
    struct aac_enc *used = aac_enc_create(44100, 16);
    struct aac_enc *fresh = aac_enc_create(44100, 16);
    assert(used && fresh);
    for (int before = 1; before < 12; before++) {
        stream_t old = {0}, after = {0}, expected = {0};
        uint32_t end = feed(used, &old, before, 16, 1000, 7);
        uint32_t start = end + 4410;
        feed(used, &after, 20, 16, start, 99);
        feed(fresh, &expected, 20, 16, start, 99);
        assert(after.count == expected.count && after.count > 0);
        assert(after.units[0].rtp == start - AAC_ENC_UNIT_FRAMES);
        for (int i = 0; i < after.count; i++) {
            assert(after.units[i].rtp == expected.units[i].rtp);
            assert(after.units[i].size == expected.units[i].size);
            assert(!memcmp(after.units[i].data, expected.units[i].data,
                           (size_t)after.units[i].size));
        }
        clear(&old);
        clear(&after);
        clear(&expected);
    }
    aac_enc_destroy(used);
    aac_enc_destroy(fresh);
}

/* 24-bit samples carry the 16-bit ones in their top bytes: the same audio
 * gives the same units, and the low byte counts. */
static void test_24_bit_samples(void)
{
    for (int low = 0; low < 2; low++) {
        struct aac_enc *enc16 = aac_enc_create(44100, 16);
        struct aac_enc *enc24 = aac_enc_create(44100, 24);
        assert(enc16 && enc24);
        uint32_t seed = 7, rtp = 0;
        long differing = 0;
        for (int i = 0; i < 40; i++, rtp += CHUNK) {
            uint8_t s16[CHUNK * 4], s24[CHUNK * 6];
            fill_pcm(s16, CHUNK, 16, &seed);
            for (int j = 0; j < CHUNK * 2; j++) {
                s24[j * 3] = low ? (uint8_t)(j * 31) : 0;
                memcpy(s24 + j * 3 + 1, s16 + j * 2, 2);
            }
            unit_t a = {0}, b = {0};
            assert(aac_enc_encode(enc16, s16, CHUNK, rtp, &a.data, &a.size,
                                  &a.rtp));
            assert(aac_enc_encode(enc24, s24, CHUNK, rtp, &b.data, &b.size,
                                  &b.rtp));
            if (a.size != b.size || (a.size && memcmp(a.data, b.data,
                                                      (size_t)a.size)))
                differing++;
            free(a.data);
            free(b.data);
        }
        assert(low ? differing > 0 : differing == 0);
        aac_enc_destroy(enc16);
        aac_enc_destroy(enc24);
    }
}

int main(void)
{
    test_unit_timestamps(44100, 16);
    test_unit_timestamps(44100, 24);
    test_unit_timestamps(48000, 16);
    test_unit_timestamps(48000, 24);
    test_24_bit_samples();
    test_tail_brings_out_everything();
    test_jump_drops_what_was_held();
    puts("aac_enc tests passed");
    return 0;
}
