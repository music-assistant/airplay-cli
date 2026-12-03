#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ap2_io.h"
#include "ap2_session.h"
#include "cross_log.h"

static log_level test_log_level = lSILENCE;
log_level *loglevel = &test_log_level;

/* ap2_session.c is compiled with -Dpoll=ap2_session_test_poll; the single-stream
 * model no longer needs poll injection, so just delegate to the real poll. */
int ap2_session_test_poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
    return poll(fds, nfds, timeout);
}

typedef struct {
    atomic_int commits;
    atomic_int flushes;
    atomic_int quiesces;
    atomic_int resumes;
    atomic_int stops;
    atomic_int flushed_status;
    atomic_int flushed_head_status;
    atomic_int audio_status;
    atomic_int idle_timeouts;
    uint64_t last_start_unix_ms;
    bool flush_succeeds;
} test_state_t;

static test_state_t *status_state;

static void quiesce(void *transport)
{
    atomic_fetch_add(&((test_state_t *)transport)->quiesces, 1);
}

static bool flush(void *transport)
{
    test_state_t *state = transport;
    atomic_fetch_add(&state->flushes, 1);
    return state->flush_succeeds;
}

static ap2_commit_result_t commit(void *transport, uint64_t start_unix_ms,
                                  uint64_t *at_unix_ms)
{
    test_state_t *state = transport;
    state->last_start_unix_ms = start_unix_ms;
    if (at_unix_ms) *at_unix_ms = start_unix_ms;
    atomic_fetch_add(&state->commits, 1);
    return AP2_COMMIT_OK;
}

static void resume(void *transport)
{
    atomic_fetch_add(&((test_state_t *)transport)->resumes, 1);
}

static void stop(void *transport)
{
    atomic_fetch_add(&((test_state_t *)transport)->stops, 1);
}

static void status(const char *line)
{
    if (strcmp(line, "[STATUS] flushed") == 0)
        atomic_fetch_add(&status_state->flushed_status, 1);
    else if (strncmp(line, "[STATUS] flushed head_unix_ms=1785445251000", 43) == 0)
        atomic_fetch_add(&status_state->flushed_head_status, 1);
    else if (strncmp(line, "[STATUS] audio ", 15) == 0)
        atomic_fetch_add(&status_state->audio_status, 1);
    else if (strcmp(line, "[STATUS] idle_timeout") == 0)
        atomic_fetch_add(&status_state->idle_timeouts, 1);
}

static void state_init(test_state_t *state)
{
    memset(state, 0, sizeof(*state));
    atomic_init(&state->commits, 0);
    atomic_init(&state->flushes, 0);
    atomic_init(&state->quiesces, 0);
    atomic_init(&state->resumes, 0);
    atomic_init(&state->stops, 0);
    atomic_init(&state->flushed_status, 0);
    atomic_init(&state->flushed_head_status, 0);
    atomic_init(&state->audio_status, 0);
    atomic_init(&state->idle_timeouts, 0);
    state->flush_succeeds = true;
    status_state = state;
}

/* Create a pipe-backed session: the engine reads (a dup of) the pipe read end,
 * the test writes the audio into the returned write end. */
static struct ap2_session_s *create_session_with_format(
    test_state_t *state, unsigned frame_bytes, unsigned ready_bytes,
    int idle_timeout_ms, int *write_fd)
{
    state_init(state);
    ap2_session_ops_t ops = {
        .quiesce = quiesce,
        .flush = flush,
        .commit = commit,
        .resume = resume,
        .stop = stop,
        .status = status,
        .transport = state,
    };
    int input[2];
    assert(pipe(input) == 0);
    struct ap2_session_s *session =
        ap2_session_create(
            &ops, 1000, frame_bytes, ready_bytes, idle_timeout_ms, input[0]);
    assert(session);
    /* The engine owns its own dup of the read end. */
    assert(close(input[0]) == 0);
    *write_fd = input[1];
    return session;
}

static struct ap2_session_s *create_session_with_ready(
    test_state_t *state, unsigned ready_bytes, int idle_timeout_ms,
    int *write_fd)
{
    return create_session_with_format(state, 1, ready_bytes, idle_timeout_ms,
                                      write_fd);
}

static struct ap2_session_s *create_session(test_state_t *state,
                                             int idle_timeout_ms, int *write_fd)
{
    return create_session_with_ready(state, 1, idle_timeout_ms, write_fd);
}

static void feed(int write_fd, const uint8_t *data, size_t size)
{
    assert(write(write_fd, data, size) == (ssize_t)size);
}

static void read_exact(struct ap2_session_s *session, const uint8_t *expected,
                       size_t size)
{
    uint8_t got[256];
    assert(size <= sizeof(got));
    size_t off = 0;
    uint64_t deadline = ap2_io_monotonic_ms() + 2000;
    while (off < size && ap2_io_monotonic_ms() < deadline) {
        int n = ap2_session_read(session, got + off, (int)(size - off), 200);
        assert(n >= 0);   /* -1 (input EOF) / -2 (ended) must not happen here */
        off += (size_t)n;
    }
    assert(off == size);
    assert(memcmp(got, expected, size) == 0);
}

/* The reader thread emits [STATUS] audio asynchronously; poll for the count. */
static bool wait_for_count(atomic_int *counter, int want, int timeout_ms)
{
    uint64_t deadline = ap2_io_monotonic_ms() + (uint64_t)timeout_ms;
    while (ap2_io_monotonic_ms() < deadline) {
        if (atomic_load(counter) >= want) return true;
        usleep(5000);
    }
    return atomic_load(counter) >= want;
}

/* Block until the reader thread has seen the input close: a read reporting the
 * stream fully consumed is the observable proof, and the orphan window is
 * stamped from that same moment. */
static bool wait_for_input_eof(struct ap2_session_s *session)
{
    uint64_t deadline = ap2_io_monotonic_ms() + 2000;
    uint8_t byte;
    while (ap2_io_monotonic_ms() < deadline)
        if (ap2_session_read(session, &byte, 1, 100) == -1) return true;
    return false;
}

