/*
 * Copyright (C) 2024-2026 Music Assistant Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "raop_session.h"

#include "raop_client.h"

#define RAOP_SESSION_MIN_START_LEAD_MS 200
/* Kept between a flushed head and the next start's first frame: a resume
 * re-sends its backlog from one chunk before its start, and one more chunk
 * covers the frame rounding and the strict "above" of the flush line. */
#define RAOP_SESSION_FLUSH_MARGIN_FRAMES (2 * DEFAULT_FRAMES_PER_CHUNK)

/* The receiver drops every frame stamped below the head a FLUSH names
 * (raopcl_flush, philippe44/libraop#60), so a start after a flush has to put
 * its first frame above that line. A process runs one RAOP client at most;
 * the line belongs to the client that set it. */
static struct {
    struct raopcl_s *client;
    /* audible instant libraop's head can reach ahead of the wall clock
     * from the last start: the start itself, or a resume's re-sent backlog */
    uint64_t start_head_ntp;
    /* earliest audible start above the last flush line, 0 = none */
    uint64_t floor_ntp;
} g_flush;

static uint64_t unix_ms_to_ntp(uint64_t ms)
{
    return ((ms / 1000) << 32) | (((ms % 1000) << 32) / 1000);
}

static uint64_t ntp_to_unix_ms(uint64_t ntp)
{
    return (ntp >> 32) * 1000ULL + (((ntp & 0xFFFFFFFFULL) * 1000ULL) >> 32);
}

static uint64_t latency_ntp(struct raopcl_s *client)
{
    return TS2NTP(raopcl_latency(client), raopcl_sample_rate(client));
}

static void flush_line_claim(struct raopcl_s *client)
{
    if (g_flush.client == client) return;
    g_flush.client = client;
    g_flush.start_head_ntp = 0;
    g_flush.floor_ntp = 0;
}

/* Record the line raopcl_flush is about to name. Between starts libraop's head
 * trails the wall clock (raopcl_accept_frames admits a chunk only once now has
 * passed it), so the head is audible one latency from now at most, or at what
 * the last start stamped beyond that. */
static void flush_line_note(struct raopcl_s *client)
{
    flush_line_claim(client);
    uint64_t head_ntp = raopcl_get_ntp(NULL) + latency_ntp(client);
    if (g_flush.start_head_ntp > head_ntp) head_ntp = g_flush.start_head_ntp;
    g_flush.floor_ntp =
        head_ntp + TS2NTP(RAOP_SESSION_FLUSH_MARGIN_FRAMES,
                          raopcl_sample_rate(client));
}

/* Earliest feasible audible start: the minimum lead from now, and above the
 * last flush line while that line is still ahead. */
static uint64_t start_floor(struct raopcl_s *client)
{
    uint64_t floor = raopcl_get_ntp(NULL) + MS2NTP(RAOP_SESSION_MIN_START_LEAD_MS);
    if (g_flush.client == client && g_flush.floor_ntp > floor)
        floor = g_flush.floor_ntp;
    return floor;
}

/* Hand libraop the first frame's audible instant, back-dated by the latency
 * it sends ahead. head_ntp is how far its head can run from this start. */
static bool start_audible_at(struct raopcl_s *client, uint64_t audible_ntp,
                             uint64_t head_ntp)
{
    flush_line_claim(client);
    g_flush.start_head_ntp = head_ntp;
    return raopcl_start_at(client, audible_ntp - latency_ntp(client));
}

/* Resolve a commanded start: a feasible nonzero request is honored exactly; a
 * request behind the feasibility floor is corrected FORWARD to the floor
 * (audio always flows), and a request of 0 picks the floor. *at_unix_ms
 * always receives the true audible instant so the caller can verify. */
static void resolve_start(struct raopcl_s *client, uint64_t start_unix_ms,
                          uint64_t *audible_ntp, uint64_t *at_unix_ms)
{
    uint64_t lead = MS2NTP(RAOP_SESSION_MIN_START_LEAD_MS);
    uint64_t floor = start_floor(client);
    uint64_t requested = start_unix_ms ? unix_ms_to_ntp(start_unix_ms) : 0;
    if (start_unix_ms && requested >= floor) {
        *audible_ntp = requested;
        if (at_unix_ms) *at_unix_ms = start_unix_ms;
        return;
    }
    /* Corrected forward with one extra lead of slack (the floor moves with
     * the wall clock, so a corrective retry at a bare floor would chase it);
     * a request of 0 takes the floor directly. */
    *audible_ntp = start_unix_ms ? floor + lead : floor;
    if (at_unix_ms) *at_unix_ms = ntp_to_unix_ms(*audible_ntp);
}

