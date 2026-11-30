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
static struct ap2_session_s *create_session_with_ready(
    test_state_t *state, unsigned ready_bytes, int idle_timeout_ms,
    int *write_fd)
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
            &ops, 1000, ready_bytes, idle_timeout_ms, input[0]);
    assert(session);
    /* The engine owns its own dup of the read end. */
    assert(close(input[0]) == 0);
    *write_fd = input[1];
    return session;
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
        ap2_session_create(&ops, 1000, 1, 0, input[0]);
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
    puts("AP2 session flush-and-refill tests passed");
    return 0;
}