/* Poll the session until it ended; false when it outlives timeout_ms. */
static bool poll_until_ended(struct ap2_session_s *session, int timeout_ms)
{
    uint64_t deadline = ap2_io_monotonic_ms() + (uint64_t)timeout_ms;
    while (ap2_io_monotonic_ms() < deadline) {
        ap2_session_poll(session);
        if (ap2_session_state(session) == AP2_SESSION_ENDED) return true;
        usleep(5000);
    }
    return false;
}

static void test_start_streams_the_input(void)
{
    static const uint8_t audio[] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60};
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_session(&state, 0, &write_fd);

    /* Before START the engine is idle and sends nothing. */
    assert(ap2_session_state(session) == AP2_SESSION_IDLE);
    assert(ap2_session_epoch(session) == 0);
    feed(write_fd, audio, sizeof(audio));

    const uint64_t audible = 1770000000123ULL;
    assert(ap2_session_start(session, audible, NULL) == AP2_COMMIT_OK);
    assert(ap2_session_state(session) == AP2_SESSION_PLAYING);
    assert(ap2_session_epoch(session) == 1);
    assert(atomic_load(&state.commits) == 1);
    assert(atomic_load(&state.quiesces) == 1);
    assert(atomic_load(&state.resumes) == 1);
    assert(state.last_start_unix_ms == audible);

    read_exact(session, audio, sizeof(audio));

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

static void test_ready_and_reads_wait_for_a_complete_packet(void)
{
    static const uint8_t first[] = {0x10, 0x20, 0x30, 0x40};
    static const uint8_t second[] = {0x50, 0x60, 0x70, 0x80};
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session =
        create_session_with_ready(&state, sizeof(first), 0, &write_fd);

    feed(write_fd, first, sizeof(first) - 1);
    usleep(50000);
    assert(atomic_load(&state.audio_status) == 0);
    feed(write_fd, first + sizeof(first) - 1, 1);
    assert(wait_for_count(&state.audio_status, 1, 1000));

    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    read_exact(session, first, sizeof(first));

    feed(write_fd, second, sizeof(second) - 1);
    uint8_t got[sizeof(second)];
    assert(ap2_session_read(session, got, sizeof(got), 50) == 0);
    feed(write_fd, second + sizeof(second) - 1, 1);
    read_exact(session, second, sizeof(second));

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

static void test_short_read_is_released_at_eof(void)
{
    static const uint8_t audio[] = {0x10, 0x20, 0x30};
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session =
        create_session_with_ready(&state, sizeof(audio) + 1, 0, &write_fd);

    feed(write_fd, audio, sizeof(audio));
    assert(close(write_fd) == 0);
    assert(wait_for_count(&state.audio_status, 1, 1000));
    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);

    uint8_t got[sizeof(audio) + 1];
    assert(ap2_session_read(session, got, sizeof(got), 1000) ==
           (int)sizeof(audio));
    assert(memcmp(got, audio, sizeof(audio)) == 0);
    assert(ap2_session_read(session, got, sizeof(got), 50) == -1);

    ap2_session_destroy(session);
    status_state = NULL;
}

/* Discard pays down a corrected join's content cut: whole reads vanish, the
 * byte after the cut is the first one delivered, a debt bigger than the queue
 * is paid in instalments, and the input running out inside the cut ends it. */
static void test_discard_drops_queued_input(void)
{
    static const uint8_t audio[] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60};
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_session(&state, 0, &write_fd);

    feed(write_fd, audio, sizeof(audio));
    assert(wait_for_count(&state.audio_status, 1, 1000));
    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);

    /* A debt covering less than the queue stops on its boundary: the next read
     * starts at the byte the cut ended on, nothing in between is delivered. */
    assert(ap2_session_discard(session, 2, 1000) == 2);
    read_exact(session, audio + 2, sizeof(audio) - 2);

    /* A debt covering the whole queue takes it whole, leaving nothing to read. */
    feed(write_fd, audio, sizeof(audio));
    uint8_t got[sizeof(audio)];
    int taken = 0;
    uint64_t deadline = ap2_io_monotonic_ms() + 2000;
    while (taken < (int)sizeof(audio) && ap2_io_monotonic_ms() < deadline) {
        int n = ap2_session_discard(session, (int)sizeof(audio) - taken, 200);
        assert(n >= 0);
        taken += n;
    }
    assert(taken == (int)sizeof(audio));
    assert(ap2_session_read(session, got, sizeof(got), 50) == 0);

    /* A debt outliving the queue takes what is there and carries the rest:
     * the instalment is short, and the bytes fed afterwards pay the balance. */
    feed(write_fd, audio, 2);
    usleep(50000);
    assert(ap2_session_discard(session, 4, 1000) == 2);
    feed(write_fd, audio + 2, 2);
    usleep(50000);
    assert(ap2_session_discard(session, 2, 1000) == 2);
    assert(ap2_session_discard(session, 4, 50) == 0);   /* nothing queued */

    /* The input ending inside a debt ends the cut short. */
    assert(close(write_fd) == 0);
    assert(ap2_session_discard(session, 4, 1000) == -1);

    /* An ended session is reported apart from a consumed input. */
    ap2_session_end(session);
    assert(ap2_session_discard(session, 4, 50) == -2);

    ap2_session_destroy(session);
    status_state = NULL;
}

/* The headline test: FLUSH drains the ring AND any undelivered stdin bytes and
 * acks with [STATUS] flushed; the next START re-anchors and resumes cleanly from
 * only the post-flush audio. */