ap2_commit_result_t raop_session_commit(struct raopcl_s *client,
                                        uint64_t start_unix_ms,
                                        uint64_t *at_unix_ms)
{
    if (!client) return AP2_COMMIT_FAILED;

    raop_state_t state = raopcl_state(client);
    if (state != RAOP_STREAMING && state != RAOP_FLUSHED)
        return AP2_COMMIT_FAILED;

    if (state == RAOP_STREAMING) flush_line_note(client);
    uint64_t audible_ntp = 0;
    resolve_start(client, start_unix_ms, &audible_ntp, at_unix_ms);

    /* A commanded (re)start discards the old backlog. pause() would preserve
     * one latency window and replay it before the new track. */
    raopcl_stop(client);
    if (state == RAOP_STREAMING) {
        if (!raopcl_flush(client)) return AP2_COMMIT_FAILED;
    }

    return start_audible_at(client, audible_ntp, audible_ntp)
               ? AP2_COMMIT_OK
               : AP2_COMMIT_FAILED;
}

ap2_commit_result_t raop_session_start_at(struct raopcl_s *client,
                                          uint64_t start_unix_ms,
                                          uint64_t *at_unix_ms)
{
    if (!client) return AP2_COMMIT_FAILED;
    raop_state_t state = raopcl_state(client);
    /* The corrective round of a group start re-STARTs a stream that is still
     * playing, with no FLUSH before it. Re-anchor it the way the first START
     * does: commit stops and flushes the receiver, then starts it at the new
     * instant. */
    if (state == RAOP_STREAMING)
        return raop_session_commit(client, start_unix_ms, at_unix_ms);
    if (state != RAOP_FLUSHED) return AP2_COMMIT_FAILED;

    uint64_t audible_ntp = 0;
    resolve_start(client, start_unix_ms, &audible_ntp, at_unix_ms);

    return start_audible_at(client, audible_ntp, audible_ntp)
               ? AP2_COMMIT_OK
               : AP2_COMMIT_FAILED;
}

bool raop_session_flush(struct raopcl_s *client)
{
    if (!client) return false;
    raop_state_t state = raopcl_state(client);
    if (state != RAOP_STREAMING && state != RAOP_FLUSHED) return false;
    raopcl_stop(client);
    if (state == RAOP_FLUSHED) return true;
    flush_line_note(client);
    return raopcl_flush(client);
}

bool raop_session_standby(struct raopcl_s *client)
{
    return raop_session_flush(client);
}

bool raop_session_pause(struct raopcl_s *client)
{
    if (!client) return false;
    raop_state_t state = raopcl_state(client);
    if (state == RAOP_FLUSHED) return true;
    if (state != RAOP_STREAMING) return false;
    raopcl_pause(client);
    flush_line_note(client);
    return raopcl_flush(client);
}

bool raop_session_resume(struct raopcl_s *client)
{
    if (!client) return false;
    raop_state_t state = raopcl_state(client);
    if (state != RAOP_FLUSHED && state != RAOP_STREAMING) return false;
    /* Every pause flushes, so a stream that still streams is not paused:
     * libraop would not re-anchor it, and the head it runs to stays. */
    if (state == RAOP_STREAMING) return true;

    /* An un-pause keeps the minimum lead and is not held above the pause's
     * flush line: libraop re-sends the paused backlog, re-stamped from the new
     * start, and shairport-sync plays it without a loss. That backlog is up to
     * one latency long, so its head runs that far beyond the start. */
    uint64_t audible_ntp =
        raopcl_get_ntp(NULL) + MS2NTP(RAOP_SESSION_MIN_START_LEAD_MS);
    return start_audible_at(client, audible_ntp,
                            audible_ntp + latency_ntp(client));
}

bool raop_session_start_audible(struct raopcl_s *client, uint64_t audible_ntp)
{
    if (!client) return false;
    return start_audible_at(client, audible_ntp, audible_ntp);
}

void raop_session_forget(struct raopcl_s *client)
{
    if (g_flush.client == client) g_flush.client = NULL;
}

int raop_session_warm_lead_ms(struct raopcl_s *client)
{
    if (!client) return 0;
    uint64_t rate = raopcl_sample_rate(client);
    if (!rate) return 0;
    uint64_t frames =
        (uint64_t)raopcl_latency(client) + RAOP_SESSION_FLUSH_MARGIN_FRAMES;
    return (int)((frames * 1000 + rate - 1) / rate);
}

uint64_t raop_session_next_head_unix_ms(uint64_t playtime_ntp,
                                        uint32_t chunk_frames,
                                        uint32_t sample_rate)
{
    if (!playtime_ntp) return 0;
    return ntp_to_unix_ms(playtime_ntp + TS2NTP(chunk_frames, sample_rate));
}
