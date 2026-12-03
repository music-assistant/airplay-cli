/*
 * Persistent session - single-stream flush-and-refill engine
 *
 * Separates connection lifetime from media lifetime: the binary connects once
 * and streams a single, persistent PCM input (the process stdin) over that
 * connection for the whole process lifetime. Seek/next never re-connect and
 * never re-open the input; instead the LIVE stream is flushed and refilled in
 * place. The connection outlives each track (bounded by the idle timeout).
 *
 * One reader thread drains the input fd into one ring buffer for the whole
 * session. The audio loop only ever calls ap2_session_read()/poll(). Start
 * times are COMMANDED and VERIFIED: playback (and each warm re-anchor)
 * begins on an explicit START, and the transport is the sole authority on
 * which instants are feasible. A feasible START_UNIX_MS is scheduled EXACTLY
 * (inserting silence as the lane requires); an infeasible one is corrected
 * FORWARD to the earliest feasible instant — audio always flows, never
 * silently misplaced or refused — and the ack reports the true instant so
 * the caller can verify, log, and re-align a group by re-STARTing every
 * member at the largest reported instant. START_UNIX_MS=0 means "as soon as
 * possible": the transport picks and the ack reports the pick.
 *
 *   START(start time)  -> first call: full session start; a call after a FLUSH
 *                         resumes from the ring at the commanded instant (the
 *                         splice timeline pads silence up to it on its
 *                         immutable anchor line; the other lanes re-base)
 *   FLUSH              -> stop sending, take the transport's warm-boundary
 *                         action (splice timeline: leave the receiver's queued
 *                         audio playing and swap the content behind it; RAOP
 *                         lanes: RTSP/libraop FLUSH it away), discard the
 *                         ring, drain the input to EAGAIN; stream goes
 *                         idle-primed (keeps buffering, sends nothing) until
 *                         the next START. Emits `[STATUS] flushed`.
 *   REPLACE            -> take back the tail of the audio the caller already
 *                         wrote, as far as it was not sent yet; what the
 *                         caller writes next takes its place on the timeline.
 *                         The transport is not involved
 *   STANDBY            -> stop playback, keep the connection warm
 *   END                -> real teardown (DISCONNECT / idle timeout)
 *
 * The input is never re-opened across a FLUSH: the caller (MA) restarts only
 * the per-seek transcoder feeding the same persistent fd, so sequence numbers
 * and audio nonces are never reset within the connection and crypto state stays
 * valid across the boundary. Each START places the media timeline at the
 * commanded instant.
 *
 * Command pipe verbs (newline-terminated KEY=VALUE, existing verbs unchanged):
 *   START_UNIX_MS=<ms|0>      audible start instant; 0 = ASAP at the minimum
 *                             warm lead
 *   START_JOIN=<0|1>          the next START lands on an already-live group
 *                             timeline (a late joiner): the transport must
 *                             ENFORCE receiver clock readiness — fold it into
 *                             the feasibility floor and correct a committed
 *                             anchor forward if the receiver's clock cannot
 *                             be ready for it (`[STATUS] anchor_corrected`).
 *                             Without it a fresh start is the group/solo
 *                             origin: readiness is observed and reported but
 *                             never enforced (the receivers self-seat a
 *                             fresh session cleanly; moving one member of a
 *                             group origin would desync it). Cleared after
 *                             each START.
 *   REPLACE_TAIL_BYTES=<n>    the next REPLACE takes back this much audio,
 *                             counted back from the end of what was written
 *   REPLACE_WRITTEN_BYTES=<n> all bytes written to the input since the process
 *                             started, that tail included
 *   ACTION=START|FLUSH|REPLACE|STANDBY|DISCONNECT
 *
 * Status lines (stderr):
 *   [STATUS] playing elapsed_ms=<ms>   (elapsed since the current START anchor)
 *   [STATUS] started requested_unix_ms=<ms> at_unix_ms=<ms>
 *                                      (START scheduled; at == requested when
 *                                       the instant was feasible, the
 *                                       corrected-forward earliest instant
 *                                       otherwise — the caller compares the
 *                                       two, logs any mismatch loudly, and
 *                                       can re-align a group by re-STARTing
 *                                       every member at max(at). requested=0
 *                                       means the transport picked.)
 *   [STATUS] flushed [head_unix_ms=<ms>]
 *                                      (FLUSH completed; stream idle-primed.
 *                                       Splice-timeline transports append the
 *                                       audible instant of the frozen
 *                                       delivery head as the caller's warm
 *                                       anchor hint.)
 *   [STATUS] clock_verified margin_ms=<ms>
 *                                      (a START committed before the
 *                                       receiver's first clock probe was
 *                                       verified once its exchange resumed;
 *                                       informational)
 *   [STATUS] anchor_corrected requested_unix_ms=<ms> from_unix_ms=<ms>
 *            at_unix_ms=<ms> content_cut_ms=<ms>
 *                                      (a join START committed before the
 *                                       receiver's clock exchange moved to
 *                                       the verified readiness instant, and
 *                                       the queued content was advanced by
 *                                       the same amount so the join still
 *                                       lands on the group timeline — the
 *                                       caller re-bases its reported
 *                                       position by content_cut_ms and
 *                                       takes no other action)
 *   [STATUS] eof                       (input stream ended)
 *   [STATUS] idle_timeout
 *
 * Copyright (C) 2024-2026 Music Assistant Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __AP2_SESSION_H_
#define __AP2_SESSION_H_

#include <stdbool.h>
#include <stdint.h>

/* Overall session-mode state. */
typedef enum {
    AP2_SESSION_IDLE = 0,     /* connected; not sending (pre-start/post-flush) */
    AP2_SESSION_PLAYING,      /* streaming the ring to the device */
    AP2_SESSION_STANDBY,      /* stopped on request; connection kept warm */
    AP2_SESSION_ENDED,        /* DISCONNECT requested or idle timeout hit */
} ap2_session_state_t;