static void test_flush_drains_and_reanchors(void)
{
    static const uint8_t old_audio[] = {0xA0, 0xA1, 0xA2, 0xA3};
    static const uint8_t stale_audio[] = {0xB0, 0xB1, 0xB2, 0xB3, 0xB4, 0xB5};
    static const uint8_t new_audio[] = {0xC0, 0xC1, 0xC2, 0xC3, 0xC4};
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_session(&state, 0, &write_fd);

    feed(write_fd, old_audio, sizeof(old_audio));
    /* The one-shot audio signal announces the feed is flowing (pre-START). */
    assert(wait_for_count(&state.audio_status, 1, 1000));
    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    read_exact(session, old_audio, sizeof(old_audio));
    assert(atomic_load(&state.audio_status) == 1);

    /* Bytes fed but never delivered before FLUSH: they sit in the ring and/or
     * the input pipe and must be discarded by the drain. */
    feed(write_fd, stale_audio, sizeof(stale_audio));

    uint64_t flush_started = ap2_io_monotonic_ms();
    assert(ap2_session_flush(session));
    assert(ap2_io_monotonic_ms() - flush_started < 1000);
    assert(atomic_load(&state.flushes) == 1);
    assert(atomic_load(&state.flushed_status) == 1);
    assert(ap2_session_state(session) == AP2_SESSION_IDLE);
    assert(ap2_session_epoch(session) == 1);   /* FLUSH does not bump the epoch */

    /* The post-flush track: START must re-anchor and deliver ONLY this audio,
     * proving the stale bytes were drained from both the ring and the input.
     * FLUSH re-armed the one-shot audio signal, so the new track's first bytes
     * announce themselves again. */
    feed(write_fd, new_audio, sizeof(new_audio));
    assert(wait_for_count(&state.audio_status, 2, 1000));
    assert(ap2_session_start(session, 1700000005000ULL, NULL) == AP2_COMMIT_OK);
    assert(atomic_load(&state.commits) == 2);
    assert(ap2_session_epoch(session) == 2);
    assert(ap2_session_state(session) == AP2_SESSION_PLAYING);
    read_exact(session, new_audio, sizeof(new_audio));

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

static void test_flush_while_idle_before_start(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_session(&state, 0, &write_fd);

    /* A FLUSH before the first START is valid: no commit yet, still idle. */
    assert(ap2_session_flush(session));
    assert(atomic_load(&state.flushes) == 1);
    assert(atomic_load(&state.flushed_status) == 1);
    assert(atomic_load(&state.commits) == 0);
    assert(ap2_session_state(session) == AP2_SESSION_IDLE);

    static const uint8_t audio[] = {0x01, 0x02, 0x03, 0x04};
    feed(write_fd, audio, sizeof(audio));
    assert(ap2_session_start(session, 0, NULL) == AP2_COMMIT_OK);
    read_exact(session, audio, sizeof(audio));

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

static void test_failed_flush_preserves_pending_audio(void)
{
    static const uint8_t audio[] = {0x10, 0x20, 0x30, 0x40};
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_session(&state, 0, &write_fd);

    feed(write_fd, audio, sizeof(audio));
    assert(wait_for_count(&state.audio_status, 1, 1000));
    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    state.flush_succeeds = false;

    assert(!ap2_session_flush(session));
    assert(atomic_load(&state.flushes) == 1);
    assert(atomic_load(&state.flushed_status) == 0);
    assert(atomic_load(&state.quiesces) == 2);
    assert(atomic_load(&state.resumes) == 2);
    assert(ap2_session_state(session) == AP2_SESSION_PLAYING);
    read_exact(session, audio, sizeof(audio));

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

static void test_standby_then_resume(void)
{
    static const uint8_t audio[] = {0x20, 0x21, 0x22, 0x23};
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_session(&state, 0, &write_fd);

    feed(write_fd, audio, sizeof(audio));
    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    read_exact(session, audio, sizeof(audio));

    assert(ap2_session_standby(session));
    assert(atomic_load(&state.stops) == 1);
    assert(ap2_session_state(session) == AP2_SESSION_STANDBY);

    static const uint8_t more[] = {0x30, 0x31, 0x32};
    feed(write_fd, more, sizeof(more));
    assert(ap2_session_start(session, 1700000005000ULL, NULL) == AP2_COMMIT_OK);
    assert(atomic_load(&state.commits) == 2);
    assert(ap2_session_state(session) == AP2_SESSION_PLAYING);
    read_exact(session, more, sizeof(more));

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

/* The refusal behind [STATUS] error code=standby_failed. An ended session (and
 * a session that is gone entirely) must answer false rather than report a park
 * that never happened, and must not reach the transport on the way. */
static void test_standby_is_refused_on_an_ended_session(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_session(&state, 0, &write_fd);

    assert(ap2_session_standby(session));
    assert(atomic_load(&state.stops) == 1);

    ap2_session_end(session);
    assert(ap2_session_state(session) == AP2_SESSION_ENDED);
    assert(!ap2_session_standby(session));
    assert(atomic_load(&state.stops) == 1);
    assert(!ap2_session_standby(NULL));

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

/* STANDBY_TIMEOUT_MS: a park the caller bounded outlives the idle timeout and
 * ends on its own bound with the same [STATUS] idle_timeout; 0 restores the
 * idle timeout; the bound does not stretch the pre-start idle wait. */
static void test_standby_timeout_bounds_the_park(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_session(&state, 20, &write_fd);

    ap2_session_set_standby_timeout(session, 1000);
    assert(ap2_session_standby(session));
    usleep(80000);                       /* well past the 20 ms idle bound */
    ap2_session_poll(session);
    assert(ap2_session_state(session) == AP2_SESSION_STANDBY);
    assert(atomic_load(&state.idle_timeouts) == 0);
    assert(poll_until_ended(session, 3000));
    assert(atomic_load(&state.idle_timeouts) == 1);
    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);

    /* Cleared again: the park ends on the idle timeout, as before. */
    session = create_session(&state, 20, &write_fd);
    ap2_session_set_standby_timeout(session, 300);
    ap2_session_set_standby_timeout(session, 0);
    assert(ap2_session_standby(session));
    usleep(60000);
    ap2_session_poll(session);
    assert(ap2_session_state(session) == AP2_SESSION_ENDED);
    assert(atomic_load(&state.idle_timeouts) == 1);
    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);

    /* Not parked: a session that never got a START still ends on the idle
     * timeout, whatever the standby bound says. */
    session = create_session(&state, 20, &write_fd);
    ap2_session_set_standby_timeout(session, 300);
    usleep(60000);
    ap2_session_poll(session);
    assert(ap2_session_state(session) == AP2_SESSION_ENDED);
    assert(atomic_load(&state.idle_timeouts) == 1);
    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);

    /* Parked, then the input closes (the caller went away): the idle timeout
     * applies again, so a long bound never keeps an orphan alive. */
    session = create_session(&state, 20, &write_fd);
    ap2_session_set_standby_timeout(session, 5000);
    assert(ap2_session_standby(session));
    assert(close(write_fd) == 0);
    /* The reader sees EOF, then 20 ms idle: far sooner than the bound. */
    assert(poll_until_ended(session, 2000));
    assert(atomic_load(&state.idle_timeouts) == 1);
    ap2_session_destroy(session);
    status_state = NULL;
}

static void test_idle_timeout_ends_session(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_session(&state, 20, &write_fd);

    usleep(60000);
    ap2_session_poll(session);
    assert(ap2_session_state(session) == AP2_SESSION_ENDED);
    assert(atomic_load(&state.idle_timeouts) == 1);
    /* A read on an ended session reports -2. */
    uint8_t byte;
    assert(ap2_session_read(session, &byte, 1, 50) == -2);

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

/* A session played to EOF and then abandoned is the orphan the net exists for:
 * it stays PLAYING (nothing moves it out), so the timeout has to arm on the
 * closed input instead. A stream still being fed must not be touched. */
static void test_idle_timeout_ends_an_abandoned_post_eof_session(void)
{
    static const uint8_t audio[] = {0x50, 0x51, 0x52, 0x53};
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_session(&state, 20, &write_fd);

    feed(write_fd, audio, sizeof(audio));
    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    read_exact(session, audio, sizeof(audio));

    /* Playing with the writer still open: the caller is feeding us, so a quiet
     * stretch (a pause, a slow producer) is not an orphan. */
    usleep(60000);
    ap2_session_poll(session);
    assert(ap2_session_state(session) == AP2_SESSION_PLAYING);
    assert(atomic_load(&state.idle_timeouts) == 0);

    assert(close(write_fd) == 0);
    assert(wait_for_input_eof(session));
    usleep(60000);
    ap2_session_poll(session);
    assert(ap2_session_state(session) == AP2_SESSION_ENDED);
    assert(atomic_load(&state.idle_timeouts) == 1);

    ap2_session_destroy(session);
    status_state = NULL;
}

/* A caller commanding a fresh START after the input closed is driving the
 * session again, so the window re-opens from that START rather than expiring
 * on the stamp the EOF left behind. */
static void test_start_after_eof_reopens_the_idle_window(void)
{
    static const uint8_t audio[] = {0x60, 0x61};
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_session(&state, 20, &write_fd);

    feed(write_fd, audio, sizeof(audio));
    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    read_exact(session, audio, sizeof(audio));
    assert(close(write_fd) == 0);
    assert(wait_for_input_eof(session));

    /* Well past the window the EOF opened, but the START pre-empts it. */
    usleep(60000);
    assert(ap2_session_start(session, 1700000005000ULL, NULL) == AP2_COMMIT_OK);
    ap2_session_poll(session);
    assert(ap2_session_state(session) == AP2_SESSION_PLAYING);
    assert(atomic_load(&state.idle_timeouts) == 0);

    /* Abandoned again: the re-opened window expires like any other. */
    usleep(60000);
    ap2_session_poll(session);
    assert(ap2_session_state(session) == AP2_SESSION_ENDED);
    assert(atomic_load(&state.idle_timeouts) == 1);

    ap2_session_destroy(session);
    status_state = NULL;
}

/* The input pipe's writer stays open (as MA holds the CLI stdin open), so the
 * reader never sees EOF; destroy must still tear it down promptly. */
static void test_destroy_is_prompt_with_open_writer(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_session(&state, 0, &write_fd);

    static const uint8_t audio[] = {0x40, 0x41};
    feed(write_fd, audio, sizeof(audio));
    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    read_exact(session, audio, sizeof(audio));

    uint64_t started = ap2_io_monotonic_ms();
    ap2_session_destroy(session);
    assert(ap2_io_monotonic_ms() - started < 1000);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

/* ---- REPLACE: frames that carry their own place in the stream ---- */

#define FRAME 4u   /* one little-endian word: version << 24 | timeline position */

static void put_frame(uint8_t *out, unsigned version, uint32_t position)
{
    uint32_t word = (uint32_t)version << 24 | position;
    for (unsigned i = 0; i < FRAME; i++) out[i] = (uint8_t)(word >> (8 * i));
}

/* Write `count` frames of one version, the first at timeline `position`. */
static void feed_frames(int write_fd, unsigned version, uint32_t position,
                        uint32_t count)
{
    uint8_t frame[FRAME];
    for (uint32_t i = 0; i < count; i++) {
        put_frame(frame, version, position + i);
        feed(write_fd, frame, FRAME);
    }
}

/* The next `count` frames out of the session are that version, from `position`. */
static void expect_frames(struct ap2_session_s *session, unsigned version,
                          uint32_t position, uint32_t count)
{
    uint8_t frame[FRAME];
    for (uint32_t i = 0; i < count; i++) {
        put_frame(frame, version, position + i);
        read_exact(session, frame, FRAME);
    }
}

static struct ap2_session_s *create_frame_session(test_state_t *state,
                                                  int *write_fd)
{
    return create_session_with_format(state, FRAME, FRAME, 0, write_fd);
}

static void expect_nothing_queued(struct ap2_session_s *session)
{
    uint8_t frame[FRAME];
    assert(ap2_session_read(session, frame, FRAME, 50) == 0);
}

/* The audio from the cut on is replaced by what is written next, with every
 * frame before it kept: before the first START, and while the stream plays. */
static void test_replace_takes_back_the_queued_tail(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_frame_session(&state, &write_fd);
    uint64_t late = 99;

    feed_frames(write_fd, 0, 0, 10);
    usleep(50000);
    assert(ap2_session_replace(session, 4 * FRAME, 10 * FRAME, &late, NULL));
    assert(late == 0);
    feed_frames(write_fd, 1, 6, 6);

    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    expect_frames(session, 0, 0, 6);
    expect_frames(session, 1, 6, 2);

    /* 12 frames written for the timeline, 16 to the input; 4 still queued. */
    usleep(50000);
    assert(ap2_session_replace(session, 2 * FRAME, 16 * FRAME, &late, NULL));
    assert(late == 0);
    feed_frames(write_fd, 2, 10, 3);
    expect_frames(session, 1, 8, 2);
    expect_frames(session, 2, 10, 3);
    expect_nothing_queued(session);

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

/* The command can overtake the audio it is about: what was written before it
 * and is still on its way in is cut as it arrives, also when the cut lies in
 * audio that has not arrived yet. */
static void test_replace_covers_audio_still_on_its_way_in(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_frame_session(&state, &write_fd);
    uint64_t late = 99;

    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    feed_frames(write_fd, 0, 0, 4);
    usleep(50000);
    /* 10 frames written, 4 of them arrived; the cut at frame 2 is queued. */
    assert(ap2_session_replace(session, 8 * FRAME, 10 * FRAME, &late, NULL));
    assert(late == 0);
    feed_frames(write_fd, 0, 4, 6);
    feed_frames(write_fd, 1, 2, 10);
    expect_frames(session, 0, 0, 2);
    expect_frames(session, 1, 2, 10);

    /* 20 more written, none arrived; the cut at frame 27 has not arrived. */
    assert(ap2_session_replace(session, 5 * FRAME, 40 * FRAME, &late, NULL));
    assert(late == 0);
    feed_frames(write_fd, 1, 12, 20);
    feed_frames(write_fd, 2, 27, 3);
    expect_frames(session, 1, 12, 15);
    expect_frames(session, 2, 27, 3);
    expect_nothing_queued(session);

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

/* The audio can overtake the command: what was written after it and is queued
 * already stays, and the tail is cut out in front of it. */
static void test_replace_cuts_in_front_of_newer_audio(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_frame_session(&state, &write_fd);
    uint64_t late = 99;

    feed_frames(write_fd, 0, 0, 10);
    feed_frames(write_fd, 1, 6, 5);
    usleep(50000);
    assert(ap2_session_replace(session, 4 * FRAME, 10 * FRAME, &late, NULL));
    assert(late == 0);

    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    expect_frames(session, 0, 0, 6);
    expect_frames(session, 1, 6, 5);
    expect_nothing_queued(session);

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

/* A cut inside audio that was read for sending already starts at the first
 * frame that was not: the late part is reported, and as much is discarded
 * from the head of the audio that follows, wherever that audio is. */
static void test_replace_inside_sent_audio_starts_late(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_frame_session(&state, &write_fd);
    uint64_t late = 0;

    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    feed_frames(write_fd, 0, 0, 10);
    expect_frames(session, 0, 0, 8);
    /* Cut at frame 4, with frames 0-7 gone: only 8 and 9 can be taken back. */
    assert(ap2_session_replace(session, 6 * FRAME, 10 * FRAME, &late, NULL));
    assert(late == 4 * FRAME);
    feed_frames(write_fd, 1, 4, 3);
    usleep(50000);

    /* 3 frames of the replacement were written, all of them part of what is
     * discarded; the next cut, at frame 5, is as late as the first one. */
    assert(ap2_session_replace(session, 2 * FRAME, 13 * FRAME, &late, NULL));
    assert(late == 3 * FRAME);
    feed_frames(write_fd, 2, 5, 6);
    expect_frames(session, 2, 8, 3);

    /* The late part of a cut is taken from newer audio that is queued too. */
    feed_frames(write_fd, 2, 11, 4);
    feed_frames(write_fd, 3, 9, 8);
    expect_frames(session, 2, 11, 2);
    usleep(50000);
    assert(ap2_session_replace(session, 6 * FRAME, 23 * FRAME, &late, NULL));
    assert(late == 4 * FRAME);
    expect_frames(session, 3, 13, 4);
    expect_nothing_queued(session);

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

/* A command can be handled after the audio written behind it arrived, with
 * the head of that audio discarded for an earlier, late cut. Only the rest of
 * it is expected in the queue, and the cut is made in front of it. */
static void test_replace_behind_audio_a_late_one_discarded(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_frame_session(&state, &write_fd);
    uint64_t late = 0;

    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    feed_frames(write_fd, 0, 0, 10);
    expect_frames(session, 0, 0, 8);
    /* Cut at frame 4, with frames 0-7 gone: the next 4 frames written go. */
    assert(ap2_session_replace(session, 6 * FRAME, 10 * FRAME, &late, NULL));
    assert(late == 4 * FRAME);
    feed_frames(write_fd, 1, 4, 3);

    /* The cut at frame 5 is sent with 13 frames written, and handled after
     * the 10 frames behind it arrived. The first of those was discarded for
     * the cut before, and frames 6 and 7 come out of the queue. */
    feed_frames(write_fd, 2, 5, 10);
    usleep(50000);
    assert(ap2_session_replace(session, 2 * FRAME, 13 * FRAME, &late, NULL));
    assert(late == 3 * FRAME);
    expect_frames(session, 2, 8, 7);
    expect_nothing_queued(session);

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

/* A replacement that cannot be made leaves the stream as it was. */
static void test_replace_refused_changes_nothing(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_frame_session(&state, &write_fd);
    uint64_t late = 99;
    const char *error = NULL;

    feed_frames(write_fd, 0, 0, 10);
    usleep(50000);
    /* No tail, a tail longer than what was written, counts off the frames. */
    assert(!ap2_session_replace(session, 0, 10 * FRAME, &late, &error));
    assert(!ap2_session_replace(session, 11 * FRAME, 10 * FRAME, &late, &error));
    assert(!ap2_session_replace(session, FRAME + 1, 10 * FRAME, &late, &error));
    assert(!ap2_session_replace(session, FRAME, 10 * FRAME + 2, &late, &error));
    assert(strstr(error, "whole frames"));
    /* More on its way in than a pipe and a write buffer can hold. */
    assert(!ap2_session_replace(session, FRAME, 1u << 24, &late, &error));
    assert(strstr(error, "on its way in"));

    /* Each pending replacement whose cut has not arrived needs a slot. */
    for (unsigned i = 1; i <= 4; i++)
        assert(ap2_session_replace(session, FRAME, (10 + i * 10) * FRAME, &late,
                                   NULL));
    assert(!ap2_session_replace(session, FRAME, 60 * FRAME, &late, &error));
    assert(strstr(error, "pending"));
    assert(late == 0);
    /* An earlier cut swallows the pending ones and frees their slots: 56
     * frames are written for the timeline, and the cut is at frame 10. */
    assert(ap2_session_replace(session, 46 * FRAME, 60 * FRAME, &late, NULL));
    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    feed_frames(write_fd, 0, 10, 50);
    feed_frames(write_fd, 1, 10, 4);
    expect_frames(session, 0, 0, 10);
    expect_frames(session, 1, 10, 2);

    /* The command arrives after audio written behind it was read for sending:
     * 60 frames were written when it was sent, and two of the next four are
     * gone. */
    usleep(50000);
    assert(!ap2_session_replace(session, 60 * FRAME, 60 * FRAME, &late, &error));
    assert(strstr(error, "sent already"));
    expect_frames(session, 1, 12, 2);

    /* Nothing can follow a closed input. */
    feed_frames(write_fd, 1, 14, 2);
    assert(close(write_fd) == 0);
    usleep(100000);
    assert(!ap2_session_replace(session, FRAME, 66 * FRAME, &late, &error));
    assert(strstr(error, "closed"));
    expect_frames(session, 1, 14, 2);

    ap2_session_end(session);
    assert(!ap2_session_replace(session, FRAME, 66 * FRAME, &late, &error));
    assert(strstr(error, "no live session"));
    assert(!ap2_session_replace(NULL, FRAME, 66 * FRAME, &late, &error));

    ap2_session_destroy(session);
    status_state = NULL;
}

/* A flush drops a replacement that was still pending, and the input count
 * runs on across it; a parked stream can have its queue replaced too. */
static void test_replace_around_flush_and_standby(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_frame_session(&state, &write_fd);
    uint64_t late = 99;

    feed_frames(write_fd, 0, 0, 10);
    /* Pending: the cut lies in audio that will never arrive. */
    assert(ap2_session_replace(session, 4 * FRAME, 30 * FRAME, &late, NULL));
    assert(ap2_session_flush(session));

    /* Counted from the start of the process: 10 flushed, 10 new. */
    feed_frames(write_fd, 1, 0, 10);
    usleep(50000);
    assert(ap2_session_replace(session, 2 * FRAME, 20 * FRAME, &late, NULL));
    assert(late == 0);
    feed_frames(write_fd, 2, 8, 4);
    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    expect_frames(session, 1, 0, 6);

    assert(ap2_session_standby(session));
    usleep(50000);
    assert(ap2_session_replace(session, 4 * FRAME, 24 * FRAME, &late, NULL));
    assert(late == 0);
    feed_frames(write_fd, 3, 8, 2);
    assert(ap2_session_start(session, 1700000001000ULL, NULL) == AP2_COMMIT_OK);
    expect_frames(session, 1, 6, 2);
    expect_frames(session, 3, 8, 2);
    expect_nothing_queued(session);

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

/* Write version 0 until the ring is full and the pipe behind it too, as a
 * writer with more audio than the ring holds does. Returns the frames written. */
static uint32_t fill_ring_and_pipe(int write_fd)
{
    enum { CHUNK = 4096 };   /* frames per write */
    static uint8_t chunk[CHUNK * FRAME];
    int flags = fcntl(write_fd, F_GETFL);
    assert(fcntl(write_fd, F_SETFL, flags | O_NONBLOCK) == 0);
    uint32_t written = 0;
    for (int quiet = 0; quiet < 10;) {
        for (uint32_t i = 0; i < CHUNK; i++)
            put_frame(chunk + i * FRAME, 0, written + i);
        ssize_t n = write(write_fd, chunk, sizeof(chunk));
        if (n <= 0) {
            quiet++;
            usleep(10000);
            continue;
        }
        /* Keep the count on a frame: finish a frame the pipe cut short. */
        while (n % FRAME) {
            ssize_t more = write(write_fd, chunk + n, FRAME - (size_t)n % FRAME);
            if (more > 0) n += more;
            else usleep(1000);
        }
        written += (uint32_t)n / FRAME;
        quiet = 0;
    }
    assert(written > (1u << 20) / FRAME);   /* the ring is full, more waits */
    assert(fcntl(write_fd, F_SETFL, flags) == 0);
    return written;
}

/* A replacement with the ring full finds its tail partly queued and partly on
 * its way in, and the ring takes the audio that follows once the tail is gone. */
static void test_replace_with_a_full_ring(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_frame_session(&state, &write_fd);
    uint64_t late = 99;

    uint32_t written = fill_ring_and_pipe(write_fd);
    /* Cut 1000 frames into the ring: everything behind it goes. */
    uint32_t cut = 1000;
    assert(ap2_session_replace(session, (uint64_t)(written - cut) * FRAME,
                               (uint64_t)written * FRAME, &late, NULL));
    assert(late == 0);
    feed_frames(write_fd, 1, cut, 500);
    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    expect_frames(session, 0, 0, cut);
    expect_frames(session, 1, cut, 500);
    expect_nothing_queued(session);

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

/* A flush with the ring full discards what the reader could not queue as
 * well, and that still counts as input: the replacement after it takes back
 * exactly its tail. */
static void test_replace_after_a_flush_of_a_full_ring(void)
{
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_frame_session(&state, &write_fd);
    uint64_t late = 99;

    uint32_t written = fill_ring_and_pipe(write_fd);
    assert(ap2_session_flush(session));
    feed_frames(write_fd, 1, 0, 10);
    usleep(50000);
    assert(ap2_session_replace(session, 2 * FRAME,
                               (uint64_t)(written + 10) * FRAME, &late, NULL));
    assert(late == 0);
    feed_frames(write_fd, 2, 8, 4);
    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    expect_frames(session, 1, 0, 8);
    expect_frames(session, 2, 8, 4);
    expect_nothing_queued(session);

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

#define RING_FRAMES ((1u << 20) / FRAME)   /* what the ring of a session holds */

/* Run `count` frames of version 0 through the session, from timeline 0 on,
 * which leaves the ring's read and write positions that far into it. */
static void pass_frames(struct ap2_session_s *session, int write_fd,
                        uint32_t count)
{
    enum { CHUNK = 64 };   /* frames per read, the most read_exact() takes */
    uint8_t *frames = malloc((size_t)count * FRAME);
    assert(frames);
    for (uint32_t i = 0; i < count; i++) put_frame(frames + i * FRAME, 0, i);
    feed(write_fd, frames, (size_t)count * FRAME);
    for (uint32_t done = 0; done < count; done += CHUNK) {
        uint32_t n = count - done < CHUNK ? count - done : CHUNK;
        read_exact(session, frames + done * FRAME, n * FRAME);
    }
    free(frames);
}

/* A queue of frames that stay, frames that are cut and frames written behind
 * the command. */
enum { KEPT = 2, CUT = 2, NEWER = 4 };

/* Cut that queue with the end of the ring's memory `end` frames into it. */
static void replace_with_the_ring_end_in_the_queue(uint32_t end)
{
    enum { MORE = 3 };   /* written after the cut was made */
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_frame_session(&state, &write_fd);
    uint64_t late = 99;

    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    uint32_t first = RING_FRAMES - end;
    pass_frames(session, write_fd, first);

    feed_frames(write_fd, 0, first, KEPT + CUT);
    feed_frames(write_fd, 1, first + KEPT, NEWER);
    usleep(50000);
    assert(ap2_session_replace(session, CUT * FRAME,
                               (uint64_t)(first + KEPT + CUT) * FRAME, &late,
                               NULL));
    assert(late == 0);
    feed_frames(write_fd, 1, first + KEPT + NEWER, MORE);
    expect_frames(session, 0, first, KEPT);
    expect_frames(session, 1, first + KEPT, NEWER + MORE);
    expect_nothing_queued(session);

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

/* The queue runs across the end of the ring's memory: the audio behind the
 * cut moves up to the audio in front of it, whether that end lies in the cut
 * or in the audio behind it. */
static void test_replace_across_the_end_of_the_ring(void)
{
    for (uint32_t end = KEPT + 1; end <= KEPT + CUT + NEWER; end++)
        replace_with_the_ring_end_in_the_queue(end);
}

/* Random writes, partial deliveries, reads and replacements against the one
 * rule that matters: every frame that comes out is on its own timeline
 * position, in the newest version written for it by a replacement that was
 * made before the frame was read. Commands reach the session after a random
 * delay, but before audio written behind them is read, as the contract asks. */
static uint32_t random_state;

static uint32_t random_below(uint32_t limit)
{
    random_state = random_state * 1664525u + 1013904223u;
    return (random_state >> 8) % limit;
}

typedef struct {
    uint64_t tail_bytes, written_bytes;
} sent_replace_t;

/* What the caller wrote that has not reached the pipe yet. */
typedef struct {
    uint8_t data[1 << 18];
    size_t len;
} outbox_t;

static void deliver(outbox_t *outbox, int write_fd, size_t want)
{
    if (want > outbox->len) want = outbox->len;
    ssize_t n = want ? write(write_fd, outbox->data, want) : 0;
    if (n <= 0) return;
    memmove(outbox->data, outbox->data + n, outbox->len - (size_t)n);
    outbox->len -= (size_t)n;
}

/* Make a replacement that was sent earlier. One that finds every slot taken
 * goes through once the audio the pending ones wait for has arrived. */
static void make_replacement(struct ap2_session_s *session,
                             const sent_replace_t *command, outbox_t *outbox,
                             int write_fd)
{
    uint64_t late = 0;
    const char *error = NULL;
    uint64_t deadline = ap2_io_monotonic_ms() + 2000;
    while (!ap2_session_replace(session, command->tail_bytes,
                                command->written_bytes, &late, &error)) {
        assert(strstr(error, "pending"));
        assert(ap2_io_monotonic_ms() < deadline);
        deliver(outbox, write_fd, outbox->len);
        usleep(1000);
    }
}

/* What came out of the session so far, and the replacements made by then. */
typedef struct {
    uint32_t frames;
    unsigned version;
    unsigned made_commands;
    uint32_t cuts[256];   /* cut position of each version */
} readout_t;

/* Read one frame and hold it against the timeline; false when none is queued. */
static bool read_timeline_frame(struct ap2_session_s *session,
                                readout_t *readout, int timeout_ms)
{
    uint8_t frame[FRAME];
    if (ap2_session_read(session, frame, FRAME, timeout_ms) != (int)FRAME)
        return false;
    uint32_t word = 0;
    for (unsigned i = 0; i < FRAME; i++) word |= (uint32_t)frame[i] << (8 * i);
    unsigned version = word >> 24;
    assert((word & 0xFFFFFF) == readout->frames);
    assert(version >= readout->version);
    for (unsigned v = version + 1; v <= readout->made_commands; v++)
        assert(readout->cuts[v] > readout->frames);
    readout->version = version;
    readout->frames++;
    return true;
}

static void run_random_replacements(uint32_t seed)
{
    enum { STEPS = 300 };
    test_state_t state;
    int write_fd;
    struct ap2_session_s *session = create_frame_session(&state, &write_fd);
    assert(fcntl(write_fd, F_SETFL, O_NONBLOCK) == 0);
    assert(ap2_session_start(session, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    random_state = seed;

    static outbox_t outbox;
    static sent_replace_t commands[256];
    readout_t readout = {0};
    outbox.len = 0;
    unsigned version = 0;               /* also the number of commands sent */
    uint32_t cursor = 0;                /* next timeline position to write */
    uint64_t written = 0;               /* bytes handed to the input in total */

    for (int step = 0; step <= STEPS; step++) {
        uint32_t op = random_below(100);
        if (op < 40 || step == STEPS) {
            /* The last write reaches past what a late cut left behind, so the
             * end of the timeline is the end of what comes out. */
            uint32_t count = step < STEPS ? 1 + random_below(48)
                             : 32 + (readout.frames > cursor
                                         ? readout.frames - cursor : 0);
            assert(outbox.len + count * FRAME <= sizeof(outbox.data));
            for (uint32_t i = 0; i < count; i++)
                put_frame(outbox.data + outbox.len + i * FRAME, version,
                          cursor + i);
            outbox.len += count * FRAME;
            cursor += count;
            written += count * FRAME;
        } else if (op < 60) {
            /* Part of what was written reaches the pipe. */
            deliver(&outbox, write_fd, random_below(256));
        } else if (op < 85) {
            /* Commands sent so far arrive before the audio behind them is read. */
            for (; readout.made_commands < version; readout.made_commands++)
                make_replacement(session, &commands[readout.made_commands],
                                 &outbox, write_fd);
            for (uint32_t count = 1 + random_below(24); count; count--)
                if (!read_timeline_frame(session, &readout, 0)) break;
        } else if (op < 93 && version < 255 && cursor) {
            /* Mostly a cut in audio still queued, sometimes far back. */
            uint32_t back = 1 + random_below(random_below(8) ? 96 : 600);
            if (back > cursor) back = cursor;
            cursor -= back;
            commands[version] = (sent_replace_t){(uint64_t)back * FRAME, written};
            readout.cuts[++version] = cursor;
        } else if (readout.made_commands < version) {
            make_replacement(session, &commands[readout.made_commands++],
                             &outbox, write_fd);
        }
    }

    /* Everything written for the timeline comes out, nothing after it. */
    while (outbox.len) {
        deliver(&outbox, write_fd, outbox.len);
        usleep(200);
    }
    for (; readout.made_commands < version; readout.made_commands++)
        make_replacement(session, &commands[readout.made_commands], &outbox,
                         write_fd);
    while (readout.frames < cursor)
        assert(read_timeline_frame(session, &readout, 2000));
    assert(!read_timeline_frame(session, &readout, 20));

    ap2_session_destroy(session);
    status_state = NULL;
    assert(close(write_fd) == 0);
}

static void test_replace_keeps_the_timeline_under_random_use(void)
{
    for (uint32_t seed = 1; seed <= 100; seed++) run_random_replacements(seed);
}

/* A transport reporting its frozen-head instant gets it onto the flushed ack
 * (splice members ride it so the caller anchors warm starts beyond the head);
 * transports without the optional op keep the plain ack. */
static uint64_t warm_head_fixed(void *transport)
{
    (void)transport;
    return 1785445251000ULL;
}

static void test_flush_ack_carries_warm_head(void)
{
    test_state_t state;
    state_init(&state);
    ap2_session_ops_t ops = {
        .quiesce = quiesce,
        .flush = flush,
        .commit = commit,
        .resume = resume,
        .stop = stop,
        .status = status,
        .warm_head_unix_ms = warm_head_fixed,
        .transport = &state,
    };
    int input[2];
    assert(pipe(input) == 0);
    struct ap2_session_s *session =
        ap2_session_create(&ops, 1000, 1, 1, 0, input[0]);
    assert(session);
    assert(close(input[0]) == 0);

    assert(ap2_session_flush(session));
    assert(atomic_load(&state.flushed_head_status) == 1);
    assert(atomic_load(&state.flushed_status) == 0);

    ap2_session_destroy(session);
    assert(close(input[1]) == 0);
}

int main(void)
{
    test_start_streams_the_input();
    test_flush_ack_carries_warm_head();
    test_ready_and_reads_wait_for_a_complete_packet();
    test_short_read_is_released_at_eof();
    test_discard_drops_queued_input();
    test_flush_drains_and_reanchors();
    test_flush_while_idle_before_start();
    test_failed_flush_preserves_pending_audio();
    test_standby_then_resume();
    test_standby_is_refused_on_an_ended_session();
    test_idle_timeout_ends_session();
    test_standby_timeout_bounds_the_park();
    test_idle_timeout_ends_an_abandoned_post_eof_session();
    test_start_after_eof_reopens_the_idle_window();
    test_destroy_is_prompt_with_open_writer();
    test_replace_takes_back_the_queued_tail();
    test_replace_covers_audio_still_on_its_way_in();
    test_replace_cuts_in_front_of_newer_audio();
    test_replace_inside_sent_audio_starts_late();
    test_replace_behind_audio_a_late_one_discarded();
    test_replace_refused_changes_nothing();
    test_replace_around_flush_and_standby();
    test_replace_with_a_full_ring();
    test_replace_after_a_flush_of_a_full_ring();
    test_replace_across_the_end_of_the_ring();
    test_replace_keeps_the_timeline_under_random_use();
    puts("AP2 session flush-and-refill tests passed");
    return 0;
}
