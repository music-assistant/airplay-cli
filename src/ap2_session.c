/*
 * Persistent session - single-stream flush-and-refill engine (see ap2_session.h)
 *
 * Threading model: one reader thread drains the persistent input fd into one
 * ring for the whole session. The command-pipe thread drives start/flush/
 * standby; the audio loop only ever calls ap2_session_read()/poll(). A FLUSH
 * must drain the input fd without racing the reader on the same descriptor, so
 * the cmdpipe thread parks the reader (drain_request -> reader_paused handshake)
 * before it resets the ring and drains the fd, then releases it onto the empty
 * ring to buffer the next track. The reader never blocks (the fd is
 * non-blocking and poll uses a short timeout), so the handshake is bounded and
 * the cmdpipe thread is never wedged.
 *
 * Copyright (C) 2024-2026 Music Assistant Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ap2_io.h"
#include "ap2_session.h"
#include "cross_log.h"

extern log_level *loglevel;

#define SRING_MIN_BYTES   (1u << 20)   /* 1 MiB floor */
#define SRING_SECONDS     4            /* ring depth in media time */
#define READER_POLL_MS    30           /* input poll slice; bounds pause latency */
#define SKIPS_MAX         4            /* replacements whose tail is still on its way in */

/* The single input ring, filled by the reader thread. */
typedef struct {
    uint8_t *data;
    size_t cap, rd, wr, fill;
    bool eof;        /* input closed (or read error): end of stream */
} sring_t;

/* Input the reader still has to discard for a replacement, as offsets into
 * all the input taken since the session was created. */
typedef struct {
    uint64_t from, until;
} skip_t;

struct ap2_session_s {
    ap2_session_ops_t ops;
    unsigned byte_rate;
    unsigned frame_bytes;
    unsigned ready_bytes;
    int idle_timeout_ms;
    int standby_timeout_ms;    /* >0: a standby park ends after this instead
                                  of idle_timeout_ms (STANDBY_TIMEOUT_MS) */
    int input_fd;              /* owned dup of the caller's PCM descriptor */

    pthread_mutex_t lock;
    pthread_cond_t can_read;   /* ring gained data / state changed */
    pthread_cond_t can_write;  /* ring gained space / abort / drain requested */
    pthread_cond_t reader_paused_cond;  /* reader entered the paused state */
    pthread_cond_t reader_resume_cond;  /* drain finished; reader may continue */

    pthread_t reader;
    bool reader_started;
    bool reader_paused;        /* reader parked for a drain */
    bool drain_request;        /* cmdpipe asked the reader to park */
    bool abort;                /* tear the reader down */

    ap2_session_state_t state;
    uint64_t epoch;            /* bumped on every START */
    uint64_t idle_since_ms;    /* monotonic ms when we last went idle */
    bool audio_seen;           /* first input bytes since create/FLUSH arrived */
    sring_t ring;

    uint64_t input_bytes;      /* input taken so far: queued, discarded, flushed */
    skip_t skips[SKIPS_MAX];   /* ascending, none of it taken yet */
    int skip_count;
    uint64_t replaced_until;   /* where the newest replacement stops discarding */
};

/* ---- ring helpers (called with s->lock held) ---- */

static bool sring_init(sring_t *r, unsigned byte_rate)
{
    size_t cap = (size_t)byte_rate * SRING_SECONDS;
    if (cap < SRING_MIN_BYTES) cap = SRING_MIN_BYTES;
    memset(r, 0, sizeof(*r));
    r->data = malloc(cap);
    if (!r->data) return false;
    r->cap = cap;
    return true;
}

static void sring_reset(sring_t *r)
{
    r->rd = r->wr = r->fill = 0;
    r->eof = false;
}

static size_t sring_pop(sring_t *r, uint8_t *buf, size_t want)
{
    size_t n = want < r->fill ? want : r->fill;
    size_t first = r->cap - r->rd;
    if (first > n) first = n;
    memcpy(buf, r->data + r->rd, first);
    memcpy(buf + first, r->data, n - first);
    r->rd = (r->rd + n) % r->cap;
    r->fill -= n;
    return n;
}

/* Advance past queued bytes without copying them out (see
 * ap2_session_discard). */