struct ap2_session_s;

/* Outcome of a commanded START at the transport. */
typedef enum {
    AP2_COMMIT_OK = 0,        /* scheduled; *at_unix_ms holds the instant */
    AP2_COMMIT_FAILED,        /* terminal transport failure */
} ap2_commit_result_t;

/*
 * Callbacks the session engine invokes from its own threads. All are required
 * except `warm_head_unix_ms`. `commit` performs the START transport work on a
 * LIVE connection: on the first start it begins the session; after a FLUSH it
 * resumes the timeline. The commanded instant is honored exactly when
 * feasible (padding silence or re-anchoring as the transport's lane
 * requires); an instant the transport cannot honor — behind its feasibility
 * floor — is CORRECTED FORWARD to the earliest feasible instant instead of
 * being silently played wrong or refused: audio always flows, and
 * *at_unix_ms always reports the true scheduled instant so the caller can
 * verify the contract, re-align a group with a corrective START, and log the
 * mismatch. A `start_unix_ms` of 0 asks the transport to pick (earliest).
 * AP2_COMMIT_FAILED is terminal (the caller then ends the session so MA can
 * fall back cold). `flush` performs the transport's warm-boundary action,
 * keeping the session and timeline continuity: on the splice timeline nothing
 * is sent — the receiver's queued audio plays out and the content is swapped
 * behind it — while the RAOP lanes discard the buffered audio in place (RTSP
 * FLUSH / libraop flush). It returns false when that action failed.
 * `warm_head_unix_ms` (optional) reports the audible instant of the delivery
 * head frozen by the flush (unix ms; 0 = no constraint); it rides the
 * `[STATUS] flushed` ack as the caller's anchor hint.
 */
typedef struct {
    void (*quiesce)(void *transport);    /* pause audio sends across a command */
    bool (*flush)(void *transport);      /* warm-boundary action, keep session */
    ap2_commit_result_t (*commit)(void *transport, uint64_t start_unix_ms,
                                  uint64_t *at_unix_ms);
    void (*resume)(void *transport);     /* resume sends after the command */
    void (*stop)(void *transport);       /* silence the receiver, keep session */
    void (*status)(const char *line);    /* emit one [STATUS] line */
    uint64_t (*warm_head_unix_ms)(void *transport);  /* optional (may be NULL) */
    void *transport;
} ap2_session_ops_t;

/*
 * Create the session engine and start its single input reader.
 *
 * :param ops: transport quiesce/flush/commit/resume/stop + status callbacks.
 * :param byte_rate: PCM byte rate of the input format (ring sizing/timing).
 * :param frame_bytes: Size of one PCM frame of the input format.
 * :param ready_bytes: buffered PCM required before the one-shot audio status.
 * :param idle_timeout_ms: end the session after this long without the caller
 *                         driving it — the pre-start and post-flush idle
 *                         waits, a standby park, and a stream whose input has
 *                         closed (no further audio can reach it, so the
 *                         post-EOF drain and wait are covered too). An orphan
 *                         safety net; 0 disables it.
 * :param input_fd: PCM input descriptor (normally the process stdin). The
 *                  engine duplicates it, drives it non-blocking, and reads it
 *                  for the whole session; the caller keeps ownership of its own
 *                  descriptor.
 */
struct ap2_session_s *ap2_session_create(const ap2_session_ops_t *ops,
                                         unsigned byte_rate,
                                         unsigned frame_bytes,
                                         unsigned ready_bytes,
                                         int idle_timeout_ms, int input_fd);
void ap2_session_destroy(struct ap2_session_s *s);

/* Command-pipe entry points, serialized by the single cmdpipe thread. Invalid
 * transitions are rejected with a [STATUS]/log line and return false.
 * `start` forwards the commit outcome: on AP2_COMMIT_OK *at_unix_ms holds the
 * true scheduled audible instant (the commanded one, or the corrected-forward
 * earliest feasible instant — the caller compares and reacts). */
ap2_commit_result_t ap2_session_start(struct ap2_session_s *s,
                                      uint64_t start_unix_ms,
                                      uint64_t *at_unix_ms);
bool ap2_session_flush(struct ap2_session_s *s);
/*
 * Take back the tail of the audio the caller wrote, so that what it writes
 * next takes its place: the first byte written after the call is the first
 * byte of the replaced span. Only audio that was not read for sending yet can
 * be taken back. A tail that reaches further is replaced from the first byte
 * that was not, and as much as the replacement starts late is discarded from
 * the head of what the caller writes next, so the audio behind it keeps its
 * place on the timeline.
 *
 * The call may run before or after the input bytes around it are read:
 * written_bytes tells which ones the caller wrote before it. The caller neither
 * has to hold its writes back nor wait for the result.
 *
 * :param tail_bytes: Audio to take back, counted back from the end of what the
 *                    caller wrote. Whole frames.
 * :param written_bytes: All bytes the caller wrote to the input since the
 *                       session was created, that tail included. Whole frames.
 * :param late_bytes: Set to how far behind the start of the tail the
 *                    replacement starts, which is how much of what the caller
 *                    writes next is discarded (0 when all of the tail was
 *                    taken back). It is more than the part of the tail that
 *                    was read for sending when an earlier replacement still
 *                    had audio to discard.
 * :param error: Set to the reason when the call returns false.
 * :return: False when nothing was changed: the session ended, the input is
 *          closed, the counts cannot be right, audio written after the call
 *          was read for sending already, or too many replacements are pending.
 */
bool ap2_session_replace(struct ap2_session_s *s, uint64_t tail_bytes,
                         uint64_t written_bytes, uint64_t *late_bytes,
                         const char **error);
bool ap2_session_standby(struct ap2_session_s *s);
/* Bound a standby park by timeout_ms instead of the idle timeout; 0 restores
 * the idle timeout. Only the STANDBY state uses it: the pre-start, post-flush
 * and post-EOF waits keep the orphan safety net. Set by STANDBY_TIMEOUT_MS=. */
void ap2_session_set_standby_timeout(struct ap2_session_s *s, int timeout_ms);
void ap2_session_end(struct ap2_session_s *s);

/* Audio-loop entry points. While the input remains open, `read` retains partial
 * data in the ring until exactly len bytes are available. It blocks up to
 * timeout_ms; returns 0 when that deadline passes, a final short read at EOF,
 * -1 once the input is fully consumed, and -2 when the session ended. The loop
 * calls `poll` once per iteration so the engine can run the idle timeout. */
int ap2_session_read(struct ap2_session_s *s, uint8_t *buf, int len,
                     int timeout_ms);
/*
 * Drop up to len bytes of queued input without delivering them. Unlike `read`
 * this takes whatever the ring holds right now — the bytes are discarded, so
 * waiting for a complete chunk would only stall the caller — and blocks only
 * while the ring is empty. Returns the number of bytes dropped (0 when the
 * timeout passes with nothing queued), -1 once the input is fully consumed,
 * and -2 when the session ended or the arguments are invalid — the same
 * overload `read` uses, so both are handled by one caller-side check.
 *
 * :param len: Upper bound on the bytes to drop.
 * :param timeout_ms: How long to wait for input before returning 0.
 */
int ap2_session_discard(struct ap2_session_s *s, int len, int timeout_ms);
void ap2_session_poll(struct ap2_session_s *s);

ap2_session_state_t ap2_session_state(struct ap2_session_s *s);
/* Monotonic counter bumped on every START; the audio loop resets its
 * per-track elapsed/EOF bookkeeping when it changes. */
uint64_t ap2_session_epoch(struct ap2_session_s *s);

#endif /* __AP2_SESSION_H_ */