static size_t sring_drop(sring_t *r, size_t want)
{
    size_t n = want < r->fill ? want : r->fill;
    r->rd = (r->rd + n) % r->cap;
    r->fill -= n;
    return n;
}

/* Remove `len` queued bytes that end `newer` bytes before the newest one. */
static void sring_cut(sring_t *r, size_t newer, size_t len)
{
    size_t src = (r->wr + r->cap - newer) % r->cap;
    size_t dst = (src + r->cap - len) % r->cap;
    for (size_t i = 0; i < newer; i++)
        r->data[(dst + i) % r->cap] = r->data[(src + i) % r->cap];
    r->wr = (r->wr + r->cap - len) % r->cap;
    r->fill -= len;
}

static size_t sring_push(sring_t *r, const uint8_t *buf, size_t len)
{
    size_t space = r->cap - r->fill;
    size_t n = len < space ? len : space;
    size_t first = r->cap - r->wr;
    if (first > n) first = n;
    memcpy(r->data + r->wr, buf, first);
    memcpy(r->data, buf + first, n - first);
    r->wr = (r->wr + n) % r->cap;
    r->fill += n;
    return n;
}

/* ---- status emission (short callback; safe under the session lock) ---- */

static void emit(struct ap2_session_s *s, const char *fmt, ...)
{
    char line[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    s->ops.status(line);
}

/* ---- input reader thread (single, persistent) ---- */

/* Read+discard from the fd until it would block, and return how much that was.
 * Called by the cmdpipe thread under s->lock with the reader parked, so it has
 * exclusive fd access. */
static uint64_t drain_input_fd(int fd)
{
    uint8_t scratch[16384];
    uint64_t drained = 0;
    /* Cap the loop so a misbehaving writer that never stops can never wedge the
     * cmdpipe thread; MA stops writing old bytes before FLUSH, so a well-behaved
     * drain terminates on EAGAIN long before this. */
    for (int guard = 0; guard < 100000; guard++) {
        ssize_t n = read(fd, scratch, sizeof(scratch));
        if (n < 0 && errno == EINTR) continue;   /* retry: bytes may remain */
        if (n <= 0) break;   /* EAGAIN / EOF / error: nothing more to discard */
        drained += (uint64_t)n;
    }
    return drained;
}

/* Discard what a pending replacement covers at the head of `*len` input bytes
 * and return how much that was. With nothing to discard there, `*len` is cut
 * back to the bytes that come before the next discard. */
static size_t skip_input(struct ap2_session_s *s, size_t *len)
{
    if (!s->skip_count) return 0;
    skip_t *skip = &s->skips[0];
    if (skip->from > s->input_bytes) {
        uint64_t before = skip->from - s->input_bytes;
        if (before < *len) *len = (size_t)before;
        return 0;
    }
    uint64_t left = skip->until - s->input_bytes;
    size_t skipped = left < *len ? (size_t)left : *len;
    s->input_bytes += skipped;
    skip->from = s->input_bytes;
    if (skipped == left)
        memmove(skip, skip + 1, (size_t)--s->skip_count * sizeof(*skip));
    return skipped;
}

static void *reader_thread(void *arg)
{
    struct ap2_session_s *s = arg;
    uint8_t buf[16384];

    for (;;) {
        pthread_mutex_lock(&s->lock);
        /* Park on a drain request: the cmdpipe thread needs exclusive fd access
         * to drain it, so we release the lock and wait until the drain is done. */
        while (s->drain_request && !s->abort) {
            s->reader_paused = true;
            pthread_cond_broadcast(&s->reader_paused_cond);
            pthread_cond_wait(&s->reader_resume_cond, &s->lock);
        }
        s->reader_paused = false;
        bool abort = s->abort;
        bool at_eof = s->ring.eof;
        pthread_mutex_unlock(&s->lock);
        if (abort) break;

        if (at_eof) {
            /* Input closed (teardown): stay alive to honour pause/abort, but do
             * not busy-poll a closed descriptor. */
            usleep(20000);
            continue;
        }

        struct pollfd pfd = {.fd = s->input_fd, .events = POLLIN};
        int polled = poll(&pfd, 1, READER_POLL_MS);
        if (polled < 0 && errno == EINTR) continue;

        /* A drain may have been requested while we polled; park before touching
         * the fd so the cmdpipe thread keeps exclusive access. */
        pthread_mutex_lock(&s->lock);
        bool pause_now = s->drain_request;
        pthread_mutex_unlock(&s->lock);
        if (pause_now) continue;
        if (polled <= 0) continue;   /* timeout: no data yet */

        ssize_t n = read(s->input_fd, buf, sizeof(buf));
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (n <= 0) {
            /* A clean EOF (0) is the normal teardown path; a negative return is
             * a read error. Both end the stream. */
            int read_errno = errno;
            pthread_mutex_lock(&s->lock);
            s->ring.eof = true;
            /* Open the orphan window here. A closed input is the end of the
             * whole feed (a warm seek/next is a FLUSH, which keeps the writer
             * open), so what remains is a bounded playout — the ring, then the
             * receiver's queue — and no later audio can arrive to disarm it.
             * A caller that never comes back gets the same [STATUS]
             * idle_timeout as one that never started; a START re-opens it. */
            s->idle_since_ms = ap2_io_monotonic_ms();
            if (n == 0 && !s->audio_seen && s->ring.fill > 0) {
                /* A final short input can still form one silence-padded packet. */
                s->audio_seen = true;
                emit(s, "[STATUS] audio buffered_ms=%llu",
                     (unsigned long long)(s->ring.fill * 1000ULL /
                                          s->byte_rate));
            }
            pthread_cond_broadcast(&s->can_read);
            pthread_mutex_unlock(&s->lock);
            if (n < 0)
                LOG_ERROR("[SESSION] input read error: %s", strerror(read_errno));
            continue;
        }

        size_t off = 0;
        pthread_mutex_lock(&s->lock);
        while (off < (size_t)n && !s->abort && !s->drain_request) {
            size_t len = (size_t)n - off;
            size_t skipped = skip_input(s, &len);
            if (skipped) {
                off += skipped;
                continue;
            }
            size_t pushed = sring_push(&s->ring, buf + off, len);
            off += pushed;
            s->input_bytes += pushed;
            if (pushed) {
                pthread_cond_broadcast(&s->can_read);
                if (!s->audio_seen && s->ring.fill >= s->ready_bytes) {
                    /* One-shot per start cycle: the caller uses this to know
                     * one complete transport packet is buffered before it
                     * commands a START. */
                    s->audio_seen = true;
                    emit(s, "[STATUS] audio buffered_ms=%llu",
                         (unsigned long long)(s->ring.fill * 1000ULL /
                                              s->byte_rate));
                }
            }
            if (pushed < len)
                pthread_cond_wait(&s->can_write, &s->lock);
        }
        /* If a drain interrupted the push, the unwritten tail is pre-flush audio
         * and is dropped on purpose. */
        s->input_bytes += (size_t)n - off;
        pthread_mutex_unlock(&s->lock);
    }
    return NULL;
}

/* ---- replacing queued input (called with s->lock held) ---- */

static uint64_t min_u64(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

/* Make the replacement of ap2_session_replace(). Returns why it cannot be
 * made, NULL once it is. */
static const char *replace_tail(struct ap2_session_s *s, uint64_t tail_bytes,
                                uint64_t written_bytes, uint64_t *late_bytes)
{
    sring_t *r = &s->ring;
    uint64_t taken_in = s->input_bytes;
    if (s->state == AP2_SESSION_ENDED) return "no live session";
    if (r->eof) return "the input is closed";
    if (!tail_bytes || tail_bytes > written_bytes ||
        tail_bytes % s->frame_bytes || written_bytes % s->frame_bytes)
        return "the byte counts are not a tail of whole frames";

    /* A replacement that came too late for part of its tail discards as much
     * from the head of the audio that follows: `owed` is what the newest one
     * takes off the input from written_bytes on. */
    uint64_t owed = s->replaced_until > written_bytes
                        ? s->replaced_until - written_bytes : 0;
    /* The reader can be on either side of the caller's write position:
     * `ahead` is what was written before the command and is still to arrive,
     * `newer` what was written after it and is queued already. */
    uint64_t ahead = 0, newer = 0, owed_taken = 0;
    if (written_bytes >= taken_in) {
        ahead = written_bytes - taken_in;
        if (ahead > r->cap)
            return "more audio is on its way in than the input can hold";
        for (int i = 0; i < s->skip_count && s->skips[i].from < written_bytes; i++)
            ahead -= min_u64(s->skips[i].until, written_bytes) - s->skips[i].from;
    } else {
        owed_taken = min_u64(owed, taken_in - written_bytes);
        newer = taken_in - written_bytes - owed_taken;
        if (newer > r->fill)
            return "audio written after the command was sent already";
    }

    /* Take back as much of the tail as is still unsent: first what is still
     * to arrive, then what is queued. The rest of it is late. */
    uint64_t taken = min_u64(tail_bytes + owed, r->fill - newer + ahead);
    uint64_t taken_ahead = min_u64(taken, ahead);
    uint64_t late = tail_bytes + owed - taken;

    /* The discard of what is still to arrive starts behind the audio that
     * stays and the earlier discards in front of that, which stay too. */
    uint64_t from = taken_in + (ahead - taken_ahead);
    int kept = 0;
    for (; kept < s->skip_count && s->skips[kept].from < from; kept++)
        from += min_u64(s->skips[kept].until, written_bytes) -
                s->skips[kept].from;
    uint64_t until = written_bytes + late;
    if (until > from && kept == SKIPS_MAX)
        return "too many replacements are pending";

    /* Out of the queue go the queued part of the tail and, right behind it,
     * the late part's share of the newer audio. */
    uint64_t late_newer =
        min_u64(late > owed_taken ? late - owed_taken : 0, newer);
    sring_cut(r, (size_t)(newer - late_newer),
              (size_t)(taken - taken_ahead + late_newer));
    s->skip_count = kept;
    if (until > from) s->skips[s->skip_count++] = (skip_t){from, until};
    s->replaced_until = until;
    pthread_cond_broadcast(&s->can_write);
    if (late_bytes) *late_bytes = late;
    return NULL;
}

/* ---- public API ---- */

struct ap2_session_s *ap2_session_create(const ap2_session_ops_t *ops,
                                         unsigned byte_rate,
                                         unsigned frame_bytes,
                                         unsigned ready_bytes,
                                         int idle_timeout_ms, int input_fd)
{
    if (!ops || !ops->quiesce || !ops->flush || !ops->commit || !ops->resume ||
        !ops->stop || !ops->status || !byte_rate || !frame_bytes ||
        !ready_bytes || input_fd < 0)
        return NULL;
    struct ap2_session_s *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->ops = *ops;
    s->byte_rate = byte_rate;
    s->frame_bytes = frame_bytes;
    s->ready_bytes = ready_bytes;
    s->idle_timeout_ms = idle_timeout_ms;
    s->input_fd = -1;
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->can_read, NULL);
    pthread_cond_init(&s->can_write, NULL);
    pthread_cond_init(&s->reader_paused_cond, NULL);
    pthread_cond_init(&s->reader_resume_cond, NULL);
    s->state = AP2_SESSION_IDLE;
    s->idle_since_ms = ap2_io_monotonic_ms();
    if (!sring_init(&s->ring, byte_rate)) {
        ap2_session_destroy(s);
        return NULL;
    }
    if (ready_bytes > s->ring.cap) {
        LOG_ERROR("[SESSION] ready buffer exceeds ring capacity");
        ap2_session_destroy(s);
        return NULL;
    }

    /* Own a private, non-blocking dup of the caller's descriptor: the reader
     * polls for readiness and must never block, and the caller keeps its own
     * reference (killing the per-seek transcoder must not close our input). */
    s->input_fd = dup(input_fd);
    if (s->input_fd < 0) {
        LOG_ERROR("[SESSION] cannot dup input fd: %s", strerror(errno));
        ap2_session_destroy(s);
        return NULL;
    }
    /* The reader's poll loop and the FLUSH drain (which runs on the cmdpipe
     * thread under the session lock) both rely on reads never blocking, so a
     * blocking input fd is not survivable — refuse to start rather than risk
     * wedging the command thread later. */
    int fl = fcntl(s->input_fd, F_GETFL, 0);
    if (fl == -1 || fcntl(s->input_fd, F_SETFL, fl | O_NONBLOCK) == -1) {
        LOG_ERROR("[SESSION] cannot make the input fd non-blocking: %s",
                  strerror(errno));
        ap2_session_destroy(s);
        return NULL;
    }

    if (pthread_create(&s->reader, NULL, reader_thread, s) != 0) {
        LOG_ERROR("[SESSION] cannot start input reader");
        ap2_session_destroy(s);
        return NULL;
    }
    s->reader_started = true;
    return s;
}

void ap2_session_destroy(struct ap2_session_s *s)
{
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    s->state = AP2_SESSION_ENDED;
    s->abort = true;
    /* Wake the reader out of any wait (ring-full, paused, or state change). */
    pthread_cond_broadcast(&s->can_read);
    pthread_cond_broadcast(&s->can_write);
    pthread_cond_broadcast(&s->reader_resume_cond);
    pthread_mutex_unlock(&s->lock);
    if (s->reader_started)
        pthread_join(s->reader, NULL);
    if (s->input_fd >= 0) close(s->input_fd);
    pthread_cond_destroy(&s->can_read);
    pthread_cond_destroy(&s->can_write);
    pthread_cond_destroy(&s->reader_paused_cond);
    pthread_cond_destroy(&s->reader_resume_cond);
    pthread_mutex_destroy(&s->lock);
    free(s->ring.data);
    free(s);
}

ap2_commit_result_t ap2_session_start(struct ap2_session_s *s,
                                      uint64_t start_unix_ms,
                                      uint64_t *at_unix_ms)
{
    if (!s) return AP2_COMMIT_FAILED;
    pthread_mutex_lock(&s->lock);
    bool ended = s->state == AP2_SESSION_ENDED;
    pthread_mutex_unlock(&s->lock);
    if (ended) return AP2_COMMIT_FAILED;

    /* Stop the audio loop between chunks, do the transport work, then swap to
     * PLAYING. On the first start commit begins the session; after a FLUSH it
     * re-bases the frozen anchor. The transport corrects an infeasible
     * instant forward and reports the truth in *at_unix_ms. */
    s->ops.quiesce(s->ops.transport);
    ap2_commit_result_t result =
        s->ops.commit(s->ops.transport, start_unix_ms, at_unix_ms);
    if (result != AP2_COMMIT_OK) {
        s->ops.resume(s->ops.transport);
        LOG_ERROR("[SESSION] transport commit failed");
        return result;
    }
    pthread_mutex_lock(&s->lock);
    if (s->state == AP2_SESSION_ENDED) {
        pthread_mutex_unlock(&s->lock);
        s->ops.resume(s->ops.transport);
        return AP2_COMMIT_FAILED;
    }
    s->epoch++;
    s->state = AP2_SESSION_PLAYING;
    /* The caller is driving the session, so the orphan window re-opens from
     * here. It only bites after the input closed, where PLAYING alone no
     * longer holds the timeout off. */
    s->idle_since_ms = ap2_io_monotonic_ms();
    pthread_cond_broadcast(&s->can_read);
    pthread_cond_broadcast(&s->can_write);
    pthread_mutex_unlock(&s->lock);
    s->ops.resume(s->ops.transport);
    return AP2_COMMIT_OK;
}

bool ap2_session_flush(struct ap2_session_s *s)
{
    if (!s) return false;
    pthread_mutex_lock(&s->lock);
    bool ended = s->state == AP2_SESSION_ENDED;
    pthread_mutex_unlock(&s->lock);
    if (ended) return false;

    /* Stop sending, then discard the receiver's buffered audio in place. */
    s->ops.quiesce(s->ops.transport);
    if (!s->ops.flush(s->ops.transport)) {
        s->ops.resume(s->ops.transport);
        LOG_ERROR("[SESSION] transport flush failed");
        return false;
    }

    pthread_mutex_lock(&s->lock);
    /* Park the reader so we can drain the input fd without racing it, then
     * discard our own ring and drain the fd to EAGAIN. MA has already stopped
     * writing old bytes, so this removes exactly the pre-flush audio. */
    s->drain_request = true;
    pthread_cond_broadcast(&s->can_write);
    while (s->reader_started && !s->reader_paused && !s->abort)
        pthread_cond_wait(&s->reader_paused_cond, &s->lock);
    sring_reset(&s->ring);
    s->input_bytes += drain_input_fd(s->input_fd);
    /* A replacement still pending was about the audio that just went. */
    s->skip_count = 0;
    s->replaced_until = 0;
    /* Re-arm the one-shot audio signal for the next complete packet. */
    s->audio_seen = false;
    /* Release the reader onto the now-empty ring: it buffers the next track
     * while we send nothing until the next START (idle-primed). */
    s->drain_request = false;
    if (s->state != AP2_SESSION_ENDED) {
        s->state = AP2_SESSION_IDLE;
        s->idle_since_ms = ap2_io_monotonic_ms();
    }
    pthread_cond_broadcast(&s->reader_resume_cond);
    pthread_cond_broadcast(&s->can_read);
    pthread_mutex_unlock(&s->lock);

    /* Capture the warm-head instant while sends are still quiesced: the
     * splice keepalive may advance the head the moment the transport resumes,
     * and the ack must report the head this flush actually froze. */
    uint64_t head_unix_ms = s->ops.warm_head_unix_ms
        ? s->ops.warm_head_unix_ms(s->ops.transport) : 0;
    s->ops.resume(s->ops.transport);
    if (head_unix_ms)
        emit(s, "[STATUS] flushed head_unix_ms=%llu",
             (unsigned long long)head_unix_ms);
    else
        emit(s, "[STATUS] flushed");
    return true;
}

bool ap2_session_replace(struct ap2_session_s *s, uint64_t tail_bytes,
                         uint64_t written_bytes, uint64_t *late_bytes,
                         const char **error)
{
    const char *refused = "no live session";
    if (s) {
        pthread_mutex_lock(&s->lock);
        refused = replace_tail(s, tail_bytes, written_bytes, late_bytes);
        pthread_mutex_unlock(&s->lock);
    }
    if (refused && error) *error = refused;
    return !refused;
}

bool ap2_session_standby(struct ap2_session_s *s)
{
    if (!s) return false;
    pthread_mutex_lock(&s->lock);
    bool ended = s->state == AP2_SESSION_ENDED;
    pthread_mutex_unlock(&s->lock);
    if (ended) return false;

    s->ops.quiesce(s->ops.transport);
    s->ops.stop(s->ops.transport);
    pthread_mutex_lock(&s->lock);
    if (s->state != AP2_SESSION_ENDED) {
        s->state = AP2_SESSION_STANDBY;
        s->idle_since_ms = ap2_io_monotonic_ms();
    }
    pthread_cond_broadcast(&s->can_read);
    pthread_mutex_unlock(&s->lock);
    s->ops.resume(s->ops.transport);
    return true;
}

void ap2_session_end(struct ap2_session_s *s)
{
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    s->state = AP2_SESSION_ENDED;
    pthread_cond_broadcast(&s->can_read);
    pthread_cond_broadcast(&s->can_write);
    pthread_cond_broadcast(&s->reader_resume_cond);
    pthread_mutex_unlock(&s->lock);
}

int ap2_session_read(struct ap2_session_s *s, uint8_t *buf, int len,
                     int timeout_ms)
{
    if (!s || !buf || len <= 0) return -2;
    uint64_t deadline =
        ap2_io_monotonic_ms() + (timeout_ms > 0 ? (uint64_t)timeout_ms : 0);

    pthread_mutex_lock(&s->lock);
    for (;;) {
        if (s->state == AP2_SESSION_ENDED) {
            pthread_mutex_unlock(&s->lock);
            return -2;
        }
        if (s->state == AP2_SESSION_PLAYING) {
            if (s->ring.fill >= (size_t)len ||
                (s->ring.eof && s->ring.fill > 0)) {
                size_t n = sring_pop(&s->ring, buf, (size_t)len);
                pthread_cond_broadcast(&s->can_write);
                pthread_mutex_unlock(&s->lock);
                return (int)n;
            }
            if (s->ring.eof) {
                pthread_mutex_unlock(&s->lock);
                return -1;   /* input stream fully consumed */
            }
        }
        uint64_t now = ap2_io_monotonic_ms();
        if (now >= deadline) {
            pthread_mutex_unlock(&s->lock);
            return 0;
        }
        uint64_t wait_ms = deadline - now;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += (time_t)(wait_ms / 1000);
        ts.tv_nsec += (long)(wait_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&s->can_read, &s->lock, &ts);
    }
}

int ap2_session_discard(struct ap2_session_s *s, int len, int timeout_ms)
{
    if (!s || len <= 0) return -2;
    uint64_t deadline =
        ap2_io_monotonic_ms() + (timeout_ms > 0 ? (uint64_t)timeout_ms : 0);

    pthread_mutex_lock(&s->lock);
    for (;;) {
        if (s->state == AP2_SESSION_ENDED) {
            pthread_mutex_unlock(&s->lock);
            return -2;
        }
        if (s->state == AP2_SESSION_PLAYING) {
            if (s->ring.fill > 0) {
                size_t n = sring_drop(&s->ring, (size_t)len);
                pthread_cond_broadcast(&s->can_write);
                pthread_mutex_unlock(&s->lock);
                return (int)n;
            }
            if (s->ring.eof) {
                pthread_mutex_unlock(&s->lock);
                return -1;   /* input stream fully consumed */
            }
        }
        uint64_t now = ap2_io_monotonic_ms();
        if (now >= deadline) {
            pthread_mutex_unlock(&s->lock);
            return 0;
        }
        uint64_t wait_ms = deadline - now;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += (time_t)(wait_ms / 1000);
        ts.tv_nsec += (long)(wait_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&s->can_read, &s->lock, &ts);
    }
}

void ap2_session_set_standby_timeout(struct ap2_session_s *s, int timeout_ms)
{
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    s->standby_timeout_ms = timeout_ms > 0 ? timeout_ms : 0;
    pthread_mutex_unlock(&s->lock);
}

void ap2_session_poll(struct ap2_session_s *s)
{
    if (!s || s->idle_timeout_ms <= 0) return;
    pthread_mutex_lock(&s->lock);
    /* Idle is "nothing the caller commanded is still running": the pre-start
     * and post-flush waits, a standby park, and a stream whose input closed.
     * That last one still reads as PLAYING while the ring and the receiver's
     * queue drain (bounded, and far inside any sane timeout), which is why the
     * state alone cannot answer this. */
    bool idle = s->state == AP2_SESSION_IDLE ||
                s->state == AP2_SESSION_STANDBY ||
                (s->state == AP2_SESSION_PLAYING && s->ring.eof);
    /* A standby park the caller gave its own bound (a long pause) ends on
     * that bound while the input is still open; every other idle state, and
     * a park whose input closed (the caller is gone), keeps the orphan
     * safety net. */
    int limit_ms = s->state == AP2_SESSION_STANDBY && !s->ring.eof &&
                           s->standby_timeout_ms > 0
                       ? s->standby_timeout_ms
                       : s->idle_timeout_ms;
    if (idle && ap2_io_monotonic_ms() - s->idle_since_ms >=
                    (uint64_t)limit_ms) {
        s->state = AP2_SESSION_ENDED;
        emit(s, "[STATUS] idle_timeout");
        pthread_cond_broadcast(&s->can_read);
        pthread_cond_broadcast(&s->can_write);
        pthread_cond_broadcast(&s->reader_resume_cond);
    }
    pthread_mutex_unlock(&s->lock);
}

ap2_session_state_t ap2_session_state(struct ap2_session_s *s)
{
    if (!s) return AP2_SESSION_ENDED;
    pthread_mutex_lock(&s->lock);
    ap2_session_state_t st = s->state;
    pthread_mutex_unlock(&s->lock);
    return st;
}

uint64_t ap2_session_epoch(struct ap2_session_s *s)
{
    if (!s) return 0;
    pthread_mutex_lock(&s->lock);
    uint64_t e = s->epoch;
    pthread_mutex_unlock(&s->lock);
    return e;
}
