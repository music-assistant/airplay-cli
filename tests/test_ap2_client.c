#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <sys/time.h>
#include <unistd.h>

#include "ap2_bplist.h"
#include "ap2_client.h"
#include "ap2_hap.h"
#include "ap2_io.h"
#include "ap2_plist.h"
#include "ap2_ptp.h"
#include "cross_log.h"
#include "host_clock.h"
#include "raop_client.h"
#include "raop_rtsp.h"
#include "cross_util.h"
#include "rtsp_client.h"

#include "mrp_jpeg_fixture.h"

static log_level test_log_level = lSILENCE;
log_level *loglevel = &test_log_level;
log_level util_loglevel = lSILENCE;
log_level raop_loglevel = lSILENCE;

void ap2cl_test_set_mrp(struct ap2cl_s *p, struct ap2_mrp_ctx *m);
void ap2cl_test_lock_mrp(struct ap2cl_s *p);
void ap2cl_test_unlock_mrp(struct ap2cl_s *p);
void ap2cl_test_attach_rtsp_socket(struct ap2cl_s *p, int fd);
void ap2cl_test_prime_feedback_misses(struct ap2cl_s *p);
void ap2cl_test_detach_rtsp_socket(struct ap2cl_s *p);
bool ap2cl_test_first_packet(struct ap2cl_s *p);
void ap2cl_test_set_first_packet(struct ap2cl_s *p, bool first_packet);
void ap2cl_test_set_splice(struct ap2cl_s *p, bool enable);
bool ap2cl_test_splice_default(const char *txt, const char *am);
uint32_t ap2cl_test_rtp_ssrc(bool ptp, bool buffered, uint32_t session_id,
                             const ap2_audio_format_t *format);
void ap2cl_test_set_anchor_valid(struct ap2cl_s *p, bool valid);
void ap2cl_test_remote_command(struct ap2cl_s *p, ap2_remote_command_t command,
                               uint64_t age_ms);
bool ap2cl_test_anchor_valid(struct ap2cl_s *p);
uint64_t ap2cl_test_head_ts(struct ap2cl_s *p);
void ap2cl_test_set_head_ts(struct ap2cl_s *p, uint64_t head);
uint64_t ap2cl_test_timeline_reanchors(struct ap2cl_s *p);
uint32_t ap2cl_test_rtp_timestamp(struct ap2cl_s *p);
int ap2cl_test_start_rtx(struct ap2cl_s *p);
void ap2cl_test_stop_rtx(struct ap2cl_s *p);
void ap2cl_test_rtx_store(struct ap2cl_s *p, uint16_t seq,
                          const uint8_t *pkt, int len);
unsigned long long ap2cl_test_rtx_answered(struct ap2cl_s *p);
unsigned long long ap2cl_test_rtx_expired(struct ap2cl_s *p);
void ap2cl_test_set_use_ptp(struct ap2cl_s *p, bool enable);
struct ap2_ptp_ctx *ap2cl_test_attach_ptp(struct ap2cl_s *p);
bool ap2cl_test_follow_clock(struct ap2cl_s *p);
bool ap2cl_test_set_ctrl_peer(struct ap2cl_s *p, uint16_t port);
bool ap2cl_test_send_periodic_sync(struct ap2cl_s *p);
bool ap2cl_test_send_first_sync(struct ap2cl_s *p);
void ap2cl_test_set_use_buffered(struct ap2cl_s *p, bool enable);
void ap2cl_test_set_buffered_sock(struct ap2cl_s *p, int fd);
void ap2cl_test_buffered_rtp_header(struct ap2cl_s *p, uint8_t hdr[12]);
void ap2cl_test_settle_codec(struct ap2cl_s *p, uint64_t buffered_formats);
void ap2cl_test_set_audio_key(struct ap2cl_s *p, bool enable);
void ap2cl_test_set_apple_model(struct ap2cl_s *p, bool apple);
bool ap2cl_test_apple_model_default(const char *txt, const char *am);
char *ap2cl_test_txt_from_dns(const uint8_t *blob, size_t len);
char *ap2cl_test_adopt_info_txt(const char *caller_txt, const uint8_t *resp,
                                size_t len, bool *apple_model);
bool ap2cl_test_env_enabled(const char *name, bool unset_default);
bool ap2cl_test_mrp_type130_enabled(void);
int ap2cl_test_session_setup(bool use_ptp, const char *model, bool shared_group, uint8_t **out);
const char *ap2cl_test_resolve_group_uuid(struct ap2cl_s *p);
bool ap2cl_test_control_relay_enabled(const char *txt, const char *am, bool shared_group);
int ap2cl_test_mrp_playback_state(struct ap2cl_s *p);
bool ap2cl_test_mrp_session_eligible(bool encrypted, bool stored_credentials,
                                     bool apple_model);
void ap2cl_test_inject_clock_exchange(struct ap2cl_s *p, uint32_t count,
                                      uint64_t first_ms, uint64_t third_ms);
void ap2cl_test_age_clock_exchange(struct ap2cl_s *p, uint64_t ms);
void ap2cl_test_clear_clock_exchange(struct ap2cl_s *p);
void ap2cl_test_set_session_state(struct ap2cl_s *p, ap2_state_t state);
void ap2cl_test_set_clock_marks(struct ap2cl_s *p, uint64_t connected_ms,
                                uint64_t last_streak_ms);
void ap2cl_test_bump_audio_sent(struct ap2cl_s *p);
void ap2cl_test_set_dev_latency_max(struct ap2cl_s *p, uint32_t frames);
uint64_t ap2cl_test_pacing_window_frames(struct ap2cl_s *p);
ap2_connect_error_t ap2cl_test_auth_error_kind(struct ap2cl_s *p);
int rtspcl_get_serv_sock(struct rtspcl_s *p);

typedef struct {
    int fd;
    int request_count;
    int expected_requests;
    int response_status;
    bool ok;
} rtsp_peer_t;

static void *run_rtsp_flush_peer(void *arg)
{
    rtsp_peer_t *peer = arg;
    peer->ok = true;
    for (int request = 0; request < peer->expected_requests; request++) {
        char buffer[2048] = {0};
        size_t fill = 0;
        while (!strstr(buffer, "\r\n\r\n")) {
            ssize_t n = read(peer->fd, buffer + fill,
                             sizeof(buffer) - fill - 1);
            if (n <= 0) {
                peer->ok = false;
                return NULL;
            }
            fill += (size_t)n;
            if (fill >= sizeof(buffer) - 1) {
                peer->ok = false;
                return NULL;
            }
        }
        int cseq = 0;
        char *cseq_header = strstr(buffer, "\r\nCSeq: ");
        if (strncmp(buffer, "FLUSH ", 6) != 0 || !cseq_header ||
            sscanf(cseq_header, "\r\nCSeq: %d", &cseq) != 1) {
            peer->ok = false;
            return NULL;
        }
        peer->request_count++;
        char response[96];
        const char *reason = peer->response_status == 200 ? "OK" : "Error";
        int response_len = snprintf(
            response, sizeof(response),
            "RTSP/1.0 %d %s\r\nCSeq: %d\r\nContent-Length: 0\r\n\r\n",
            peer->response_status, reason, cseq);
        if (write(peer->fd, response, (size_t)response_len) != response_len) {
            peer->ok = false;
            return NULL;
        }
    }
    return NULL;
}

/* A standby then a warm seek (ap2cl_flush + ap2cl_resume) each send exactly one
 * RTSP FLUSH and reuse the same native session — no reconnect, no crypto reset. */
static void test_native_flush_resume_reuses_rtsp_session(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    rtsp_peer_t peer = {
        .fd = sockets[1],
        .expected_requests = 2,
        .response_status = 200,
    };
    pthread_t peer_thread;
    assert(pthread_create(
               &peer_thread, NULL, run_rtsp_flush_peer, &peer) == 0);

    ap2_device_info_t device = {
        .name = "standby test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    assert(ap2cl_start(client, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    /* The test bypasses native connect, so model a completed first send before
     * exercising the warm restart. */
    ap2cl_test_set_first_packet(client, false);

    ap2cl_standby(client);
    assert(ap2cl_state(client) == AP2_CONNECTED);
    /* Warm seek: discard the receiver buffer, then re-anchor the timeline. */
    assert(ap2cl_flush(client));
    assert(ap2cl_resume(client, 1700000005000ULL, NULL) == AP2_COMMIT_OK);
    assert(ap2cl_state(client) == AP2_STREAMING);
    assert(ap2cl_test_first_packet(client));

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.ok);
    assert(peer.request_count == 2);
    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
}

static void test_native_flush_rejects_receiver_error(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    rtsp_peer_t peer = {
        .fd = sockets[1],
        .expected_requests = 1,
        .response_status = 500,
    };
    pthread_t peer_thread;
    assert(pthread_create(
               &peer_thread, NULL, run_rtsp_flush_peer, &peer) == 0);

    ap2_device_info_t device = {
        .name = "flush failure test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    assert(ap2cl_start(client, 1700000000000ULL, NULL) == AP2_COMMIT_OK);
    assert(!ap2cl_flush(client));

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.ok);
    assert(peer.request_count == 1);
    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
}

static bool read_rtsp_request_cseq(int fd, const char *method, int *cseq)
{
    char buffer[2048] = {0};
    size_t fill = 0;
    while (!strstr(buffer, "\r\n\r\n")) {
        ssize_t n = read(fd, buffer + fill, sizeof(buffer) - fill - 1);
        if (n <= 0) return false;
        fill += (size_t)n;
        if (fill >= sizeof(buffer) - 1) return false;
    }
    char *cseq_header = strstr(buffer, "\r\nCSeq: ");
    if (strncmp(buffer, method, strlen(method)) != 0 || !cseq_header ||
        sscanf(cseq_header, "\r\nCSeq: %d", cseq) != 1)
        return false;
    return true;
}

typedef struct {
    int fd;
    bool ok;
} feedback_peer_t;

static void *run_feedback_miss_peer(void *arg)
{
    feedback_peer_t *peer = arg;
    peer->ok = false;
    /* Beat 1: swallow the request so the sender's read budget expires. */
    int missed_cseq = 0;
    if (!read_rtsp_request_cseq(peer->fd, "POST /feedback ", &missed_cseq))
        return NULL;
    /* Beat 2: answer the missed beat late, then the current one — the
     * sender must skip the stale response and accept the fresh one. */
    int current_cseq = 0;
    if (!read_rtsp_request_cseq(peer->fd, "POST /feedback ", &current_cseq) ||
        current_cseq != missed_cseq + 1)
        return NULL;
    char responses[192];
    int responses_len = snprintf(
        responses, sizeof(responses),
        "RTSP/1.0 200 OK\r\nCSeq: %d\r\nContent-Length: 0\r\n\r\n"
        "RTSP/1.0 200 OK\r\nCSeq: %d\r\nContent-Length: 0\r\n\r\n",
        missed_cseq, current_cseq);
    if (write(peer->fd, responses, (size_t)responses_len) != responses_len)
        return NULL;
    peer->ok = true;
    return NULL;
}

/* One missed keepalive beat is tolerated (the channel stays alive) and the
 * next successful beat — whose read must first skip the missed beat's late
 * response — resets the consecutive-miss counter. */
static void test_feedback_miss_tolerated_then_recovered(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    feedback_peer_t peer = {
        .fd = sockets[1],
    };
    pthread_t peer_thread;
    assert(pthread_create(
               &peer_thread, NULL, run_feedback_miss_peer, &peer) == 0);

    ap2_device_info_t device = {
        .name = "feedback test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);

    /* The unanswered beat fails after its read budget but must not kill the
     * channel (single-strike behaviour would report unhealthy here). */
    assert(!ap2cl_feedback(client));
    assert(ap2cl_control_healthy(client));

    /* The next beat rides over the stale response and resets the counter:
     * were the miss still counted, two more misses would flip health, so a
     * succeeded beat proving health is the observable reset. */
    assert(ap2cl_feedback(client));
    assert(ap2cl_control_healthy(client));

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.ok);
    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client feedback miss tolerance test passed");
}

static void *run_farewell_teardown_peer(void *arg)
{
    feedback_peer_t *peer = arg;
    peer->ok = false;
    /* Swallow the beat that spends the budget. */
    int missed_cseq = 0;
    if (!read_rtsp_request_cseq(peer->fd, "POST /feedback ", &missed_cseq))
        return NULL;
    /* The goodbye has to arrive on the channel the sender is abandoning, as
     * the next request in that channel's sequence. */
    int teardown_cseq = 0;
    if (!read_rtsp_request_cseq(peer->fd, "TEARDOWN rtsp://test/session ",
                                &teardown_cseq) ||
        teardown_cseq != missed_cseq + 1)
        return NULL;
    peer->ok = true;
    return NULL;
}

/* Spending the miss budget kills the channel, and the receiver must still be
 * told: without the farewell TEARDOWN it holds the session armed and pops
 * audibly on the starved queue until something else displaces it.
 *
 * The budget is primed rather than spent beat by beat, so the test costs one
 * feedback timeout instead of the whole ladder and does not mirror the budget
 * constant — a raised budget would otherwise leave the peer waiting for a
 * goodbye the sender never sends, hanging the suite instead of failing it. */
static void test_dead_channel_writes_farewell_teardown(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    feedback_peer_t peer = {
        .fd = sockets[1],
    };
    pthread_t peer_thread;
    assert(pthread_create(
               &peer_thread, NULL, run_farewell_teardown_peer, &peer) == 0);

    ap2_device_info_t device = {
        .name = "farewell test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    ap2cl_test_prime_feedback_misses(client);

    assert(!ap2cl_feedback(client));
    assert(!ap2cl_control_healthy(client));

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.ok);
    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client farewell teardown test passed");
}

/* A loopback TCP listener for tests that need a real socket (libraop opens its
 * own, and only TCP can reset). */
static int listen_loopback(uint16_t *port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(fd, 1) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    *port = ntohs(addr.sin_port);
    return fd;
}

/* Connect a libraop RTSP client to a fresh loopback peer; returns the peer's
 * end of the connection. */
static int connect_rtsp_peer(struct rtspcl_s *rtsp)
{
    uint16_t port = 0;
    int listener = listen_loopback(&port);
    struct in_addr loopback = {.s_addr = htonl(INADDR_LOOPBACK)};
    assert(rtspcl_connect(rtsp, loopback, loopback, port, "1"));
    int peer = accept(listener, NULL, NULL);
    assert(peer >= 0);
    assert(close(listener) == 0);
    return peer;
}

/* Close so the other end reads a reset instead of an orderly EOF. */
static void close_with_reset(int fd)
{
    struct linger linger = {.l_onoff = 1, .l_linger = 0};
    assert(setsockopt(fd, SOL_SOCKET, SO_LINGER, &linger,
                      sizeof(linger)) == 0);
    assert(close(fd) == 0);
}

static void wait_readable(int fd)
{
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    assert(poll(&pfd, 1, 2000) == 1);
}

static uint64_t test_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

typedef struct {
    int fd;
    const char *methods[3];   /* the requests expected, in order */
    bool answer;              /* answer each with 200 */
    int hold_ms;              /* hold each answer back this long */
    bool overlapped;          /* a request arrived while an answer was held back */
    atomic_int requests;
    uint64_t request_ms;      /* when the last request arrived */
    bool closed_after;        /* nothing followed but the close */
    atomic_bool finished;
} script_peer_t;

static void *run_script_peer(void *arg)
{
    script_peer_t *peer = arg;
    for (int i = 0; i < 3 && peer->methods[i]; i++) {
        int cseq = 0;
        if (!read_rtsp_request_cseq(peer->fd, peer->methods[i], &cseq))
            return NULL;
        peer->request_ms = test_monotonic_ms();
        peer->requests++;
        if (!peer->answer) continue;
        if (peer->hold_ms) {
            struct pollfd pfd = {.fd = peer->fd, .events = POLLIN};
            if (poll(&pfd, 1, peer->hold_ms) != 0) peer->overlapped = true;
        }
        char response[96];
        int len = snprintf(response, sizeof(response),
                           "RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
                           "Content-Length: 0\r\n\r\n", cseq);
        if (write(peer->fd, response, (size_t)len) != len) return NULL;
    }
    char byte;
    peer->closed_after = read(peer->fd, &byte, 1) == 0;
    atomic_store(&peer->finished, true);
    return NULL;
}

/* The STOP path reaches libraop's private RTSP client through the
 * rtspcl_create hook (Makefile): raopcl_create must still create the client
 * the raopcl then talks on, or STOP silently loses its immediate TEARDOWN. */
static void test_raopcl_rtsp_hook(void)
{
    struct in_addr any = {.s_addr = htonl(INADDR_ANY)};
    struct raopcl_s *raopcl = raopcl_create(
        any, 0, 0, "0011223344556677", "1", RAOP_ALAC_RAW, 352, 88200,
        RAOP_CLEAR, false, "", NULL, "0,4", "0,1,2", NULL, 44100, 16, 2, -144.0f);
    assert(raopcl);
    struct rtspcl_s *rtsp = raop_rtsp_claim();
    assert(rtsp);
    assert(raop_rtsp_claim() == NULL);

    script_peer_t peer = {
        .fd = connect_rtsp_peer(rtsp),
        .methods = {"OPTIONS ", "TEARDOWN "},
        .answer = true,
    };
    pthread_t thread;
    assert(pthread_create(&thread, NULL, run_script_peer, &peer) == 0);
    /* The raopcl's own keepalive arrives on the claimed client's socket. */
    assert(raopcl_keepalive(raopcl));
    assert(raopcl_is_connected(raopcl));

    assert(raop_rtsp_teardown(rtsp));
    assert(!raopcl_is_connected(raopcl));
    /* Our own TEARDOWN ended it, not the receiver. */
    assert(!raop_rtsp_peer_closed(rtsp));
    /* libraop's exit path (raopcl_disconnect: FLUSH, then TEARDOWN) and its
     * keepalive send nothing further on the ended session. */
    assert(!rtspcl_flush(rtsp, 1, 1));
    assert(!raopcl_keepalive(raopcl));
    /* Its own farewell TEARDOWN fails on the ended connection as well. */
    assert(!raopcl_destroy(raopcl));

    assert(pthread_join(thread, NULL) == 0);
    assert(peer.requests == 2);
    assert(peer.closed_after);
    assert(close(peer.fd) == 0);
    puts("raop_rtsp hook and teardown test passed");
}

/* An unanswered TEARDOWN must not hold STOP up for libraop's 10 s budget. */
static void test_raop_rtsp_teardown_bounded(void)
{
    struct rtspcl_s *rtsp = raop_rtsp_create("test");
    assert(rtsp && raop_rtsp_claim() == rtsp);
    script_peer_t peer = {
        .fd = connect_rtsp_peer(rtsp),
        .methods = {"TEARDOWN "},
    };
    pthread_t thread;
    assert(pthread_create(&thread, NULL, run_script_peer, &peer) == 0);

    uint64_t started = test_monotonic_ms();
    assert(!raop_rtsp_teardown(rtsp));
    uint64_t elapsed = test_monotonic_ms() - started;
    assert(elapsed >= 900 && elapsed < 1500);
    assert(!raop_rtsp_teardown(rtsp));
    /* Its farewell TEARDOWN fails on the ended connection. */
    assert(!rtspcl_destroy(rtsp));

    assert(pthread_join(thread, NULL) == 0);
    assert(peer.requests == 1);
    assert(peer.closed_after);
    assert(close(peer.fd) == 0);
    puts("raop_rtsp bounded teardown test passed");
}

/* The thread's exit value tells whether the receiver answered. */
static void *run_rtspcl_options(void *arg)
{
    return rtspcl_options(arg, NULL) ? arg : NULL;
}

static void wait_for_request(script_peer_t *peer)
{
    uint64_t deadline = test_monotonic_ms() + 2000;
    while (!atomic_load(&peer->requests)) {
        assert(test_monotonic_ms() < deadline);
        usleep(1000);
    }
}

/* libraop's control thread sends its keepalive on the connection the command
 * thread sends on: a request waits until the answer to the one before it has
 * been read (patches/libraop-rtsp_client.patch). */
static void test_rtspcl_one_exchange_at_a_time(void)
{
    struct rtspcl_s *rtsp = rtspcl_create("test");
    assert(rtsp);
    script_peer_t peer = {
        .fd = connect_rtsp_peer(rtsp),
        .methods = {"OPTIONS ", "FLUSH ", "TEARDOWN "},
        .answer = true,
        .hold_ms = 100,
    };
    pthread_t peer_thread;
    pthread_t keepalive;
    assert(pthread_create(&peer_thread, NULL, run_script_peer, &peer) == 0);
    assert(pthread_create(&keepalive, NULL, run_rtspcl_options, rtsp) == 0);

    /* The keepalive is still waiting for its answer. */
    wait_for_request(&peer);
    assert(rtspcl_flush(rtsp, 1, 1));
    void *answered = NULL;
    assert(pthread_join(keepalive, &answered) == 0);
    assert(answered);
    assert(rtspcl_destroy(rtsp));

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.requests == 3);
    assert(!peer.overlapped);
    assert(peer.closed_after);
    assert(close(peer.fd) == 0);
    puts("rtspcl one exchange at a time test passed");
}

/* A connection the receiver closed takes no further request: libraop's exit
 * path (FLUSH, then TEARDOWN) sends nothing on it
 * (patches/libraop-rtsp_client.patch). */
static void test_rtspcl_sends_nothing_after_peer_close(void)
{
    struct rtspcl_s *rtsp = rtspcl_create("test");
    assert(rtsp);
    int peer = connect_rtsp_peer(rtsp);
    /* Closing only its sending side lets the peer read whatever still comes. */
    assert(shutdown(peer, SHUT_WR) == 0);
    wait_readable(rtspcl_get_serv_sock(rtsp));

    assert(!rtspcl_flush(rtsp, 1, 1));
    assert(!rtspcl_destroy(rtsp));
    char byte;
    assert(read(peer, &byte, 1) == 0);
    assert(close(peer) == 0);
    puts("rtspcl peer close test passed");
}

/* STOP stays bounded when its TEARDOWN has to wait for another thread's
 * unanswered request. */
static void test_raop_rtsp_teardown_behind_exchange(void)
{
    struct rtspcl_s *rtsp = raop_rtsp_create("test");
    assert(rtsp && raop_rtsp_claim() == rtsp);
    script_peer_t peer = {
        .fd = connect_rtsp_peer(rtsp),
        .methods = {"OPTIONS "},
    };
    pthread_t peer_thread;
    pthread_t keepalive;
    assert(pthread_create(&peer_thread, NULL, run_script_peer, &peer) == 0);
    assert(pthread_create(&keepalive, NULL, run_rtspcl_options, rtsp) == 0);

    wait_for_request(&peer);
    uint64_t started = test_monotonic_ms();
    assert(!raop_rtsp_teardown(rtsp));
    uint64_t elapsed = test_monotonic_ms() - started;
    assert(elapsed >= 900 && elapsed < 1500);
    void *answered = &peer;
    assert(pthread_join(keepalive, &answered) == 0);
    assert(!answered);
    /* Its farewell TEARDOWN fails on the ended connection. */
    assert(!rtspcl_destroy(rtsp));

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.requests == 1);
    assert(peer.closed_after);
    assert(close(peer.fd) == 0);
    puts("raop_rtsp teardown behind exchange test passed");
}

/* Only an orderly close by the receiver counts as it ending the session; a
 * reset stays a failure. */
static void test_raop_rtsp_peer_closed(void)
{
    assert(!raop_rtsp_peer_closed(NULL));
    for (int reset = 0; reset < 2; reset++) {
        struct rtspcl_s *rtsp = raop_rtsp_create("test");
        assert(rtsp && raop_rtsp_claim() == rtsp);
        int peer = connect_rtsp_peer(rtsp);
        int fd = rtspcl_get_serv_sock(rtsp);
        assert(!raop_rtsp_peer_closed(rtsp));
        if (reset) close_with_reset(peer);
        else assert(close(peer) == 0);
        wait_readable(fd);
        assert(raop_rtsp_peer_closed(rtsp) == !reset);
        /* A reset is reported only once; later probes still see a failure. */
        assert(raop_rtsp_peer_closed(rtsp) == !reset);
        assert(raop_rtsp_peer_closed(rtsp) == !reset);
        /* Its farewell TEARDOWN fails on the closed connection. */
        rtspcl_destroy(rtsp);
    }
    /* A new client reusing a reset client's address gets a clean slate. */
    struct rtspcl_s *rtsp = raop_rtsp_create("test");
    assert(rtsp && raop_rtsp_claim() == rtsp);
    int peer = connect_rtsp_peer(rtsp);
    close_with_reset(peer);
    wait_readable(rtspcl_get_serv_sock(rtsp));
    assert(!raop_rtsp_peer_closed(rtsp));
    rtspcl_destroy(rtsp);
    struct rtspcl_s *reused = raop_rtsp_create("test");
    assert(reused && raop_rtsp_claim() == reused);
    if (reused == rtsp) {
        peer = connect_rtsp_peer(reused);
        assert(close(peer) == 0);
        wait_readable(rtspcl_get_serv_sock(reused));
        assert(raop_rtsp_peer_closed(reused));
    }
    rtspcl_destroy(reused);
    puts("raop_rtsp peer close test passed");
}

static struct ap2cl_s *create_native_test_client(void)
{
    ap2_device_info_t device = {
        .name = "session end test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    return client;
}

/* STOP's TEARDOWN goes out once, bounded, and the exit cleanup sends nothing
 * further on the ended session. */
static void test_native_teardown(void)
{
    for (int answer = 1; answer >= 0; answer--) {
        int sockets[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
        script_peer_t peer = {
            .fd = sockets[1],
            .methods = {"TEARDOWN rtsp://test/session "},
            .answer = answer,
        };
        pthread_t thread;
        assert(pthread_create(&thread, NULL, run_script_peer, &peer) == 0);
        struct ap2cl_s *client = create_native_test_client();
        ap2cl_test_attach_rtsp_socket(client, sockets[0]);

        uint64_t started = test_monotonic_ms();
        assert(ap2cl_teardown(client) == (bool)answer);
        assert(test_monotonic_ms() - started < 1500);
        /* The connection closes with the TEARDOWN, not only at exit. */
        for (int i = 0; i < 100 && !atomic_load(&peer.finished); i++)
            usleep(10000);
        assert(atomic_load(&peer.finished));
        assert(ap2cl_destroy(client));

        assert(pthread_join(thread, NULL) == 0);
        assert(peer.requests == 1);
        assert(peer.closed_after);
        assert(close(sockets[1]) == 0);
    }
    puts("ap2_client native teardown test passed");
}

/* The client under test calls these in place of the PTP calls of the same
 * name (Makefile), so a test sees when a session stops its PTP traffic. */
static bool ptp_fake_shared;      /* act as a stream on the shared daemon */
static atomic_int ptp_stops;      /* unregisters and peer clears so far */
static atomic_uint_fast64_t ptp_stop_ms; /* when the last one came */
static char ptp_unregistered[64]; /* the receiver last unregistered */

bool ap2cl_test_ptp_shared_active(struct ap2_ptp_ctx *ctx)
{
    return ptp_fake_shared || ap2_ptp_shared_active(ctx);
}

void ap2cl_test_ptp_shared_unregister(struct ap2_ptp_ctx *ctx, const char *ip)
{
    atomic_store(&ptp_stop_ms, test_monotonic_ms());
    snprintf(ptp_unregistered, sizeof(ptp_unregistered), "%s", ip);
    ptp_stops++;
    if (!ptp_fake_shared) ap2_ptp_shared_unregister(ctx, ip);
}

void ap2cl_test_ptp_set_peers(struct ap2_ptp_ctx *ctx, const char *const *ips,
                              int count)
{
    if (count == 0) {
        atomic_store(&ptp_stop_ms, test_monotonic_ms());
        ptp_stops++;
    }
    ap2_ptp_set_peers(ctx, ips, count);
}

static struct ap2cl_s *create_ptp_test_client(int rtsp_fd, bool shared)
{
    struct ap2cl_s *client = create_native_test_client();
    ap2cl_test_attach_rtsp_socket(client, rtsp_fd);
    ap2cl_test_attach_ptp(client);
    ap2cl_test_set_use_ptp(client, true);
    ptp_fake_shared = shared;
    atomic_store(&ptp_stops, 0);
    ptp_unregistered[0] = '\0';
    return client;
}

static void ignore_signal(int sig)
{
    (void)sig;
}

/* Interrupt the thread given, early in its quiet time. */
static void *signal_during_quiet(void *arg)
{
    usleep(50 * 1000);
    pthread_kill(*(pthread_t *)arg, SIGUSR1);
    return NULL;
}

/* A PTP session's TEARDOWN reaches the receiver only once our PTP traffic to
 * it has been stopped for the quiet time, on the shared daemon and on the
 * in-process engine and also when a signal arrives meanwhile, and the exit
 * cleanup after it stops nothing again. */
static void test_native_teardown_after_ptp_quiet(void)
{
    struct sigaction handler = {.sa_handler = ignore_signal};
    struct sigaction previous;
    assert(sigaction(SIGUSR1, &handler, &previous) == 0);
    pthread_t self = pthread_self();
    for (int shared = 0; shared < 2; shared++) {
        int sockets[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
        script_peer_t peer = {
            .fd = sockets[1],
            .methods = {"TEARDOWN rtsp://test/session "},
            .answer = true,
        };
        pthread_t thread;
        assert(pthread_create(&thread, NULL, run_script_peer, &peer) == 0);
        struct ap2cl_s *client = create_ptp_test_client(sockets[0], shared);
        pthread_t interrupter;
        assert(pthread_create(&interrupter, NULL, signal_during_quiet,
                              &self) == 0);

        assert(ap2cl_teardown(client));
        assert(pthread_join(interrupter, NULL) == 0);
        assert(pthread_join(thread, NULL) == 0);
        assert(peer.requests == 1);
        assert(atomic_load(&ptp_stops) == 1);
        assert(!strcmp(ptp_unregistered, shared ? "127.0.0.1" : ""));
        assert(peer.request_ms >= atomic_load(&ptp_stop_ms) + 150);
        assert(ap2cl_destroy(client));
        assert(atomic_load(&ptp_stops) == 1);
        assert(close(sockets[1]) == 0);
    }
    ptp_fake_shared = false;
    assert(sigaction(SIGUSR1, &previous, NULL) == 0);
    puts("ap2_client teardown after PTP quiet test passed");
}

static void *run_feedback(void *arg)
{
    return ap2cl_feedback(arg) ? arg : NULL;
}

/* An end path that comes in while another one is in its quiet time waits for
 * it: the farewell TEARDOWN of a channel that dies during STOP's quiet time
 * leaves only when that is over, and PTP is stopped once. */
static void test_ptp_quiet_holds_a_second_end_path(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    script_peer_t peer = {
        .fd = sockets[1],
        .methods = {"POST /feedback ", "TEARDOWN rtsp://test/session "},
    };
    pthread_t peer_thread;
    pthread_t feedback;
    assert(pthread_create(&peer_thread, NULL, run_script_peer, &peer) == 0);
    struct ap2cl_s *client = create_ptp_test_client(sockets[0], false);
    ap2cl_test_prime_feedback_misses(client);
    assert(pthread_create(&feedback, NULL, run_feedback, client) == 0);

    /* The unanswered beat kills the channel 2 s after it was sent; STOP
     * comes in shortly before that, so its quiet time is still running. */
    wait_for_request(&peer);
    usleep(1920 * 1000);
    assert(!ap2cl_teardown(client));
    void *answered = &peer;
    assert(pthread_join(feedback, &answered) == 0);
    assert(!answered);
    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.requests == 2);
    assert(atomic_load(&ptp_stops) == 1);
    assert(peer.request_ms >= atomic_load(&ptp_stop_ms) + 150);
    assert(ap2cl_destroy(client));
    assert(close(sockets[1]) == 0);
    puts("ap2_client PTP quiet second end path test passed");
}

typedef struct {
    int fd;
    bool reset;   /* close with a reset instead of an orderly EOF */
} closing_peer_t;

static void *run_closing_peer(void *arg)
{
    closing_peer_t *peer = arg;
    int cseq = 0;
    if (read_rtsp_request_cseq(peer->fd, "POST /feedback ", &cseq)) {
        if (peer->reset) close_with_reset(peer->fd);
        else close(peer->fd);
    }
    return NULL;
}

/* The receiver closing the RTSP connection ends the session as its own
 * choice, whether the audio loop sees it first or an exchange reads it; a
 * reset or a timeout is a failure. */
static void test_native_receiver_closed(void)
{
    /* Seen by the audio loop while the channel is idle. */
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    struct ap2cl_s *client = create_native_test_client();
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    assert(!ap2cl_receiver_closed(client));
    assert(close(sockets[1]) == 0);
    assert(ap2cl_receiver_closed(client));
    /* The closed channel stays closed: no goodbye goes out on it at exit. */
    assert(!ap2cl_control_healthy(client));
    assert(ap2cl_receiver_closed(client));
    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(ap2cl_destroy(client));

    /* Read by an exchange: EOF, then a reset. */
    for (int reset = 0; reset < 2; reset++) {
        uint16_t port = 0;
        int listener = listen_loopback(&port);
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in addr = {
            .sin_family = AF_INET,
            .sin_port = htons(port),
            .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        };
        assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
        closing_peer_t peer = {.fd = accept(listener, NULL, NULL),
                               .reset = reset};
        assert(peer.fd >= 0 && close(listener) == 0);
        pthread_t thread;
        assert(pthread_create(&thread, NULL, run_closing_peer, &peer) == 0);
        client = create_native_test_client();
        ap2cl_test_attach_rtsp_socket(client, fd);

        assert(!ap2cl_feedback(client));
        assert(!ap2cl_control_healthy(client));
        assert(ap2cl_receiver_closed(client) == !reset);

        assert(pthread_join(thread, NULL) == 0);
        ap2cl_test_detach_rtsp_socket(client);
        assert(close(fd) == 0);
        assert(ap2cl_destroy(client));
    }

    /* A reset seen by the audio loop while the channel is idle stays a
     * failure on every later probe, although later reads see EOF. */
    {
        uint16_t port = 0;
        int listener = listen_loopback(&port);
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in addr = {
            .sin_family = AF_INET,
            .sin_port = htons(port),
            .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        };
        assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
        int peer = accept(listener, NULL, NULL);
        assert(peer >= 0 && close(listener) == 0);
        client = create_native_test_client();
        ap2cl_test_attach_rtsp_socket(client, fd);
        assert(!ap2cl_receiver_closed(client));
        close_with_reset(peer);
        wait_readable(fd);
        assert(!ap2cl_receiver_closed(client));
        assert(!ap2cl_receiver_closed(client));
        assert(!ap2cl_control_healthy(client));
        ap2cl_test_detach_rtsp_socket(client);
        assert(close(fd) == 0);
        assert(ap2cl_destroy(client));
    }

    /* A timeout shuts the channel down locally, which must not read as the
     * receiver closing it. */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    client = create_native_test_client();
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    ap2cl_test_prime_feedback_misses(client);
    assert(!ap2cl_feedback(client));
    assert(!ap2cl_control_healthy(client));
    assert(!ap2cl_receiver_closed(client));
    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client receiver closed test passed");
}

typedef struct {
    struct ap2cl_s *client;
    atomic_bool done;
    bool healthy;
} health_check_t;

static void *run_health_check(void *arg)
{
    health_check_t *check = arg;
    check->healthy = ap2cl_control_healthy(check->client);
    atomic_store(&check->done, true);
    return NULL;
}

/* Minimal /info-shaped bplists for the format-table readers.
 * { supportedAudioFormatsExtended: { audioStream: [18, 21] } } */
static const uint8_t INFO_EXTENDED[] = {
    'b','p','l','i','s','t','0','0',
    0xD1, 0x01, 0x02,                       /* root dict */
    0x5F, 0x10, 0x1D,                       /* 29-char key */
    's','u','p','p','o','r','t','e','d','A','u','d','i','o','F','o','r',
    'm','a','t','s','E','x','t','e','n','d','e','d',
    0xD1, 0x03, 0x04,                       /* nested dict */
    0x5B, 'a','u','d','i','o','S','t','r','e','a','m',
    0xA2, 0x05, 0x06,                       /* array of two ints */
    0x10, 18,
    0x10, 21,
    0x08, 0x0B, 0x2B, 0x2E, 0x3A, 0x3D, 0x3F,   /* offset table */
    0, 0, 0, 0, 0, 0, 1, 1,                 /* trailer: ofs/ref sizes */
    0, 0, 0, 0, 0, 0, 0, 7,                 /* num objects */
    0, 0, 0, 0, 0, 0, 0, 0,                 /* top object */
    0, 0, 0, 0, 0, 0, 0, 65,                /* offset-table offset */
};

/* { supportedFormats: { bufferStream: 0x60000 } } */
static const uint8_t INFO_LEGACY[] = {
    'b','p','l','i','s','t','0','0',
    0xD1, 0x01, 0x02,
    0x5F, 0x10, 0x10,
    's','u','p','p','o','r','t','e','d','F','o','r','m','a','t','s',
    0xD1, 0x03, 0x04,
    0x5C, 'b','u','f','f','e','r','S','t','r','e','a','m',
    0x12, 0x00, 0x06, 0x00, 0x00,           /* 4-byte int 0x60000 */
    0x08, 0x0B, 0x1E, 0x21, 0x2E,
    0, 0, 0, 0, 0, 0, 1, 1,
    0, 0, 0, 0, 0, 0, 0, 5,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 51,
};

/* { supportedFormats: { bufferStream: 0x18000e40000 } }, the mask written as a
 * 16-byte integer the way Shairport Sync (libplist) sends it. */
static const uint8_t INFO_LEGACY_WIDE[] = {
    'b','p','l','i','s','t','0','0',
    0xD1, 0x01, 0x02,
    0x5F, 0x10, 0x10,
    's','u','p','p','o','r','t','e','d','F','o','r','m','a','t','s',
    0xD1, 0x03, 0x04,
    0x5C, 'b','u','f','f','e','r','S','t','r','e','a','m',
    0x14,                                   /* 16-byte int */
    0, 0, 0, 0, 0, 0, 0, 0,
    0x00, 0x00, 0x01, 0x80, 0x00, 0xE4, 0x00, 0x00,
    0x08, 0x0B, 0x1E, 0x21, 0x2E,
    0, 0, 0, 0, 0, 0, 1, 1,
    0, 0, 0, 0, 0, 0, 0, 5,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 63,
};

static void test_info_format_tables(void)
{
    uint64_t mask = 0;
    assert(ap2_bplist_find_dict_uint_array_mask(
               INFO_EXTENDED, sizeof(INFO_EXTENDED),
               "supportedAudioFormatsExtended", "audioStream", &mask) == 1);
    assert(mask == ((1ULL << 18) | (1ULL << 21)));
    assert(ap2_bplist_find_dict_uint_array_mask(
               INFO_EXTENDED, sizeof(INFO_EXTENDED),
               "supportedAudioFormatsExtended", "bufferStream", &mask) == 0);

    assert(ap2_bplist_find_dict_uint(
               INFO_LEGACY, sizeof(INFO_LEGACY),
               "supportedFormats", "bufferStream", &mask) == 1);
    assert(mask == 0x60000);
    assert(ap2_bplist_find_dict_uint(
               INFO_LEGACY, sizeof(INFO_LEGACY),
               "supportedFormats", "audioStream", &mask) == 0);
    /* The value is an int, not an array. */
    assert(ap2_bplist_find_dict_uint_array_mask(
               INFO_LEGACY, sizeof(INFO_LEGACY),
               "supportedFormats", "bufferStream", &mask) == 0);

    /* A 16-byte integer is read when its value fits in 64 bits. */
    assert(ap2_bplist_find_dict_uint(
               INFO_LEGACY_WIDE, sizeof(INFO_LEGACY_WIDE),
               "supportedFormats", "bufferStream", &mask) == 1);
    assert(mask == 0x18000e40000ULL);
    uint8_t too_wide[sizeof(INFO_LEGACY_WIDE)];
    memcpy(too_wide, INFO_LEGACY_WIDE, sizeof(too_wide));
    too_wide[47] = 0x01;                    /* high half of the 16-byte int */
    assert(ap2_bplist_find_dict_uint(
               too_wide, sizeof(too_wide),
               "supportedFormats", "bufferStream", &mask) == 0);
    for (size_t len = 0; len < sizeof(INFO_LEGACY_WIDE); len++) {
        assert(ap2_bplist_find_dict_uint(
                   INFO_LEGACY_WIDE, len,
                   "supportedFormats", "bufferStream", &mask) == 0);
    }

    /* Truncated input must fail cleanly at every length, never crash. */
    for (size_t len = 0; len < sizeof(INFO_EXTENDED); len++) {
        assert(ap2_bplist_find_dict_uint_array_mask(
                   INFO_EXTENDED, len,
                   "supportedAudioFormatsExtended", "audioStream", &mask) == 0);
    }
    puts("ap2_bplist /info format-table tests passed");
}

/* Real /feedback response bodies, byte-for-byte as a receiver sends them:
 * { "streams": [] } — the receiver considers no stream active, the signature
 * of one that ACKs everything and renders nothing. */
static const uint8_t FEEDBACK_IDLE[] = {
    'b','p','l','i','s','t','0','0',
    0xD1, 0x01, 0x02,                       /* root dict */
    0x57, 's','t','r','e','a','m','s',      /* 7-char key */
    0xA0,                                   /* empty array */
    0x08, 0x0B, 0x13,                       /* offset table */
    0, 0, 0, 0, 0, 0, 1, 1,                 /* trailer: ofs/ref sizes */
    0, 0, 0, 0, 0, 0, 0, 3,                 /* num objects */
    0, 0, 0, 0, 0, 0, 0, 0,                 /* top object */
    0, 0, 0, 0, 0, 0, 0, 0x14,              /* offset-table offset */
};

/* { "streams": [ { "type": 96 } ] } — one stream is live. */
static const uint8_t FEEDBACK_ACTIVE[] = {
    'b','p','l','i','s','t','0','0',
    0xD1, 0x01, 0x02,
    0x57, 's','t','r','e','a','m','s',
    0xA1, 0x03,                             /* array of one */
    0xD1, 0x04, 0x05,                       /* stream dict */
    0x54, 't','y','p','e',
    0x10, 0x60,                             /* int 96 (realtime) */
    0x08, 0x0B, 0x13, 0x15, 0x18, 0x1D,
    0, 0, 0, 0, 0, 0, 1, 1,
    0, 0, 0, 0, 0, 0, 0, 6,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0x1F,
};

static void test_feedback_stream_counts(void)
{
    size_t streams = 99;
    assert(ap2_bplist_find_array_count(
               FEEDBACK_IDLE, sizeof(FEEDBACK_IDLE), "streams", &streams) == 1);
    assert(streams == 0);
    assert(ap2_bplist_find_array_count(
               FEEDBACK_ACTIVE, sizeof(FEEDBACK_ACTIVE), "streams",
               &streams) == 1);
    assert(streams == 1);

    /* An absent key is "the receiver reports no stream status", which must
     * stay distinct from an empty list; so must a non-array value. */
    assert(ap2_bplist_find_array_count(
               FEEDBACK_IDLE, sizeof(FEEDBACK_IDLE), "stream", &streams) == 0);
    assert(ap2_bplist_find_array_count(
               INFO_LEGACY, sizeof(INFO_LEGACY), "streams", &streams) == 0);
    assert(ap2_bplist_find_array_count(
               INFO_LEGACY, sizeof(INFO_LEGACY), "bufferStream", &streams) == 0);

    /* Truncated input must fail cleanly at every length, never crash. */
    for (size_t len = 0; len < sizeof(FEEDBACK_ACTIVE); len++) {
        assert(ap2_bplist_find_array_count(
                   FEEDBACK_ACTIVE, len, "streams", &streams) == 0);
    }
    puts("ap2_bplist /feedback stream-count tests passed");
}

/* A password-protected receiver keeps its native AirPlay 2 route: the password
 * doubles as the transient pairing secret. Without one it still falls back to
 * the RAOP-compatible flow, and every password-less decision is unchanged. */
static void test_route_with_password(void)
{
    /* features bit 48 (AirPlay 2 + pairing) => "0x0,0x10000" */
    const char *txt = "features=0x0,0x10000 flags=0x4";

    ap2_route_t pw_supplied = ap2_resolve_route(
        AP2_PROTO_AUTO, txt, "true", false, true, 16, false, false, false);
    assert(!pw_supplied.use_raop && pw_supplied.native && pw_supplied.transient);
    assert(strcmp(pw_supplied.reason, "native AP2, password, realtime") == 0);

    ap2_route_t pw_missing = ap2_resolve_route(
        AP2_PROTO_AUTO, txt, "true", false, false, 16, false, false, false);
    assert(!pw_missing.use_raop && !pw_missing.native);

    /* No password advertised: the plain transient route, password or not. */
    ap2_route_t no_flag = ap2_resolve_route(
        AP2_PROTO_AUTO, txt, NULL, false, false, 16, false, false, false);
    assert(no_flag.native && no_flag.transient);
    assert(strcmp(no_flag.reason, "native AP2, transient, realtime") == 0);

    /* A PIN or legacy-pairing flag still wins over a supplied password. */
    ap2_route_t pin_required = ap2_resolve_route(
        AP2_PROTO_AUTO, "features=0x0,0x10000 flags=0x8", "true", false, true,
        16, false, false, false);
    assert(!pin_required.native);

    /* Stored credentials keep pair-verify, whatever the password says. */
    ap2_route_t with_creds = ap2_resolve_route(
        AP2_PROTO_AUTO, txt, "true", true, true, 16, false, false, false);
    assert(with_creds.native && !with_creds.transient);
    assert(strcmp(with_creds.reason, "native AP2, pair-verify, realtime") == 0);

    /* A device that is not AirPlay 2 at all stays on legacy RAOP. */
    ap2_route_t legacy = ap2_resolve_route(
        AP2_PROTO_AUTO, "features=0x0,0x0", "true", false, true, 16, false,
        false, false);
    assert(legacy.use_raop);
    puts("ap2_client route password selection tests passed");
}

/* Buffered (type 103) auto-selects on a native PTP route when the receiver
 * advertises SupportsBufferedAudio (bit 40); --buffered forces it there, and
 * CLIAIRPLAY_BUFFERED overrides both ways. The deny-list ships empty — adding
 * an entry must consciously update the pins here. */
/* Every receiver is served our clock, so nothing is followed from connect. A
 * HomePod on HomePod OS 27 or newer — standalone, stereo pair or Apple TV
 * group member alike — and a HomeView on OS 27 or newer get the fallback to
 * their own clock; any other receiver, and one whose OS version cannot be
 * read, gets none.
 * CLIAIRPLAY_PTP_FOLLOW overrides both ways. */
static void test_follow_policy_resolution(void)
{
    unsetenv("CLIAIRPLAY_PTP_FOLLOW");
    const char *standalone =
        "acl=0 deviceid=02:00:00:00:00:01 features=0x4A7FCA00,0x3C354BD0 flags=0x98404 "
        "gid=11111111-1111-1111-1111-111111111111+22222222-2222-2222-2222-222222222222 "
        "igl=1 gcgl=1 model=AudioAccessory1,1 protovers=1.1 "
        "pi=33333333-3333-3333-3333-333333333333 srcvers=980.77.2 osvers=27.0";
    const char *tv_member =
        "features=0x4A7FCA00,0x3C354BD0 flags=0xb8c04 gid=44444444-4444-4444-4444-444444444444 "
        "igl=0 gpn=Living Room gcgl=1 pgid=44444444-4444-4444-4444-444444444444 pgcgl=1 "
        "model=AudioAccessory5,1 osvers=27.0";
    const char *stereo_pair =
        "features=0x4A7FCA00,0x3C354BD0 gid=55555555-5555-5555-5555-555555555555 igl=1 "
        "gcgl=1 tsid=66666666-6666-6666-6666-666666666666 model=AudioAccessory5,1 osvers=27.0";
    static const char sonos[] = "features=0x445F8A00,0x1C340 igl=1 model=Sonos One";
    const struct {
        const char *txt;
        const char *am;
        ap2_follow_policy_t policy;
    } rules[] = {
        {standalone, NULL, AP2_FOLLOW_FALLBACK},
        {"igl=1 model=AudioAccessory6,1 osvers=27.1", NULL, AP2_FOLLOW_FALLBACK},
        {"igl=1 model=AudioAccessory11,1 osvers=27.2", NULL, AP2_FOLLOW_FALLBACK},
        {"igl=1 model=AudioAccessory11,1 osvers=28.0", NULL, AP2_FOLLOW_FALLBACK},
        {stereo_pair, NULL, AP2_FOLLOW_FALLBACK},
        {tv_member, NULL, AP2_FOLLOW_FALLBACK},
        /* am= carries the model on _raop, where the OS version is ov=. */
        {"igl=1 osvers=27.0", "AudioAccessory1,1", AP2_FOLLOW_FALLBACK},
        {"ov=27.2", "AudioAccessory11,1", AP2_FOLLOW_FALLBACK},
        /* srcvers (980.x = OS 27) covers a receiver that omits osvers, and
         * osvers wins when the two disagree. */
        {"igl=1 model=AudioAccessory1,1 srcvers=980.77.2", NULL, AP2_FOLLOW_FALLBACK},
        {"igl=1 model=AudioAccessory1,1 osvers=26.6 srcvers=980.0", NULL, AP2_FOLLOW_NEVER},
        {"igl=1 gcgl=1 model=AudioAccessory5,1 srcvers=960.13.1 osvers=26.6", NULL,
         AP2_FOLLOW_NEVER},
        /* An unknown OS version is treated as pre-27. */
        {"igl=1 model=AudioAccessory1,1", NULL, AP2_FOLLOW_NEVER},
        {NULL, "AudioAccessory1,1", AP2_FOLLOW_NEVER},
        {"model=AppleTV14,1 osvers=27.2", NULL, AP2_FOLLOW_NEVER},
        {"igl=1 model=HomeAccessory17,1 osvers=27.2 srcvers=1010.13.1", NULL,
         AP2_FOLLOW_FALLBACK},
        {"model=HomeAccessory17,1 osvers=26.6", NULL, AP2_FOLLOW_NEVER},
        {sonos, NULL, AP2_FOLLOW_NEVER},
        {NULL, NULL, AP2_FOLLOW_NEVER},
    };
    const size_t count = sizeof(rules) / sizeof(rules[0]);
    for (size_t i = 0; i < count; i++)
        assert(ap2_follow_policy(rules[i].txt, rules[i].am) == rules[i].policy);

    /* The override bypasses model and version, in both directions. */
    setenv("CLIAIRPLAY_PTP_FOLLOW", "0", 1);
    for (size_t i = 0; i < count; i++)
        assert(ap2_follow_policy(rules[i].txt, rules[i].am) == AP2_FOLLOW_NEVER);
    setenv("CLIAIRPLAY_PTP_FOLLOW", "1", 1);
    for (size_t i = 0; i < count; i++)
        assert(ap2_follow_policy(rules[i].txt, rules[i].am) == AP2_FOLLOW_ALWAYS);
    unsetenv("CLIAIRPLAY_PTP_FOLLOW");
    puts("ap2_client follow policy resolution tests passed");
}

static size_t count_bytes(const uint8_t *data, int len, const char *needle)
{
    size_t n = 0, nl = strlen(needle);
    for (int i = 0; i + (int)nl <= len; i++)
        if (memcmp(data + i, needle, nl) == 0) n++;
    return n;
}

static void test_setpeers_body(void)
{
    const uint64_t clock_id = 0xA1B2C3D4E5F60718ULL;
    uint8_t *body = NULL;
    int len = 0;
    uint64_t v = 0;
    size_t n = 0;

    /* An Apple or followed receiver: SETPEERSX with one timing-peer dict per member,
     * only ours naming a clock. The writer keeps a key per dict, so counting
     * key bytes counts the dicts that carry it. */
    const char *method = ap2_build_setpeers(true, "PEER-ID", clock_id, "10.0.0.2", "10.0.0.9",
                                            &body, &len);
    assert(strcmp(method, "SETPEERSX") == 0);
    assert(body && len > 0);
    assert(ap2_bplist_find_uint(body, (size_t)len, "ClockID", &v) && v == clock_id);
    assert(ap2_bplist_find_array_count(body, (size_t)len, "Addresses", &n) && n == 1);
    assert(count_bytes(body, len, "Addresses") == 2);
    assert(count_bytes(body, len, "ClockID") == 1);
    assert(count_bytes(body, len, "PEER-ID") == 1);
    assert(count_bytes(body, len, "10.0.0.2") == 1 && count_bytes(body, len, "10.0.0.9") == 1);
    free(body);

    /* A third-party receiver: the bare SETPEERS array of the two addresses. */
    method = ap2_build_setpeers(false, "PEER-ID", clock_id, "10.0.0.2", "10.0.0.9", &body, &len);
    assert(strcmp(method, "SETPEERS") == 0);
    assert(body && len > 0);
    assert(!ap2_bplist_find_uint(body, (size_t)len, "ClockID", &v));
    assert(count_bytes(body, len, "Addresses") == 0);
    assert(count_bytes(body, len, "10.0.0.2") == 1 && count_bytes(body, len, "10.0.0.9") == 1);
    free(body);
    puts("ap2_client setpeers body tests passed");
}

/* Forced timing and the forced compat flow: NTP-forced routes drop PTP (and
 * with it any buffered eligibility) even on receivers that advertise both
 * bits, and an explicit airplay2-compat preference outranks every native
 * selector. */
static void test_forced_timing_and_compat_route(void)
{
    unsetenv("CLIAIRPLAY_BUFFERED");
    const char *linkplay = "features=0x445F8A00,0x1C340";

    /* (ptp_forced=true, ptp_enabled=false) = --timing ntp. */
    ap2_route_t ntp = ap2_resolve_route(AP2_PROTO_AIRPLAY2, linkplay, NULL,
                                        false, false, 16, false, true, false);
    assert(ntp.native && !ntp.ptp);
    assert(!ap2_buffered_route(&ntp, linkplay, NULL, false));
    assert(!ap2_buffered_route(&ntp, linkplay, NULL, true));

    /* Auto timing still follows the SupportsPTP bit. */
    ap2_route_t auto_t = ap2_resolve_route(AP2_PROTO_AIRPLAY2, linkplay, NULL,
                                           false, false, 16, false, false,
                                           false);
    assert(auto_t.ptp);

    /* Forced compat beats a pairable device's native selection, and pulls a
     * legacy-featured device onto AirPlay 2 rather than plain RAOP. */
    ap2_route_t compat = ap2_resolve_route(AP2_PROTO_AIRPLAY2_COMPAT, linkplay,
                                           NULL, false, false, 16, false,
                                           false, false);
    assert(!compat.use_raop && !compat.native);
    assert(strcmp(compat.reason, "AirPlay 2 (RAOP-compat, forced)") == 0);
    ap2_route_t compat_legacy = ap2_resolve_route(AP2_PROTO_AIRPLAY2_COMPAT,
                                                  "features=0x0,0x0", NULL,
                                                  false, false, 16, false,
                                                  false, false);
    assert(!compat_legacy.use_raop && !compat_legacy.native);

    puts("ap2_client forced timing and compat route tests passed");
}

static void test_buffered_route_resolution(void)
{
    unsetenv("CLIAIRPLAY_BUFFERED");

    /* LinkPlay-class TXT: bits 40 (buffered) + 41 (PTP) + pairing. */
    const char *linkplay = "features=0x445F8A00,0x1C340";
    ap2_route_t r = ap2_resolve_route(AP2_PROTO_AUTO, linkplay, NULL, false,
                                      false, 16, false, false, false);
    assert(r.native && r.ptp);
    assert(ap2_buffered_route(&r, linkplay, NULL, false));

    /* The kill switch outranks auto and force alike; =1 forces it on. */
    setenv("CLIAIRPLAY_BUFFERED", "0", 1);
    assert(!ap2_buffered_route(&r, linkplay, NULL, false));
    assert(!ap2_buffered_route(&r, linkplay, NULL, true));
    setenv("CLIAIRPLAY_BUFFERED", "1", 1);
    const char *no_bit40 = "features=0x445F8A00,0x10200";
    ap2_route_t plain = ap2_resolve_route(AP2_PROTO_AUTO, no_bit40, NULL,
                                          false, false, 16, false, false,
                                          false);
    assert(plain.native && plain.ptp);
    assert(ap2_buffered_route(&plain, no_bit40, NULL, false));
    unsetenv("CLIAIRPLAY_BUFFERED");

    /* Without the bit, auto stays realtime; --buffered still forces. */
    assert(!ap2_buffered_route(&plain, no_bit40, NULL, false));
    assert(ap2_buffered_route(&plain, no_bit40, NULL, true));

    /* Bit 40 without PTP (bit 41) cannot anchor: never buffered. */
    const char *no_ptp = "features=0x445F8A00,0x10100";
    ap2_route_t unanchored = ap2_resolve_route(AP2_PROTO_AUTO, no_ptp, NULL,
                                               false, false, 16, false, false,
                                               false);
    assert(unanchored.native && !unanchored.ptp);
    assert(!ap2_buffered_route(&unanchored, no_ptp, NULL, true));

    /* A RAOP route carries no buffered stream, forced or not. */
    ap2_route_t raop = ap2_resolve_route(AP2_PROTO_AUTO, "features=0x0,0x0",
                                         NULL, false, false, 16, false, false,
                                         false);
    assert(raop.use_raop);
    assert(!ap2_buffered_route(&raop, "features=0x0,0x0", NULL, true));

    /* Fleet pins: third-party bit-40 classes auto-route buffered; Apple
     * models never do (hardware-measured: an Apple TV ACKs the type-103
     * SETUP but never probes our clock, so its anchor can never clear —
     * they keep the ear-validated realtime splice lane). --buffered still
     * forces them on for experiments. */
    const char *atv = "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE";
    ap2_route_t atv_route = ap2_resolve_route(AP2_PROTO_AUTO, atv, NULL, true,
                                              false, 16, false, false, false);
    assert(!ap2_buffered_route(&atv_route, atv, NULL, false));
    assert(ap2_buffered_route(&atv_route, atv, NULL, true));
    assert(!ap2_buffered_route(&atv_route, NULL, "AudioAccessory5,1", false));
    /* Paired HomeView (flags bit 0x200 blocks a transient native route). */
    const char *homeview =
        "model=HomeAccessory17,1 features=0x4A7FDFD5,0x3C177FDE flags=0x120604 "
        "osvers=27.2 srcvers=1010.13.1";
    ap2_route_t hv_route = ap2_resolve_route(AP2_PROTO_AUTO, homeview, NULL,
                                             true, false, 16, false, false,
                                             false);
    assert(hv_route.native && hv_route.ptp);
    assert(!ap2_buffered_route(&hv_route, homeview, NULL, false));
    assert(ap2_buffered_route(&hv_route, homeview, NULL, true));
    const char *sonos = "model=Era 100 features=0x445F8A00,0x801C340";
    ap2_route_t sonos_route = ap2_resolve_route(AP2_PROTO_AUTO, sonos, NULL,
                                                false, false, 16, false,
                                                false, false);
    assert(ap2_buffered_route(&sonos_route, sonos, NULL, false));

    puts("ap2_client buffered route resolution tests passed");
}

/* A 401/403 is classified from what we actually presented, because the two
 * verdicts send the caller to different remedies: AUTH_REQUIRED becomes MA's
 * "password required" prompt, AUTH_FAILED tells the user to fix the secret.
 * Stored HAP credentials count as a presented secret — a receiver that rotated
 * them (tvOS re-pairing) rejects pair-verify, and prompting for a password the
 * device never had leaves the user with nothing to enter. */
static void test_auth_error_kind(void)
{
    ap2_device_info_t device = {
        .name = "auth kind test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    /* Only credentials of the exact HAP length are stored by ap2cl_create. */
    char creds[192 + 1]; /* 192-hex HAP credential + NUL */
    memset(creds, 'a', sizeof(creds) - 1);
    creds[sizeof(creds) - 1] = '\0';

    struct ap2cl_s *bare = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(bare);
    assert(ap2cl_test_auth_error_kind(bare) == AP2_CONNECT_ERROR_AUTH_REQUIRED);
    assert(ap2cl_destroy(bare));

    /* An empty password is no password: it is stored but can never be
     * presented, so the "supply one" verdict still stands. */
    struct ap2cl_s *empty = ap2cl_create(
        &device, &format, NULL, "", NULL, NULL, 2000, 100);
    assert(empty);
    assert(ap2cl_test_auth_error_kind(empty) == AP2_CONNECT_ERROR_AUTH_REQUIRED);
    assert(ap2cl_destroy(empty));

    struct ap2cl_s *with_password = ap2cl_create(
        &device, &format, NULL, "device-password", NULL, NULL, 2000, 100);
    assert(with_password);
    assert(ap2cl_test_auth_error_kind(with_password) ==
           AP2_CONNECT_ERROR_AUTH_FAILED);
    assert(ap2cl_destroy(with_password));

    /* Credentials present, no password: revoked pairing, not a missing one. */
    struct ap2cl_s *with_creds = ap2cl_create(
        &device, &format, creds, NULL, NULL, NULL, 2000, 100);
    assert(with_creds);
    assert(ap2cl_test_auth_error_kind(with_creds) ==
           AP2_CONNECT_ERROR_AUTH_FAILED);
    assert(ap2cl_destroy(with_creds));

    struct ap2cl_s *both = ap2cl_create(
        &device, &format, creds, "device-password", NULL, NULL, 2000, 100);
    assert(both);
    assert(ap2cl_test_auth_error_kind(both) == AP2_CONNECT_ERROR_AUTH_FAILED);
    assert(ap2cl_destroy(both));

    puts("ap2_client auth error classification tests passed");
}

/* A pair-verify reply without a body fails cleanly, short or long, and keeps
 * its error category: a protocol error after a 200, a rejection otherwise. */
static const char *test_no_pin(void *arg)
{
    (void)arg;
    return NULL;
}

/* Run a PIN pair-setup that the device cuts short and assert that only its
 * /pair-pin-start request names the sender, as expected_header. */
static void assert_pair_pin_start_header(const char *client_name,
                                         const char *expected_header)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    const char reply[] = "RTSP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n";
    assert(write(sockets[1], reply, sizeof(reply) - 1) == (ssize_t)(sizeof(reply) - 1));
    assert(shutdown(sockets[1], SHUT_WR) == 0);

    struct ap2_hap_ctx *hap = ap2_hap_create(NULL);
    assert(hap);
    const uint8_t client_id[] = "0123456789ABCDEF";
    ap2_hap_set_client_id(hap, client_id, 16);
    char creds[193];
    assert(!ap2_hap_pair_setup_pin(hap, sockets[0], client_name, test_no_pin, NULL, creds));
    ap2_hap_destroy(hap);
    close(sockets[0]);

    char sent[4096];
    ssize_t n = read(sockets[1], sent, sizeof(sent) - 1);
    assert(n > 0);
    sent[n] = '\0';
    close(sockets[1]);
    char *setup = strstr(sent, "POST /pair-setup ");
    assert(strncmp(sent, "POST /pair-pin-start ", 21) == 0 && setup);
    char *name = strstr(sent, expected_header);
    assert(name && name < setup);
    assert(!strstr(setup, "X-Apple-Client-Name"));
}

/* The PIN request names the sender (OS 27 receivers show no code otherwise):
 * the caller's client name, or the default when it gives none. The pair-setup
 * steps that follow do not. */
static void test_pair_pin_start_names_the_client(void)
{
    assert_pair_pin_start_header("Test Sender", "X-Apple-Client-Name: Test Sender\r\n");
    assert_pair_pin_start_header(NULL, "X-Apple-Client-Name: AirPlay\r\n");
    assert_pair_pin_start_header("", "X-Apple-Client-Name: AirPlay\r\n");
    puts("ap2_hap pair-pin-start client name tests passed");
}

static void test_pair_verify_headers_only_reply(void)
{
    char creds[192 + 1]; /* 192-hex HAP credential + NUL */
    memset(creds, 'a', sizeof(creds) - 1);
    creds[sizeof(creds) - 1] = '\0';

    static const struct {
        const char *status_line;
        int len;
        ap2_hap_result_t result;
        int http_status;
    } cases[] = {
        { "RTSP/1.0 200 OK", 64, AP2_HAP_ERR_PROTOCOL, 0 },
        { "RTSP/1.0 200 OK", 512, AP2_HAP_ERR_PROTOCOL, 0 },
        { "RTSP/1.0 403 Forbidden", 512, AP2_HAP_ERR_AUTH, 403 },
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        int sockets[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
        /* A status line and one long header, never the blank line ending them. */
        char reply[512];
        int len = cases[c].len;
        int n = snprintf(reply, sizeof(reply), "%s\r\nX-Pad: ", cases[c].status_line);
        memset(reply + n, 'x', (size_t)(len - n));
        assert(write(sockets[1], reply, (size_t)len) == len);

        struct ap2_hap_ctx *hap = ap2_hap_create(creds);
        assert(hap);
        ap2_hap_error_t err;
        assert(!ap2_hap_pair_verify(hap, sockets[0], &err));
        assert(err.result == cases[c].result);
        assert(err.http_status == cases[c].http_status);
        ap2_hap_destroy(hap);
        close(sockets[0]);
        close(sockets[1]);
    }

    puts("ap2_hap pair-verify headers-only reply tests passed");
}

/* One transient pair-setup leg as the fake receiver plays it: m2_tag 0 sends a
 * valid SRP challenge, then M4 carries m4_tag. */
typedef struct {
    uint8_t m2_tag;
    uint8_t m4_tag;
} pair_leg_t;

typedef struct {
    int listener;
    int leg_count;
    pair_leg_t legs[2];
} pair_peer_t;

/* Read one request (headers plus Content-Length body); 0 once the peer closed. */
static int read_pair_request(int fd, char *buf, int size)
{
    int total = 0;
    while (total < size - 1) {
        buf[total] = '\0';
        char *end = strstr(buf, "\r\n\r\n");
        if (end) {
            char *clh = strstr(buf, "Content-Length:");
            int body = clh ? atoi(clh + 15) : 0;
            if (total >= (int)(end - buf) + 4 + body) return total;
        }
        ssize_t n = read(fd, buf + total, (size_t)(size - 1 - total));
        if (n <= 0) return 0;
        total += (int)n;
    }
    return 0;
}

/* A receiver that answers /info and turns each connection into one pairing
 * leg, so ap2cl_connect() runs its real pairing ladder against it. */
static void *run_pair_peer(void *arg)
{
    pair_peer_t *peer = arg;
    for (int leg = 0; leg < peer->leg_count; leg++) {
        struct pollfd pfd = {.fd = peer->listener, .events = POLLIN};
        if (poll(&pfd, 1, 5000) != 1) break;
        int fd = accept(peer->listener, NULL, NULL);
        assert(fd >= 0);
        struct timeval tv = {.tv_sec = 5};
        assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
        char req[4096];
        while (read_pair_request(fd, req, sizeof(req)) > 0) {
            char *cseq_hdr = strstr(req, "CSeq:");
            int cseq = cseq_hdr ? atoi(cseq_hdr + 5) : 0;
            uint8_t body[64];
            int body_len = 0;
            if (strncmp(req, "POST /pair-setup ", 17) == 0) {
                const pair_leg_t *l = &peer->legs[leg];
                bool m4 = strstr(req, "CSeq: 2\r\n") != NULL;
                uint8_t tag = m4 ? l->m4_tag : l->m2_tag;
                body[body_len++] = 0x06; /* state */
                body[body_len++] = 1;
                body[body_len++] = m4 ? 4 : 2;
                if (tag) {
                    body[body_len++] = 0x07; /* error */
                    body[body_len++] = 1;
                    body[body_len++] = tag;
                } else {
                    body[body_len++] = 0x02; /* salt */
                    body[body_len++] = 16;
                    memset(body + body_len, 0x5a, 16);
                    body_len += 16;
                    body[body_len++] = 0x03; /* SRP public key B = 2 */
                    body[body_len++] = 1;
                    body[body_len++] = 2;
                }
            }
            char head[128];
            int head_len = snprintf(head, sizeof(head),
                                    "RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
                                    "Content-Length: %d\r\n\r\n", cseq, body_len);
            assert(write(fd, head, (size_t)head_len) == head_len);
            if (body_len)
                assert(write(fd, body, (size_t)body_len) == body_len);
        }
        close(fd);
    }
    return NULL;
}

/* A receiver in backoff or busy judged no secret, so it must not surface as
 * auth_required/auth_failed. */
static void test_pairing_refusal_is_not_auth(void)
{
    static const struct {
        const char *password;
        int leg_count;
        pair_leg_t legs[2];
        ap2_connect_error_t kind;
    } cases[] = {
        { NULL, 1, { { 3, 0 } }, AP2_CONNECT_ERROR_PAIRING_REFUSED },
        { NULL, 1, { { 0, 7 } }, AP2_CONNECT_ERROR_PAIRING_REFUSED },
        { NULL, 1, { { 2, 0 } }, AP2_CONNECT_ERROR_AUTH_REQUIRED },
        { NULL, 1, { { 0, 2 } }, AP2_CONNECT_ERROR_AUTH_REQUIRED },
        /* The password leg was rejected, so a refused fallback still reports it. */
        { "pw", 2, { { 0, 2 }, { 3, 0 } }, AP2_CONNECT_ERROR_AUTH_FAILED },
        /* A refused password leg ends the attempt without a fallback leg. */
        { "pw", 1, { { 3, 0 } }, AP2_CONNECT_ERROR_PAIRING_REFUSED },
        { "pw", 2, { { 0, 2 }, { 2, 0 } }, AP2_CONNECT_ERROR_AUTH_FAILED },
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        uint16_t port = 0;
        pair_peer_t peer = {
            .listener = listen_loopback(&port),
            .leg_count = cases[c].leg_count,
        };
        memcpy(peer.legs, cases[c].legs, sizeof(peer.legs));
        pthread_t thread;
        assert(pthread_create(&thread, NULL, run_pair_peer, &peer) == 0);

        ap2_device_info_t device = {
            .name = "pairing refusal test",
            .address = "127.0.0.1",
            .port = port,
        };
        struct ap2cl_s *client = ap2cl_create(
            &device, &format, NULL, cases[c].password, NULL, NULL, 2000, 100);
        assert(client);
        ap2cl_force_native(client);
        assert(!ap2cl_connect(client));
        int http = -1;
        const char *detail = NULL;
        assert(ap2cl_connect_error(client, &http, &detail) == cases[c].kind);
        assert(http == 0);
        if (cases[c].kind == AP2_CONNECT_ERROR_PAIRING_REFUSED)
            assert(strstr(detail, "refused the pairing attempt"));
        assert(ap2cl_destroy(client));
        assert(pthread_join(thread, NULL) == 0);
        struct pollfd extra = {.fd = peer.listener, .events = POLLIN};
        assert(poll(&extra, 1, 0) == 0);
        assert(close(peer.listener) == 0);
    }
    puts("ap2_client pairing refusal classification tests passed");
}

/* Members given one group UUID announce exactly that one on every connect;
 * without it each connect draws its own, and a malformed one is refused. */
static void test_group_uuid(void)
{
    ap2_device_info_t device = {.name = "test", .address = "127.0.0.1", .port = 7000};
    ap2_audio_format_t format = {.sample_rate = 44100, .bit_depth = 16, .channels = 2};
    struct ap2cl_s *client = ap2cl_create(&device, &format, NULL, NULL, NULL, NULL, 0, 50);
    assert(client);

    char first[40];
    snprintf(first, sizeof(first), "%s", ap2cl_test_resolve_group_uuid(client));
    assert(strlen(first) == 36);
    assert(strcmp(first, ap2cl_test_resolve_group_uuid(client)) != 0);

    static const char *const bad[] = {
        "", "group", "0A1B2C3D-0000-4000-8000-00112233445",
        "0A1B2C3D-0000-4000-8000-0011223344556", "0A1B2C3D-0000-4000-8000-00112233445G",
        "0A1B2C3D00000-4000-8000-001122334455",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        assert(!ap2_group_uuid_valid(bad[i]));
        ap2cl_set_group_uuid(client, bad[i]);
    }
    assert(!ap2_group_uuid_valid(NULL));
    ap2cl_set_group_uuid(client, NULL);
    snprintf(first, sizeof(first), "%s", ap2cl_test_resolve_group_uuid(client));
    assert(strcmp(first, ap2cl_test_resolve_group_uuid(client)) != 0);

    static const char shared[] = "0A1B2C3D-0000-4000-8000-0011223344FF";
    ap2cl_set_group_uuid(client, "0a1b2c3d-0000-4000-8000-0011223344ff");
    assert(strcmp(ap2cl_test_resolve_group_uuid(client), shared) == 0);
    assert(strcmp(ap2cl_test_resolve_group_uuid(client), shared) == 0);
    assert(ap2cl_destroy(client));
}

/* Never declare the HomePod relay when its MediaRemote service is disabled,
 * and keep the default SETUP of untested receiver classes unchanged. */
static void test_control_relay_eligibility(void)
{
    assert(unsetenv("CLIAIRPLAY_CONTROL_RELAY") == 0);
    assert(unsetenv("CLIAIRPLAY_MRP") == 0);
    assert(ap2cl_test_control_relay_enabled("model=AudioAccessory5,1", NULL, false));
    assert(ap2cl_test_control_relay_enabled(
        "features=0x0 model=AudioAccessory5,1 osvers=27.2", NULL, false));
    assert(ap2cl_test_control_relay_enabled(NULL, "AudioAccessory1,1", false));
    /* Other receivers and missing discovery data retain their old SETUP. */
    assert(!ap2cl_test_control_relay_enabled("model=AppleTV11,1", NULL, false));
    /* an Apple TV gets it as a member of a group only, a third party never */
    assert(ap2cl_test_control_relay_enabled("model=AppleTV11,1", NULL, true));
    assert(ap2cl_test_control_relay_enabled("model=AudioAccessory5,1", NULL, true));
    assert(!ap2cl_test_control_relay_enabled("model=Sonos", NULL, true));
    assert(!ap2cl_test_control_relay_enabled("model=Sonos", NULL, false));
    assert(!ap2cl_test_control_relay_enabled(NULL, NULL, false));
    assert(!ap2cl_test_control_relay_enabled("othermodel=AudioAccessory5,1", NULL, false));
    assert(setenv("CLIAIRPLAY_CONTROL_RELAY", "0", 1) == 0);
    assert(!ap2cl_test_control_relay_enabled("model=AppleTV11,1", NULL, true));
    assert(!ap2cl_test_control_relay_enabled("model=AudioAccessory5,1", NULL, false));
    assert(setenv("CLIAIRPLAY_CONTROL_RELAY", "1", 1) == 0);
    assert(ap2cl_test_control_relay_enabled("model=AudioAccessory5,1", NULL, false));
    assert(!ap2cl_test_control_relay_enabled("model=Sonos", NULL, false));
    assert(setenv("CLIAIRPLAY_MRP", "0", 1) == 0);
    assert(!ap2cl_test_control_relay_enabled("model=AudioAccessory5,1", NULL, false));
    assert(unsetenv("CLIAIRPLAY_CONTROL_RELAY") == 0);
    assert(unsetenv("CLIAIRPLAY_MRP") == 0);
    puts("ap2_client HomePod control relay eligibility tests passed");
}

/* Both MediaRemote toggles parse their value, so the spellings a user reaches
 * for to switch something off do that from either default — the /command path
 * that ships on, and the type-130 channel that ships off. */
static void test_env_toggle_parsing(void)
{
    static const char *const off[] = { "0", "false", "off" };
    static const char *const on[] = { "1", "yes", "" };

    /* Unset keeps each toggle's own default: /command on, type-130 off. */
    assert(unsetenv("CLIAIRPLAY_MRP") == 0);
    assert(unsetenv("CLIAIRPLAY_MRP_TYPE130") == 0);
    assert(ap2cl_test_env_enabled("CLIAIRPLAY_MRP", true));
    assert(!ap2cl_test_mrp_type130_enabled());

    for (size_t i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
        assert(setenv("CLIAIRPLAY_MRP", off[i], 1) == 0);
        assert(setenv("CLIAIRPLAY_MRP_TYPE130", off[i], 1) == 0);
        assert(!ap2cl_test_env_enabled("CLIAIRPLAY_MRP", true));
        assert(!ap2cl_test_mrp_type130_enabled());
    }
    /* The documented CLIAIRPLAY_MRP_TYPE130=1 spelling enables (DESIGN.md §8),
     * and no other value is read as off. */
    for (size_t i = 0; i < sizeof(on) / sizeof(on[0]); i++) {
        assert(setenv("CLIAIRPLAY_MRP", on[i], 1) == 0);
        assert(setenv("CLIAIRPLAY_MRP_TYPE130", on[i], 1) == 0);
        assert(ap2cl_test_env_enabled("CLIAIRPLAY_MRP", true));
        assert(ap2cl_test_mrp_type130_enabled());
    }
    assert(unsetenv("CLIAIRPLAY_MRP") == 0);
    assert(unsetenv("CLIAIRPLAY_MRP_TYPE130") == 0);
    puts("ap2_client env toggle parsing tests passed");
}

/* The splice timeline is the default for every native session; the deny-list
 * (classic flush + re-anchor fallback) ships empty. The 2026-07-31 fleet A/B
 * cleared the third-party park on the splice mechanism — adding a deny entry
 * must consciously update this pin. */
static void test_splice_default_resolution(void)
{
    /* Apple receivers (the mechanism is REQUIRED there). */
    assert(ap2cl_test_splice_default(
        "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE", NULL));
    assert(ap2cl_test_splice_default(NULL, "AudioAccessory5,1"));
    /* Third-party receivers stay on the default. */
    assert(ap2cl_test_splice_default(
        "model=Era 100 features=0x445F8A00,0x801C340", NULL));
    assert(ap2cl_test_splice_default(
        "model=WiiM Pro Receiver features=0x445F8A00,0x1C340", NULL));
    assert(ap2cl_test_splice_default(
        "model=HW-LS60D features=0xC05F8A00,0x1C340", NULL));
    assert(ap2cl_test_splice_default(NULL, "Era 100"));
    /* No TXT at all still defaults to the splice timeline. */
    assert(ap2cl_test_splice_default(NULL, NULL));
    puts("ap2_client splice default resolution tests passed");
}

static void test_rtp_ssrc(void)
{
    ap2_audio_format_t f44_16 = {.sample_rate = 44100, .bit_depth = 16, .channels = 2};
    ap2_audio_format_t f44_24 = {.sample_rate = 44100, .bit_depth = 24, .channels = 2};
    ap2_audio_format_t f48_16 = {.sample_rate = 48000, .bit_depth = 16, .channels = 2};
    ap2_audio_format_t f48_24 = {.sample_rate = 48000, .bit_depth = 24, .channels = 2};
    /* Buffered PTP audio carries the format code. */
    assert(ap2cl_test_rtp_ssrc(true, true, 77, &f44_16) == 0x12000000u);
    assert(ap2cl_test_rtp_ssrc(true, true, 77, &f44_24) == 0x13000000u);
    assert(ap2cl_test_rtp_ssrc(true, true, 77, &f48_16) == 0x14000000u);
    assert(ap2cl_test_rtp_ssrc(true, true, 77, &f48_24) == 0x15000000u);
    /* Realtime PTP stays 0, NTP keeps the session id. */
    assert(ap2cl_test_rtp_ssrc(true, false, 77, &f48_24) == 0);
    assert(ap2cl_test_rtp_ssrc(false, false, 77, &f48_24) == 77);
    assert(ap2cl_test_rtp_ssrc(false, true, 77, &f48_24) == 77);
    puts("ap2_client RTP SSRC tests passed");
}

/* The splice timeline never sends a flush verb and never rebases: the
 * warm boundary is a forward-only stamp skip on one immutable anchor line.
 * The RTSP socket must stay silent across flush + standby, and resume must
 * keep the sequence/timestamp relation contiguous. */
static void test_splice_timeline_warm_path(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    assert(fcntl(sockets[1], F_SETFL, O_NONBLOCK) == 0);

    ap2_device_info_t device = {
        .name = "splice test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    ap2cl_test_set_splice(client, true);
    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);
    ap2cl_test_set_first_packet(client, false);
    ap2cl_test_set_anchor_valid(client, true);

    uint64_t head_before = ap2cl_test_head_ts(client);
    uint32_t rtp_before = ap2cl_test_rtp_timestamp(client);

    /* Warm seek: flush keeps the receiver queue and the anchor line... */
    assert(ap2cl_flush(client));
    assert(ap2cl_test_anchor_valid(client));
    /* ...and resume never touches the stamps (a jump is an audible noise
     * burst): the gap to a future commanded instant becomes silence padding
     * the audio loop sends as ordinary contiguous chunks. */
    uint64_t start_ms = ((uint64_t)time(NULL) + 3) * 1000ULL;
    assert(ap2cl_resume(client, start_ms, NULL) == AP2_COMMIT_OK);
    assert(ap2cl_state(client) == AP2_STREAMING);
    assert(ap2cl_test_anchor_valid(client));
    assert(!ap2cl_test_first_packet(client));
    assert(ap2cl_test_head_ts(client) == head_before);
    assert(ap2cl_test_rtp_timestamp(client) == rtp_before);
    /* ~3 s to the commanded instant at 44.1 kHz, minus the queued head. */
    uint32_t pad = ap2cl_splice_pad_frames(client);
    assert(pad > 44100 && pad < 4 * 44100);
    ap2cl_splice_pad_consume(client, pad);
    assert(ap2cl_splice_pad_frames(client) == 0);

    /* Park: no flush verb either, and the client stays ARMED — a queue
     * underrun while the session stays armed is itself an audible noise
     * trigger on Apple receivers (the pop at a group pause press, which
     * parks members through standby), so the audio loop must keep feeding
     * the line silence; only the published playback state pauses. */
    ap2cl_standby(client);
    assert(ap2cl_state(client) == AP2_STREAMING);
    assert(ap2cl_splice_hot(client));
    assert(ap2cl_test_anchor_valid(client));
    assert(ap2cl_test_head_ts(client) == head_before);
    assert(ap2cl_test_rtp_timestamp(client) == rtp_before);
    /* The resume splices on the hot line: stamps continue, no re-anchor. */
    assert(ap2cl_resume(client, 0, NULL) == AP2_COMMIT_OK);
    assert(ap2cl_state(client) == AP2_STREAMING);
    assert(!ap2cl_test_first_packet(client));
    assert(ap2cl_test_head_ts(client) == head_before);
    assert(ap2cl_test_rtp_timestamp(client) == rtp_before);

    /* The whole warm path put nothing on the RTSP socket. */
    char scratch[16];
    assert(recv(sockets[1], scratch, sizeof(scratch), 0) == -1);
    assert(errno == EAGAIN || errno == EWOULDBLOCK);

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
}

/* A delivery stall longer than the pacing depth (process freeze, network
 * dropout) leaves the head behind the wall clock with input still queued.
 * The guard must splice-pad the timeline forward — silence on the immutable
 * line, no stamp jump, no RTSP verb — and report the shift as a REANCHOR,
 * instead of letting the loop burst real frames on past timestamps (an
 * audible noise trigger on Apple receivers). A healthy head, a pending pad
 * and a non-splice stream must each leave it silent; a parked (standby)
 * window never consults it — the audio loop gates the guard on the session
 * engine's PLAYING state while its keepalive keeps the armed line fed. */
static void test_splice_delivery_gap_recovery(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    assert(fcntl(sockets[1], F_SETFL, O_NONBLOCK) == 0);

    ap2_device_info_t device = {
        .name = "delivery gap test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    ap2cl_test_set_splice(client, true);
    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);
    ap2cl_test_set_first_packet(client, false);
    ap2cl_test_set_anchor_valid(client, true);

    /* Fresh start: the head sits just under now + the feasibility floor by
     * construction. The guard runs every send iteration, so it must read
     * that as healthy, not as a lapse. */
    assert(!ap2cl_recover_delivery_gap(client));
    assert(ap2cl_splice_pad_frames(client) == 0);
    assert(ap2cl_test_timeline_reanchors(client) == 0);

    /* Stall: drag the head 2 s back (a freeze longer than the 600 ms pacing
     * depth leaves it ~1.75 s behind the wall clock), then capture stderr
     * around the guard to pin the machine-readable REANCHOR line. */
    uint64_t lapsed = ap2cl_test_head_ts(client) - 2 * 44100;
    ap2cl_test_set_head_ts(client, lapsed);
    uint32_t rtp_before = ap2cl_test_rtp_timestamp(client);
    fflush(stderr);
    int saved_stderr = dup(2);
    int capture[2];
    assert(saved_stderr >= 0 && pipe(capture) == 0);
    assert(dup2(capture[1], 2) == 2);
    assert(close(capture[1]) == 0);
    bool padded = ap2cl_recover_delivery_gap(client);
    fflush(stderr);
    assert(dup2(saved_stderr, 2) == 2);
    assert(close(saved_stderr) == 0);
    char captured[512] = {0};
    ssize_t captured_len =
        read(capture[0], captured, sizeof(captured) - 1);
    assert(close(capture[0]) == 0);

    assert(padded);
    /* ~1.75 s of lapse plus the 600 ms recovery lead. The wall clock keeps
     * advancing between start and guard, so the upper bound is a loose
     * sanity rail (a doubled shift would be ~207k frames — and the refire
     * check below pins stacking exactly); the lower bound is the
     * deterministic minimum. */
    uint32_t pad = ap2cl_splice_pad_frames(client);
    assert(pad > 103000 && pad < 176400);
    assert(ap2cl_test_timeline_reanchors(client) == 1);
    /* Bitstream continuity: the pad is queued, the stamps never move and the
     * anchor line stays frozen. */
    assert(ap2cl_test_head_ts(client) == lapsed);
    assert(ap2cl_test_rtp_timestamp(client) == rtp_before);
    assert(ap2cl_test_anchor_valid(client));
    assert(captured_len > 0);
    assert(strstr(captured, "[STATUS] REANCHOR shifted_frames="));
    assert(strstr(captured, "sample_rate=44100"));

    /* While the queued pad drains, the timeline is already recovered: an
     * immediate re-check must not stack a second shift on top. */
    assert(!ap2cl_recover_delivery_gap(client));
    assert(ap2cl_splice_pad_frames(client) == pad);
    assert(ap2cl_test_timeline_reanchors(client) == 1);

    /* Pad fully sent (the head advances as the loop delivers it): healthy. */
    ap2cl_test_set_head_ts(client, lapsed + pad);
    ap2cl_splice_pad_consume(client, pad);
    assert(!ap2cl_recover_delivery_gap(client));
    assert(ap2cl_test_timeline_reanchors(client) == 1);

    /* The stock (deny-listed) timeline keeps today's delivery behavior. */
    ap2cl_test_set_head_ts(client, lapsed);
    ap2cl_test_set_splice(client, false);
    assert(!ap2cl_recover_delivery_gap(client));
    assert(ap2cl_splice_pad_frames(client) == 0);
    ap2cl_test_set_splice(client, true);

    /* A standby park keeps the session armed so the audio loop can keep the
     * line fed with silence — an underrun while armed is itself an audible
     * noise trigger. The guard is never consulted while parked (the loop
     * gates it on the session engine's PLAYING state). */
    ap2cl_standby(client);
    assert(ap2cl_state(client) == AP2_STREAMING);
    assert(ap2cl_splice_hot(client));
    assert(ap2cl_test_timeline_reanchors(client) == 1);

    /* The whole recovery put nothing on the RTSP socket. */
    char scratch[16];
    assert(recv(sockets[1], scratch, sizeof(scratch), 0) == -1);
    assert(errno == EAGAIN || errno == EWOULDBLOCK);

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client splice delivery-gap recovery tests passed");
}

/* A splice pause stops the content, never the wire: the client must stay in
 * AP2_STREAMING with the line hot (the audio loop keeps feeding silence), so
 * a receiver whose queue would otherwise underrun while the session stays
 * armed never pops (the pause-press burst, ear-measured on an Apple TV 4K).
 * The un-pause splices back in on the same line — no stamp move, no
 * re-anchor. The stock timeline keeps its parked pause. */
static void test_splice_pause_keeps_line_hot(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    assert(fcntl(sockets[1], F_SETFL, O_NONBLOCK) == 0);

    ap2_device_info_t device = {
        .name = "pause keepalive test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    ap2cl_test_set_splice(client, true);
    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);
    ap2cl_test_set_first_packet(client, false);
    ap2cl_test_set_anchor_valid(client, true);
    uint64_t head_before = ap2cl_test_head_ts(client);
    uint32_t rtp_before = ap2cl_test_rtp_timestamp(client);

    ap2cl_pause(client);
    assert(ap2cl_state(client) == AP2_STREAMING);
    assert(ap2cl_is_playing(client));
    assert(ap2cl_splice_hot(client));
    assert(ap2cl_test_anchor_valid(client));
    assert(ap2cl_test_head_ts(client) == head_before);
    assert(ap2cl_test_rtp_timestamp(client) == rtp_before);
    assert(ap2cl_splice_pad_frames(client) == 0);

    ap2cl_play(client);
    assert(ap2cl_state(client) == AP2_STREAMING);
    assert(!ap2cl_test_first_packet(client));
    assert(ap2cl_test_anchor_valid(client));
    assert(ap2cl_test_head_ts(client) == head_before);
    assert(ap2cl_test_rtp_timestamp(client) == rtp_before);
    /* A hot un-pause may owe silence up to the minimum lead, never more —
     * and never moves a stamp. */
    assert(ap2cl_splice_pad_frames(client) < 22050);

    /* The stock (deny-listed) timeline keeps the parked pause. */
    ap2cl_test_set_splice(client, false);
    ap2cl_pause(client);
    assert(ap2cl_state(client) == AP2_PAUSED);
    assert(!ap2cl_is_playing(client));
    assert(!ap2cl_test_anchor_valid(client));

    /* Neither pause shape touches the RTSP socket. */
    char scratch[16];
    assert(recv(sockets[1], scratch, sizeof(scratch), 0) == -1);
    assert(errno == EAGAIN || errno == EWOULDBLOCK);

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client splice pause keepalive tests passed");
}

/* The stock (non-splice) pause/resume pair. No receiver reaches this path
 * today — ap2_splice_denied's prefix list is empty, so every native session
 * takes the splice timeline — so this pins the behavior for work that would
 * route a deep-queue receiver onto it. */
static void test_stock_pause_resume_reanchors(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    assert(fcntl(sockets[1], F_SETFL, O_NONBLOCK) == 0);

    ap2_device_info_t device = {
        .name = "stock pause test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    ap2cl_test_set_splice(client, false);
    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);
    ap2cl_test_set_first_packet(client, false);
    ap2cl_test_set_anchor_valid(client, true);

    /* A pause the receiver's queue outlasts: the head is still ahead of the
     * wall clock, so the buffered audio covers the whole gap and delivery
     * resumes on the frozen line. Moving it here would jump the stamps under
     * audio the receiver is still rendering. */
    uint64_t head_hot = ap2cl_test_head_ts(client);
    uint32_t rtp_hot = ap2cl_test_rtp_timestamp(client);
    ap2cl_pause(client);
    assert(ap2cl_state(client) == AP2_PAUSED);
    assert(!ap2cl_is_playing(client));
    assert(!ap2cl_test_anchor_valid(client));
    assert(ap2cl_test_head_ts(client) == head_hot);

    ap2cl_play(client);
    assert(ap2cl_state(client) == AP2_STREAMING);
    assert(ap2cl_is_playing(client));
    assert(ap2cl_test_head_ts(client) == head_hot);
    assert(ap2cl_test_rtp_timestamp(client) == rtp_hot);
    assert(!ap2cl_test_first_packet(client));

    /* A pause long enough to drain the receiver: the head lapses behind the
     * wall clock. Resuming on it would hand the pending content elapsed
     * timestamps — the pacing gate passes them (it only holds frames that are
     * too EARLY) and neither recovery helper covers this path, so the
     * un-pause has to re-anchor. Drag the head 5 s back to stand in for the
     * pause span. */
    ap2cl_pause(client);
    assert(ap2cl_state(client) == AP2_PAUSED);
    uint64_t lapsed = ap2cl_test_head_ts(client) - 5 * 44100;
    ap2cl_test_set_head_ts(client, lapsed);
    uint32_t rtp_lapsed = ap2cl_test_rtp_timestamp(client);
    uint64_t reanchors_before = ap2cl_test_timeline_reanchors(client);

    ap2cl_play(client);
    assert(ap2cl_state(client) == AP2_STREAMING);

    /* The line moved forward by the lapse plus the minimum lead. The wall
     * clock advances between the two calls, so the bounds are sanity rails
     * around the injected 5 s; the stamp delta below is exact. */
    uint64_t head_after = ap2cl_test_head_ts(client);
    uint64_t shift = head_after - lapsed;
    assert(shift > 4 * 44100 && shift < 7 * 44100);
    /* The wire timestamp tracks the head 1:1 (both carry the same per-process
     * offset), so the receiver re-seats on one consistent line. */
    assert(ap2cl_test_rtp_timestamp(client) - rtp_lapsed == (uint32_t)shift);
    /* The next packet carries the RTP marker and a fresh sync, and the anchor
     * is re-derived from the new start. */
    assert(ap2cl_test_first_packet(client));
    assert(!ap2cl_test_anchor_valid(client));
    /* A commanded un-pause is not drift: it must not land in the REANCHOR
     * accounting Music Assistant tracks. */
    assert(ap2cl_test_timeline_reanchors(client) == reanchors_before);
    /* The stock path owes no splice pad. */
    assert(ap2cl_splice_pad_frames(client) == 0);

    /* The whole pair put nothing on the RTSP socket. */
    char scratch[16];
    assert(recv(sockets[1], scratch, sizeof(scratch), 0) == -1);
    assert(errno == EAGAIN || errno == EWOULDBLOCK);

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client stock pause/resume re-anchor tests passed");
}

static bool bytes_contain(const uint8_t *data, size_t data_len,
                          const void *needle, size_t needle_len)
{
    if (!data || !needle || needle_len == 0 || needle_len > data_len)
        return false;
    for (size_t i = 0; i <= data_len - needle_len; i++) {
        if (memcmp(data + i, needle, needle_len) == 0) return true;
    }
    return false;
}

static bool bytes_contain_string(const uint8_t *data, size_t data_len,
                                 const char *needle)
{
    return bytes_contain(data, data_len, needle, strlen(needle));
}

/* Whether a serialized bplist carries a real with value 0.0 (marker 0x23 and
 * eight zero bytes). The 32-byte trailer is excluded: a small top-object
 * reference there is the one place the pattern could occur by coincidence. */
static bool bplist_contains_zero_real(const uint8_t *data, size_t len)
{
    static const uint8_t zero_real[9] = {0x23, 0, 0, 0, 0, 0, 0, 0, 0};
    if (len <= 32) return false;
    return bytes_contain(data, len - 32, zero_real, sizeof(zero_real));
}

/* Locate the ArtworkIdentifier value in a now-playing body: the only
 * 16-character ASCII string object (marker 0x5F 0x10 0x10, 16 hex chars). */
static bool find_artwork_identifier(const uint8_t *data, size_t len,
                                    char out[17])
{
    for (size_t i = 0; i + 19 <= len; i++) {
        if (data[i] != 0x5F || data[i + 1] != 0x10 || data[i + 2] != 0x10)
            continue;
        bool hex = true;
        for (size_t j = 0; j < 16 && hex; j++) {
            uint8_t c = data[i + 3 + j];
            hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }
        if (!hex) continue;
        memcpy(out, data + i + 3, 16);
        out[16] = '\0';
        return true;
    }
    return false;
}

#define COMMAND_PEER_MAX_REQUESTS 24
#define COMMAND_PEER_BODY_MAX 8192

typedef struct {
    char method[16];
    char uri[64];
    char user_agent[48];
    uint8_t body[COMMAND_PEER_BODY_MAX];
    int body_len;
    bool has_rtptime;
    uint32_t rtptime; /* RTP-Info rtptime, when has_rtptime */
} command_peer_request_t;

typedef struct {
    int fd;
    int expected_requests;
    int reject_request; /* 1-based request answered 500; 0 = none */
    const char *setup_headers; /* extra header lines on a SETUP answer */
    int request_count;
    command_peer_request_t requests[COMMAND_PEER_MAX_REQUESTS];
    bool ok;
} command_peer_t;

/* Receiver end for the MediaRemote publication tests: answer every RTSP
 * request with 200 (reject_request with 500) while capturing method, URI,
 * user agent and body for inspection. */
static void *run_command_peer(void *arg)
{
    command_peer_t *peer = arg;
    peer->ok = true;
    /* A client that regresses into sending fewer requests must fail the
     * suite, not hang it in read()/pthread_join. */
    struct timeval rcv_timeout = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(peer->fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_timeout,
               sizeof(rcv_timeout));
    for (int i = 0; i < peer->expected_requests; i++) {
        uint8_t buffer[COMMAND_PEER_BODY_MAX + 2048];
        size_t fill = 0;
        char *body_start = NULL;
        while (!body_start) {
            if (fill >= sizeof(buffer) - 1) {
                peer->ok = false;
                return NULL;
            }
            ssize_t n = read(peer->fd, buffer + fill,
                             sizeof(buffer) - 1 - fill);
            if (n <= 0) {
                peer->ok = false;
                return NULL;
            }
            fill += (size_t)n;
            buffer[fill] = '\0';
            body_start = strstr((char *)buffer, "\r\n\r\n");
        }
        body_start += 4;
        size_t header_len = (size_t)((uint8_t *)body_start - buffer);
        int cseq = 0;
        long content_length = 0;
        char *cseq_header = strstr((char *)buffer, "\r\nCSeq: ");
        char *length_header = strstr((char *)buffer, "\r\nContent-Length: ");
        if (!cseq_header || sscanf(cseq_header, "\r\nCSeq: %d", &cseq) != 1) {
            peer->ok = false;
            return NULL;
        }
        if (length_header)
            content_length = strtol(length_header + 18, NULL, 10);
        uint32_t rtptime = 0;
        char *rtp_info = strstr((char *)buffer, "\r\nRTP-Info: ");
        char *rtptime_field = rtp_info ? strstr(rtp_info, "rtptime=") : NULL;
        bool has_rtptime =
            rtptime_field && rtptime_field < body_start &&
            sscanf(rtptime_field, "rtptime=%u", &rtptime) == 1;
        if (content_length < 0 || content_length > COMMAND_PEER_BODY_MAX ||
            header_len + (size_t)content_length > sizeof(buffer) - 1) {
            peer->ok = false;
            return NULL;
        }
        while (fill < header_len + (size_t)content_length) {
            ssize_t n = read(peer->fd, buffer + fill,
                             header_len + (size_t)content_length - fill);
            if (n <= 0) {
                peer->ok = false;
                return NULL;
            }
            fill += (size_t)n;
        }
        command_peer_request_t *req = &peer->requests[peer->request_count];
        if (sscanf((char *)buffer, "%15s %63s", req->method, req->uri) != 2) {
            peer->ok = false;
            return NULL;
        }
        char *user_agent = strstr((char *)buffer, "\r\nUser-Agent: ");
        if (user_agent && user_agent < body_start)
            sscanf(user_agent, "\r\nUser-Agent: %47[^\r]", req->user_agent);
        memcpy(req->body, buffer + header_len, (size_t)content_length);
        req->body_len = (int)content_length;
        req->has_rtptime = has_rtptime;
        req->rtptime = rtptime;
        peer->request_count++;
        bool reject = peer->request_count == peer->reject_request;
        const char *extra = peer->setup_headers &&
                                    strcmp(req->method, "SETUP") == 0
                                ? peer->setup_headers
                                : "";
        char response[256];
        int response_len = snprintf(
            response, sizeof(response),
            "RTSP/1.0 %s\r\nCSeq: %d\r\n%sContent-Length: 0\r\n\r\n",
            reject ? "500 Internal Server Error" : "200 OK", cseq, extra);
        if (write(peer->fd, response, (size_t)response_len) != response_len) {
            peer->ok = false;
            return NULL;
        }
    }
    return NULL;
}

static bool request_has(const command_peer_request_t *req, const char *needle)
{
    return bytes_contain_string(req->body, (size_t)req->body_len, needle);
}

/* A splice park (standby) is a pause to the listener: it must publish as
 * paused, so the receiver gets a rate-0 timeline and its progress bar stops,
 * instead of stopped, which leaves the receiver counting through the park. */
static void test_splice_standby_publishes_paused(void)
{
    ap2_device_info_t device = {
        .name = "standby state test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_splice(client, true);
    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);
    ap2cl_test_set_first_packet(client, false);
    assert(ap2cl_test_mrp_playback_state(client) == AP2_MRP_PLAYBACK_PLAYING);

    ap2cl_standby(client);
    assert(ap2cl_test_mrp_playback_state(client) == AP2_MRP_PLAYBACK_PAUSED);

    assert(ap2cl_resume(client, 0, NULL) == AP2_COMMIT_OK);
    assert(ap2cl_test_mrp_playback_state(client) == AP2_MRP_PLAYBACK_PLAYING);
    assert(ap2cl_destroy(client));
}

static void record_remote_command(ap2_remote_command_t command, int64_t value,
                                  void *userdata)
{
    (void)value;
    *(int *)userdata = (int)command;
}

/* An Apple TV in a group sends nothing for a press of its remote once it was
 * told of a pause. It gets the halted timeline only, and the pause it sends for
 * the next press is reported as play. Without a group nothing changes. */
static void test_grouped_apple_tv_pause(bool grouped)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    command_peer_t *peer = calloc(1, sizeof(*peer));
    assert(peer);
    peer->fd = sockets[1];
    /* registration, item, commands, state, client; pause; resume */
    peer->expected_requests = grouped ? 8 : 9;
    pthread_t peer_thread;
    assert(pthread_create(&peer_thread, NULL, run_command_peer, peer) == 0);

    ap2_device_info_t device = {
        .name = "grouped pause test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    if (grouped)
        ap2cl_set_group_uuid(client, "0A1B2C3D-0000-4000-8000-0011223344FF");
    int reported = -1;
    ap2cl_set_remote_command_callback(client, record_remote_command, &reported);
    ap2cl_force_native(client);
    ap2cl_test_set_use_ptp(client, true);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    ap2cl_test_set_splice(client, true);
    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);
    ap2cl_test_set_first_packet(client, false);
    ap2cl_test_set_anchor_valid(client, true);
    struct ap2_mrp_ctx *mrp = ap2_mrp_create(
        "127.0.0.1", 7000, NULL, "0011223344556677", "sender",
        "11111111-1111-1111-1111-111111111111",
        "22222222-2222-2222-2222-222222222222", NULL, 0);
    assert(mrp);
    ap2cl_test_set_mrp(client, mrp);
    assert(ap2cl_mrp_push(client) == 200);
    ap2cl_test_remote_command(client, AP2_REMOTE_COMMAND_PAUSE, 0);
    assert(reported == AP2_REMOTE_COMMAND_PAUSE);

    ap2cl_pause(client);
    ap2cl_mrp_publish_playback_state(client);
    /* a repeat of the same press is still a pause */
    ap2cl_test_remote_command(client, AP2_REMOTE_COMMAND_PAUSE, 0);
    assert(reported == AP2_REMOTE_COMMAND_PAUSE);
    ap2cl_test_remote_command(client, AP2_REMOTE_COMMAND_PAUSE, 2000);
    assert(reported == (grouped ? AP2_REMOTE_COMMAND_PLAY
                                : AP2_REMOTE_COMMAND_PAUSE));
    ap2cl_test_remote_command(client, AP2_REMOTE_COMMAND_NEXT, 2000);
    assert(reported == AP2_REMOTE_COMMAND_NEXT);

    ap2cl_play(client);
    ap2cl_mrp_publish_playback_state(client);
    ap2cl_test_remote_command(client, AP2_REMOTE_COMMAND_PAUSE, 2000);
    assert(reported == AP2_REMOTE_COMMAND_PAUSE);

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer->ok);
    int next = 5;
    assert(request_has(&peer->requests[next], "updateMRNowPlayingInfo"));
    assert(bplist_contains_zero_real(peer->requests[next].body,
                                     (size_t)peer->requests[next].body_len));
    next++;
    if (!grouped)
        assert(request_has(&peer->requests[next++], "updateMRPlaybackState"));
    assert(request_has(&peer->requests[next++], "updateMRNowPlayingInfo"));
    assert(request_has(&peer->requests[next++], "updateMRPlaybackState"));
    assert(next == peer->request_count);
    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    free(peer);
    printf("ap2_client Apple TV pause %s a group test passed\n",
           grouped ? "in" : "without");
}

/* MediaRemote publication over a scripted RTSP peer: a track change reaches
 * the receiver as a now-playing replace push for the item without artwork,
 * then the artwork (DMAP copy and a replace push carrying the bytes) for that
 * same item, also when the bytes equal the previous item's; pause and resume
 * each push a timeline (mergePolicy update) body BEFORE their
 * updateMRPlaybackState with no duplicate state post; stop stays state-only;
 * and a progress set while content-paused reports rate 0. */
static void test_mrp_bundle_and_pause_publish(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    command_peer_t *peer = calloc(1, sizeof(*peer));
    assert(peer);
    peer->fd = sockets[1];
    peer->expected_requests = 19;
    pthread_t peer_thread;
    assert(pthread_create(&peer_thread, NULL, run_command_peer, peer) == 0);

    ap2_device_info_t device = {
        .name = "mrp bundle test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    ap2cl_test_set_splice(client, true);
    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);
    ap2cl_test_set_first_packet(client, false);
    ap2cl_test_set_anchor_valid(client, true);

    /* The test bypasses pairing, so hand the client a ready MRP context; the
     * client owns it from here (ap2cl_destroy frees it). */
    struct ap2_mrp_ctx *mrp = ap2_mrp_create(
        "127.0.0.1", 7000, NULL, "0011223344556677", "bundle sender",
        "11111111-1111-1111-1111-111111111111",
        "22222222-2222-2222-2222-222222222222", NULL, 0);
    assert(mrp);
    ap2cl_test_set_mrp(client, mrp);

    /* Track bundle: DMAP metadata, registration and the item push chained
     * with the extended registration, then DMAP artwork and the artwork push
     * (requests 1-8; the artwork push's chained state send dedupes). */
    ap2_mrp_artwork_info_t info;
    ap2_mrp_push_result_t push;
    ap2_mrp_push_result_t art_push;
    bool track_changed = false;
    assert(ap2cl_set_metadata_ex(client, "Track One", "Artist", "Album", 180,
                                 "item-1", "image/jpeg", k_baseline_jpeg,
                                 (int)sizeof(k_baseline_jpeg), &track_changed,
                                 &info, &push, &art_push));
    assert(track_changed);
    assert(info.result == AP2_MRP_ARTWORK_ACCEPTED);
    assert(push.overall_status == 200 && push.nowplaying_status == 200);
    assert(art_push.overall_status == 200 &&
           art_push.nowplaying_status == 200);

    /* A progress set while playing stages state without wire traffic. */
    assert(ap2cl_set_progress(client, 42, 180));

    /* Splice pause with its caller-side announce: timeline push then playback
     * state (requests 9-10). */
    ap2cl_pause(client);
    ap2cl_mrp_publish_playback_state(client);

    /* A progress set while content-paused must report rate 0: the splice
     * pause keeps the client AP2_STREAMING, so the content flags own the
     * published rate. */
    assert(ap2cl_set_progress(client, 42, 180));
    uint8_t *paused_progress = NULL;
    int paused_progress_len = 0;
    ap2cl_test_lock_mrp(client);
    assert(ap2_mrp_build_nowplaying_progress_command(
        mrp, &paused_progress, &paused_progress_len));
    ap2cl_test_unlock_mrp(client);
    assert(bplist_contains_zero_real(paused_progress,
                                     (size_t)paused_progress_len));
    free(paused_progress);

    /* Resume: timeline push then playback state (requests 11-12). A REDUNDANT
     * play (state already Playing) must still post the forced state re-assert
     * after its timeline push (requests 13-14) — the chained send dedupes on
     * an unchanged state, so only the kept force reaches the wire. Then stop:
     * playback state only (request 15). */
    ap2cl_play(client);
    ap2cl_mrp_publish_playback_state(client);
    ap2cl_play(client);
    ap2cl_mrp_publish_playback_state(client);
    ap2cl_stop(client);
    ap2cl_mrp_publish_playback_state(client);

    /* Next track with byte-identical artwork: the same split (16-19). */
    assert(ap2cl_set_metadata_ex(client, "Track Two", "Artist", "Album", 200,
                                 "item-2", "image/jpeg", k_baseline_jpeg,
                                 (int)sizeof(k_baseline_jpeg), &track_changed,
                                 &info, &push, &art_push));
    assert(track_changed);
    assert(info.result == AP2_MRP_ARTWORK_ACCEPTED);
    assert(push.overall_status == 200 && push.nowplaying_status == 200);
    assert(art_push.overall_status == 200 &&
           art_push.nowplaying_status == 200);

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer->ok);
    assert(peer->request_count == 19);

    /* Bundle 1: DMAP metadata, registration, then the item push without any
     * artwork key, chained with the extended registration. */
    assert(strcmp(peer->requests[0].method, "SET_PARAMETER") == 0);
    assert(request_has(&peer->requests[0], "mlit"));
    assert(strcmp(peer->requests[1].method, "POST") == 0);
    assert(strcmp(peer->requests[1].uri, "/command") == 0);
    assert(request_has(&peer->requests[2], "updateMRNowPlayingInfo"));
    assert(request_has(&peer->requests[2], "replace"));
    assert(request_has(&peer->requests[2], "Track One"));
    assert(!request_has(&peer->requests[2],
                        "kMRMediaRemoteNowPlayingInfoArtwork"));
    assert(request_has(&peer->requests[3], "updateMRSupportedCommands"));
    assert(request_has(&peer->requests[4], "updateMRPlaybackState"));
    assert(request_has(&peer->requests[5], "updateMRNowPlayingClient"));
    /* Then the artwork: DMAP copy and the replace push carrying the bytes. */
    assert(strcmp(peer->requests[6].method, "SET_PARAMETER") == 0);
    assert(bytes_contain(peer->requests[6].body,
                         (size_t)peer->requests[6].body_len,
                         k_baseline_jpeg, sizeof(k_baseline_jpeg)));
    assert(request_has(&peer->requests[7], "updateMRNowPlayingInfo"));
    assert(request_has(&peer->requests[7], "replace"));
    assert(bytes_contain(peer->requests[7].body,
                         (size_t)peer->requests[7].body_len,
                         k_baseline_jpeg, sizeof(k_baseline_jpeg)));

    /* Pause: a lean timeline body (no replace, no artwork keys, rate 0)
     * BEFORE updateMRPlaybackState, and exactly one state post. */
    assert(request_has(&peer->requests[8], "updateMRNowPlayingInfo"));
    assert(!request_has(&peer->requests[8], "replace"));
    assert(!request_has(&peer->requests[8],
                        "kMRMediaRemoteNowPlayingInfoArtwork"));
    assert(request_has(&peer->requests[8],
                       "kMRMediaRemoteNowPlayingInfoElapsedTime"));
    assert(bplist_contains_zero_real(peer->requests[8].body,
                                     (size_t)peer->requests[8].body_len));
    assert(request_has(&peer->requests[9], "updateMRPlaybackState"));
    assert(!request_has(&peer->requests[9], "updateMRNowPlayingInfo"));

    /* Resume: the same shape at rate 1 (elapsed is 42.x, so no zero real). */
    assert(request_has(&peer->requests[10], "updateMRNowPlayingInfo"));
    assert(!request_has(&peer->requests[10], "replace"));
    assert(!bplist_contains_zero_real(peer->requests[10].body,
                                      (size_t)peer->requests[10].body_len));
    assert(request_has(&peer->requests[11], "updateMRPlaybackState"));

    /* Redundant play: timeline update, then the FORCED state re-assert the
     * caller asked for — the chained send dedupes on the unchanged state, so
     * without the kept force nothing would reach the wire. */
    assert(request_has(&peer->requests[12], "updateMRNowPlayingInfo"));
    assert(!request_has(&peer->requests[12], "replace"));
    assert(request_has(&peer->requests[13], "updateMRPlaybackState"));
    assert(!request_has(&peer->requests[13], "updateMRNowPlayingInfo"));

    /* Stop: state only, no now-playing body at teardown. */
    assert(request_has(&peer->requests[14], "updateMRPlaybackState"));
    assert(!request_has(&peer->requests[14], "updateMRNowPlayingInfo"));

    /* Bundle 2: the same order for the new track although the bytes are
     * identical — the DMAP copy is re-sent, and the artwork push carries a
     * fresh ArtworkIdentifier under the new item's UniqueIdentifier. */
    assert(strcmp(peer->requests[15].method, "SET_PARAMETER") == 0);
    assert(request_has(&peer->requests[15], "mlit"));
    assert(request_has(&peer->requests[16], "updateMRNowPlayingInfo"));
    assert(request_has(&peer->requests[16], "Track Two"));
    assert(!request_has(&peer->requests[16],
                        "kMRMediaRemoteNowPlayingInfoArtwork"));
    assert(strcmp(peer->requests[17].method, "SET_PARAMETER") == 0);
    assert(bytes_contain(peer->requests[17].body,
                         (size_t)peer->requests[17].body_len,
                         k_baseline_jpeg, sizeof(k_baseline_jpeg)));
    assert(request_has(&peer->requests[18], "updateMRNowPlayingInfo"));
    assert(bytes_contain(peer->requests[18].body,
                         (size_t)peer->requests[18].body_len,
                         k_baseline_jpeg, sizeof(k_baseline_jpeg)));
    char id_first[17];
    char id_second[17];
    assert(find_artwork_identifier(peer->requests[7].body,
                                   (size_t)peer->requests[7].body_len,
                                   id_first));
    assert(find_artwork_identifier(peer->requests[18].body,
                                   (size_t)peer->requests[18].body_len,
                                   id_second));
    assert(strcmp(id_first, id_second) != 0);
    /* Each artwork push belongs to the item pushed right before it. */
    uint64_t uid_item[2] = {0, 0};
    uint64_t uid_art[2] = {0, 0};
    const int item_req[2] = {2, 16};
    const int art_req[2] = {7, 18};
    for (int i = 0; i < 2; i++) {
        assert(ap2_bplist_find_uint(
            peer->requests[item_req[i]].body,
            (size_t)peer->requests[item_req[i]].body_len,
            "kMRMediaRemoteNowPlayingInfoUniqueIdentifier", &uid_item[i]));
        assert(ap2_bplist_find_uint(
            peer->requests[art_req[i]].body,
            (size_t)peer->requests[art_req[i]].body_len,
            "kMRMediaRemoteNowPlayingInfoUniqueIdentifier", &uid_art[i]));
        assert(uid_item[i] != 0 && uid_item[i] == uid_art[i]);
    }
    assert(uid_item[0] != uid_item[1]);

    /* Exactly seven now-playing posts in total: two per track change, one
     * per pause/resume/redundant-play transition — nothing doubled. */
    int nowplaying_posts = 0;
    for (int i = 0; i < peer->request_count; i++) {
        if (request_has(&peer->requests[i], "updateMRNowPlayingInfo"))
            nowplaying_posts++;
    }
    assert(nowplaying_posts == 7);

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    free(peer);
    puts("ap2_client MRP bundle and pause publication tests passed");
}

/* A byte-identical metadata bundle (fields and artwork alike) after a fully
 * delivered one is skipped end to end — no DMAP re-send, no MRP replace push
 * (each redundant replace re-renders the Apple TV Now Playing view). A
 * refined field on the same item (a duration settling in) still delivers. */
static void test_mrp_identical_metadata_skip(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    command_peer_t *peer = calloc(1, sizeof(*peer));
    assert(peer);
    peer->fd = sockets[1];
    peer->expected_requests = 10;
    pthread_t peer_thread;
    assert(pthread_create(&peer_thread, NULL, run_command_peer, peer) == 0);

    ap2_device_info_t device = {
        .name = "mrp identical skip test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    ap2cl_test_set_splice(client, true);
    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);
    ap2cl_test_set_first_packet(client, false);
    ap2cl_test_set_anchor_valid(client, true);

    /* The test bypasses pairing, so hand the client a ready MRP context; the
     * client owns it from here (ap2cl_destroy frees it). */
    struct ap2_mrp_ctx *mrp = ap2_mrp_create(
        "127.0.0.1", 7000, NULL, "0011223344556677", "skip sender",
        "11111111-1111-1111-1111-111111111111",
        "22222222-2222-2222-2222-222222222222", NULL, 0);
    assert(mrp);
    ap2cl_test_set_mrp(client, mrp);

    /* Delivered bundle: DMAP metadata, registration, the item push chained
     * with the extended registration, then DMAP artwork and the artwork push
     * (requests 1-8). */
    ap2_mrp_artwork_info_t info;
    ap2_mrp_push_result_t push;
    ap2_mrp_push_result_t art_push;
    bool track_changed = false;
    assert(ap2cl_set_metadata_ex(client, "Track One", "Artist", "Album", 180,
                                 "item-1", "image/jpeg", k_baseline_jpeg,
                                 (int)sizeof(k_baseline_jpeg), &track_changed,
                                 &info, &push, &art_push));
    assert(track_changed);
    assert(info.result == AP2_MRP_ARTWORK_ACCEPTED);
    assert(push.overall_status == 200);
    assert(art_push.overall_status == 200);

    /* Byte-identical repeat: reported success without any wire traffic. */
    assert(ap2cl_set_metadata_ex(client, "Track One", "Artist", "Album", 180,
                                 "item-1", "image/jpeg", k_baseline_jpeg,
                                 (int)sizeof(k_baseline_jpeg), &track_changed,
                                 &info, &push, &art_push));
    assert(!track_changed);
    assert(info.result == AP2_MRP_ARTWORK_UNCHANGED);
    assert(push.overall_status == -1);
    assert(art_push.overall_status == -1);

    /* A refined duration on the same item is NOT identical: the DMAP copy
     * and one replace push go out (requests 9-10; the chained state send
     * dedupes on the unchanged Playing state, and the unchanged image stays
     * off the DMAP path). The artwork rides that one push. */
    assert(ap2cl_set_metadata_ex(client, "Track One", "Artist", "Album", 200,
                                 "item-1", "image/jpeg", k_baseline_jpeg,
                                 (int)sizeof(k_baseline_jpeg), &track_changed,
                                 &info, &push, &art_push));
    assert(!track_changed);
    assert(push.overall_status == 200);
    assert(art_push.overall_status == 200);

    /* Identical again, this time without artwork riding along: skipped. */
    assert(ap2cl_set_metadata_ex(client, "Track One", "Artist", "Album", 200,
                                 "item-1", NULL, NULL, 0, &track_changed,
                                 &info, &push, &art_push));
    assert(push.overall_status == -1);

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer->ok);
    assert(peer->request_count == 10);

    /* Requests 9-10 are the refined bundle: nothing rode the wire between the
     * first bundle's artwork push and it. */
    assert(request_has(&peer->requests[7], "updateMRNowPlayingInfo"));
    assert(bytes_contain(peer->requests[7].body,
                         (size_t)peer->requests[7].body_len,
                         k_baseline_jpeg, sizeof(k_baseline_jpeg)));
    assert(strcmp(peer->requests[8].method, "SET_PARAMETER") == 0);
    assert(request_has(&peer->requests[8], "mlit"));
    assert(request_has(&peer->requests[9], "updateMRNowPlayingInfo"));
    assert(request_has(&peer->requests[9], "replace"));
    assert(bytes_contain(peer->requests[9].body,
                         (size_t)peer->requests[9].body_len,
                         k_baseline_jpeg, sizeof(k_baseline_jpeg)));
    int nowplaying_posts = 0;
    for (int i = 0; i < peer->request_count; i++) {
        if (request_has(&peer->requests[i], "updateMRNowPlayingInfo"))
            nowplaying_posts++;
    }
    assert(nowplaying_posts == 3);

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    free(peer);
    puts("ap2_client identical metadata skip tests passed");
}

/* At a track change the item push and the artwork push report separately:
 * the return value and mrp_push follow the item push, art_push the push that
 * carried the artwork. A rejected artwork push leaves the bundle undelivered,
 * so the identical repeat sends the artwork again instead of being skipped. */
static void test_mrp_artwork_push_status(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    command_peer_t *peer = calloc(1, sizeof(*peer));
    assert(peer);
    peer->fd = sockets[1];
    peer->expected_requests = 10;
    peer->reject_request = 8; /* the artwork push */
    pthread_t peer_thread;
    assert(pthread_create(&peer_thread, NULL, run_command_peer, peer) == 0);

    ap2_device_info_t device = {
        .name = "mrp artwork status test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    ap2cl_test_set_splice(client, true);
    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);
    ap2cl_test_set_first_packet(client, false);
    ap2cl_test_set_anchor_valid(client, true);

    /* The test bypasses pairing, so hand the client a ready MRP context; the
     * client owns it from here (ap2cl_destroy frees it). */
    struct ap2_mrp_ctx *mrp = ap2_mrp_create(
        "127.0.0.1", 7000, NULL, "0011223344556677", "status sender",
        "11111111-1111-1111-1111-111111111111",
        "22222222-2222-2222-2222-222222222222", NULL, 0);
    assert(mrp);
    ap2cl_test_set_mrp(client, mrp);

    /* Requests 1-8, the artwork push (8) answered 500. */
    ap2_mrp_artwork_info_t info;
    ap2_mrp_push_result_t push;
    ap2_mrp_push_result_t art_push;
    bool track_changed = false;
    assert(ap2cl_set_metadata_ex(client, "Track One", "Artist", "Album", 180,
                                 "item-1", "image/jpeg", k_baseline_jpeg,
                                 (int)sizeof(k_baseline_jpeg), &track_changed,
                                 &info, &push, &art_push));
    assert(track_changed);
    assert(info.result == AP2_MRP_ARTWORK_ACCEPTED);
    assert(push.overall_status == 200 && push.nowplaying_status == 200);
    assert(art_push.overall_status == 500 &&
           art_push.nowplaying_status == 500);

    /* The identical repeat re-sends the text and one replace push carrying
     * the unchanged artwork for the same item (requests 9-10). */
    assert(ap2cl_set_metadata_ex(client, "Track One", "Artist", "Album", 180,
                                 "item-1", "image/jpeg", k_baseline_jpeg,
                                 (int)sizeof(k_baseline_jpeg), &track_changed,
                                 &info, &push, &art_push));
    assert(!track_changed);
    assert(info.result == AP2_MRP_ARTWORK_UNCHANGED);
    assert(push.overall_status == 200 && art_push.overall_status == 200);

    /* Delivered now: the next identical repeat is skipped. */
    assert(ap2cl_set_metadata_ex(client, "Track One", "Artist", "Album", 180,
                                 "item-1", "image/jpeg", k_baseline_jpeg,
                                 (int)sizeof(k_baseline_jpeg), &track_changed,
                                 &info, &push, &art_push));
    assert(push.overall_status == -1 && art_push.overall_status == -1);

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer->ok);
    assert(peer->request_count == 10);
    assert(request_has(&peer->requests[8], "mlit"));
    assert(request_has(&peer->requests[9], "updateMRNowPlayingInfo"));
    assert(bytes_contain(peer->requests[9].body,
                         (size_t)peer->requests[9].body_len,
                         k_baseline_jpeg, sizeof(k_baseline_jpeg)));

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    free(peer);
    puts("ap2_client MRP artwork push status tests passed");
}

/* A change of controls after the first now-playing push is posted on its
 * own; an unchanged set posts nothing. One the receiver rejects goes out
 * again with the next now-playing push, so the receiver does not keep the
 * old buttons for the rest of the session. */
static void test_mrp_controls_change(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    command_peer_t *peer = calloc(1, sizeof(*peer));
    assert(peer);
    peer->fd = sockets[1];
    peer->expected_requests = 13;
    peer->reject_request = 7;
    pthread_t peer_thread;
    assert(pthread_create(&peer_thread, NULL, run_command_peer, peer) == 0);

    ap2_device_info_t device = {
        .name = "mrp controls test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    ap2cl_test_set_splice(client, true);
    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);
    ap2cl_test_set_first_packet(client, false);
    ap2cl_test_set_anchor_valid(client, true);

    /* The test bypasses pairing, so hand the client a ready MRP context; the
     * client owns it from here (ap2cl_destroy frees it). */
    struct ap2_mrp_ctx *mrp = ap2_mrp_create(
        "127.0.0.1", 7000, NULL, "0011223344556677", "controls sender",
        "11111111-1111-1111-1111-111111111111",
        "22222222-2222-2222-2222-222222222222", NULL, 0);
    assert(mrp);
    ap2cl_test_set_mrp(client, mrp);

    /* First bundle: DMAP metadata, registration, the item push and the
     * extended registration with the default list (requests 1-6). */
    ap2_mrp_artwork_info_t info;
    ap2_mrp_push_result_t push;
    ap2_mrp_push_result_t art_push;
    bool track_changed = false;
    assert(ap2cl_set_metadata_ex(client, "Track One", "Artist", "Album", 180,
                                 "item-1", NULL, NULL, 0, &track_changed,
                                 &info, &push, &art_push));
    assert(push.overall_status == 200);

    /* A live source: its list is posted on its own and rejected (request
     * 7). Naming the same set again posts nothing. */
    ap2_remote_controls_t live = AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_PLAY) |
                                 AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_STOP);
    assert(ap2cl_set_controls(client, live) == 500);
    assert(ap2cl_set_controls(client, live) == -1);

    /* The next bundle carries the extended registration again, with the live
     * list (requests 8-12). */
    assert(ap2cl_set_metadata_ex(client, "Record player", "Living room", "",
                                 0, "source-1", NULL, NULL, 0, &track_changed,
                                 &info, &push, &art_push));
    assert(push.overall_status == 200);

    /* Back to everything: posted on its own and taken (request 13). */
    assert(ap2cl_set_controls(client, AP2_REMOTE_CONTROLS_DEFAULT) == 200);

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer->ok);
    assert(peer->request_count == 13);
    static const char *scrub = "kMRMediaRemoteCommandInfoCanBeControlledByScrubbingKey";
    assert(request_has(&peer->requests[3], "updateMRSupportedCommands"));
    assert(request_has(&peer->requests[3], scrub));
    assert(request_has(&peer->requests[6], "updateMRSupportedCommands"));
    assert(!request_has(&peer->requests[6], scrub));
    assert(strcmp(peer->requests[7].method, "SET_PARAMETER") == 0);
    assert(request_has(&peer->requests[8], "updateMRNowPlayingInfo"));
    assert(request_has(&peer->requests[9], "updateMRSupportedCommands"));
    assert(!request_has(&peer->requests[9], scrub));
    assert(request_has(&peer->requests[10], "updateMRPlaybackState"));
    assert(request_has(&peer->requests[11], "updateMRNowPlayingClient"));
    assert(request_has(&peer->requests[12], "updateMRSupportedCommands"));
    assert(request_has(&peer->requests[12], scrub));

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    free(peer);
    puts("ap2_client MRP controls change tests passed");
}

/* Whether a supported-commands list holds the enabled entry of shuffle (26)
 * or repeat (25) advertising `mode`. */
static bool request_has_mode(const command_peer_request_t *req, int command,
                             int mode)
{
    ap2_pl_node *options = ap2_pl_dict();
    ap2_pl_dict_set(options,
                    command == 26 ? "kMRMediaRemoteCommandInfoShuffleMode"
                                  : "kMRMediaRemoteCommandInfoRepeatMode",
                    ap2_pl_int(mode));
    ap2_pl_node *info = ap2_pl_dict();
    ap2_pl_dict_set(info, "kCommandInfoCommandKey", ap2_pl_int(command));
    ap2_pl_dict_set(info, "kCommandInfoEnabledKey", ap2_pl_bool(true));
    ap2_pl_dict_set(info, "kCommandInfoOptionsKey", options);
    uint8_t *expected = NULL;
    int expected_len = ap2_pl_serialize(info, &expected);
    ap2_pl_free(info);
    bool found = expected_len > 0 &&
                 bytes_contain(req->body, (size_t)req->body_len,
                               expected, (size_t)expected_len);
    free(expected);
    return found;
}

/* The shuffle state and repeat mode ride the supported-commands list while
 * those controls are offered: set before the first now-playing push, the
 * first list carries them; a change after it is posted on its own and an
 * unchanged one posts nothing; one the receiver rejects goes out again with
 * the next now-playing push. A change while the control is not offered posts
 * nothing and shows once it is offered again. */
static void test_mrp_shuffle_repeat_change(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    command_peer_t *peer = calloc(1, sizeof(*peer));
    assert(peer);
    peer->fd = sockets[1];
    peer->expected_requests = 15;
    peer->reject_request = 8;
    pthread_t peer_thread;
    assert(pthread_create(&peer_thread, NULL, run_command_peer, peer) == 0);

    ap2_device_info_t device = {
        .name = "mrp shuffle repeat test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    ap2cl_test_set_splice(client, true);
    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);
    ap2cl_test_set_first_packet(client, false);
    ap2cl_test_set_anchor_valid(client, true);

    /* The test bypasses pairing, so hand the client a ready MRP context; the
     * client owns it from here (ap2cl_destroy frees it). */
    struct ap2_mrp_ctx *mrp = ap2_mrp_create(
        "127.0.0.1", 7000, NULL, "0011223344556677", "modes sender",
        "11111111-1111-1111-1111-111111111111",
        "22222222-2222-2222-2222-222222222222", NULL, 0);
    assert(mrp);
    ap2cl_test_set_mrp(client, mrp);

    /* Before the first now-playing push nothing is posted. */
    ap2_remote_controls_t modes =
        AP2_REMOTE_CONTROLS_DEFAULT |
        AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_SHUFFLE) |
        AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_REPEAT);
    assert(ap2cl_set_controls(client, modes) == -1);
    assert(ap2cl_set_shuffle(client, true) == -1);

    /* First bundle: its list carries shuffle on and repeat off (requests
     * 1-6). */
    ap2_mrp_artwork_info_t info;
    ap2_mrp_push_result_t push;
    ap2_mrp_push_result_t art_push;
    bool track_changed = false;
    assert(ap2cl_set_metadata_ex(client, "Track One", "Artist", "Album", 180,
                                 "item-1", NULL, NULL, 0, &track_changed,
                                 &info, &push, &art_push));
    assert(push.overall_status == 200);

    /* A repeat change is posted on its own (request 7), the same mode again
     * posts nothing; a shuffle change is rejected (request 8). */
    assert(ap2cl_set_repeat(client, AP2_REMOTE_REPEAT_ONE) == 200);
    assert(ap2cl_set_repeat(client, AP2_REMOTE_REPEAT_ONE) == -1);
    assert(ap2cl_set_shuffle(client, false) == 500);

    /* The next bundle carries the list again (requests 9-13). */
    assert(ap2cl_set_metadata_ex(client, "Track Two", "Artist", "Album", 200,
                                 "item-2", NULL, NULL, 0, &track_changed,
                                 &info, &push, &art_push));
    assert(push.overall_status == 200);

    /* Without the controls (request 14), a change posts nothing... */
    assert(ap2cl_set_controls(client, AP2_REMOTE_CONTROLS_DEFAULT) == 200);
    assert(ap2cl_set_shuffle(client, true) == -1);
    assert(ap2cl_set_repeat(client, AP2_REMOTE_REPEAT_ALL) == -1);

    /* ...and shows once they are offered again (request 15). */
    assert(ap2cl_set_controls(client, modes) == 200);

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer->ok);
    assert(peer->request_count == 15);
    assert(request_has(&peer->requests[3], "updateMRSupportedCommands"));
    assert(request_has_mode(&peer->requests[3], 26, 3));
    assert(request_has_mode(&peer->requests[3], 25, 1));
    assert(request_has(&peer->requests[6], "updateMRSupportedCommands"));
    assert(request_has_mode(&peer->requests[6], 26, 3));
    assert(request_has_mode(&peer->requests[6], 25, 2));
    assert(request_has(&peer->requests[7], "updateMRSupportedCommands"));
    assert(request_has_mode(&peer->requests[7], 26, 1));
    assert(strcmp(peer->requests[8].method, "SET_PARAMETER") == 0);
    assert(request_has(&peer->requests[9], "updateMRNowPlayingInfo"));
    assert(request_has(&peer->requests[10], "updateMRSupportedCommands"));
    assert(request_has_mode(&peer->requests[10], 26, 1));
    assert(request_has_mode(&peer->requests[10], 25, 2));
    assert(request_has(&peer->requests[11], "updateMRPlaybackState"));
    assert(request_has(&peer->requests[12], "updateMRNowPlayingClient"));
    assert(request_has(&peer->requests[13], "updateMRSupportedCommands"));
    assert(!request_has(&peer->requests[13],
                        "kMRMediaRemoteCommandInfoShuffleMode"));
    assert(!request_has(&peer->requests[13],
                        "kMRMediaRemoteCommandInfoRepeatMode"));
    assert(request_has(&peer->requests[14], "updateMRSupportedCommands"));
    assert(request_has_mode(&peer->requests[14], 26, 3));
    assert(request_has_mode(&peer->requests[14], 25, 3));

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    free(peer);
    puts("ap2_client MRP shuffle and repeat change tests passed");
}

/* An explicit --protocol airplay2 reaches the native flow on exactly the same
 * terms as auto, so an AirPlay-2-only receiver (no _raop service to fall back
 * on) is not routed into a RAOP-compatible flow it cannot answer. Only a real
 * pairing blocker drops it back to RAOP-compat. */
static void test_route_explicit_airplay2(void)
{
    /* features bit 48 (AirPlay 2 + pairing) => "0x0,0x10000" */
    const char *txt = "features=0x0,0x10000 flags=0x4";

    ap2_route_t transient = ap2_resolve_route(
        AP2_PROTO_AIRPLAY2, txt, NULL, false, false, 16, false, false, false);
    assert(!transient.use_raop && transient.native && transient.transient);
    assert(strcmp(transient.reason, "native AP2, transient, realtime") == 0);

    /* Pairing bit 46 alone: auto would not even call this device AirPlay 2, but
     * the explicit flag does, and it pairs transiently just the same. */
    ap2_route_t hk_only = ap2_resolve_route(
        AP2_PROTO_AIRPLAY2, "features=0x0,0x4000", NULL, false, false, 16,
        false, false, false);
    assert(hk_only.native && hk_only.transient);

    /* A receiver that advertises no features at all is the case the explicit
     * flag exists for: trust the caller and pair transiently. */
    ap2_route_t featureless = ap2_resolve_route(
        AP2_PROTO_AIRPLAY2, "model=Generic1,1 srcvers=770.8.1", NULL, false,
        false, 16, false, false, false);
    assert(featureless.native && featureless.transient);
    ap2_route_t no_txt = ap2_resolve_route(
        AP2_PROTO_AIRPLAY2, NULL, NULL, false, false, 16, false, false, false);
    assert(no_txt.native && no_txt.transient);
    /* A features field that enumerates nothing, or one we cannot parse, says
     * exactly as much as no field at all — all three take the same route. */
    ap2_route_t zero_features = ap2_resolve_route(
        AP2_PROTO_AIRPLAY2, "features=0x0,0x0", NULL, false, false, 16, false,
        false, false);
    assert(zero_features.native && zero_features.transient);
    ap2_route_t unparseable = ap2_resolve_route(
        AP2_PROTO_AIRPLAY2, "features=nonsense", NULL, false, false, 16, false,
        false, false);
    assert(unparseable.native && unparseable.transient);

    /* That trust is explicit-only: auto still reads the same TXT as legacy. */
    ap2_route_t featureless_auto = ap2_resolve_route(
        AP2_PROTO_AUTO, "model=Generic1,1 srcvers=770.8.1", NULL, false, false,
        16, false, false, false);
    assert(featureless_auto.use_raop);

    /* PIN or legacy pairing: native cannot work either, so RAOP-compat stays
     * the last attempt worth making. */
    ap2_route_t pin_required = ap2_resolve_route(
        AP2_PROTO_AIRPLAY2, "features=0x0,0x10000 flags=0x8", NULL, false,
        false, 16, false, false, false);
    assert(!pin_required.use_raop && !pin_required.native);
    assert(strcmp(pin_required.reason, "AirPlay 2 (RAOP-compat)") == 0);

    ap2_route_t legacy_pairing = ap2_resolve_route(
        AP2_PROTO_AIRPLAY2, "features=0x0,0x10000 flags=0x200", NULL, false,
        false, 16, false, false, false);
    assert(!legacy_pairing.use_raop && !legacy_pairing.native);

    /* A required password we do not hold blocks transient pairing; supplying
     * one unblocks it, exactly as under auto. */
    ap2_route_t pw_missing = ap2_resolve_route(
        AP2_PROTO_AIRPLAY2, txt, "true", false, false, 16, false, false, false);
    assert(!pw_missing.native);
    ap2_route_t pw_supplied = ap2_resolve_route(
        AP2_PROTO_AIRPLAY2, txt, "true", false, true, 16, false, false, false);
    assert(pw_supplied.native && pw_supplied.transient);
    assert(strcmp(pw_supplied.reason, "native AP2, password, realtime") == 0);

    /* Stored credentials still select pair-verify over transient pairing. */
    ap2_route_t with_creds = ap2_resolve_route(
        AP2_PROTO_AIRPLAY2, txt, NULL, true, false, 16, false, false, false);
    assert(with_creds.native && !with_creds.transient);
    assert(strcmp(with_creds.reason, "native AP2, pair-verify, realtime") == 0);

    /* An AirPlay 2 receiver without the pairing bits keeps the proven
     * RAOP-compatible flow (features bit 38 only). */
    ap2_route_t compat_only = ap2_resolve_route(
        AP2_PROTO_AIRPLAY2, "features=0x0,0x40", NULL, false, false, 16, false,
        false, false);
    assert(!compat_only.use_raop && !compat_only.native);

    /* --protocol raop is untouched by any of this. */
    ap2_route_t forced_raop = ap2_resolve_route(
        AP2_PROTO_RAOP, txt, NULL, false, false, 16, false, false, false);
    assert(forced_raop.use_raop);
    puts("ap2_client explicit airplay2 route tests passed");
}

/* Play the receiver end: ask a live responder for packets over the control
 * port and check what comes back. */
static void test_retransmit_responder(void)
{
    ap2_device_info_t device = {
        .name = "rtx", .address = "127.0.0.1", .port = 7000};
    ap2_audio_format_t format = {
        .sample_rate = 44100, .bit_depth = 16, .channels = 2};
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);

    int ctrl_port = ap2cl_test_start_rtx(client);
    assert(ctrl_port > 0);

    /* Two packets the receiver will claim it lost, plus one never sent. */
    uint8_t pkt_a[64], pkt_b[64];
    for (size_t i = 0; i < sizeof(pkt_a); i++) { pkt_a[i] = (uint8_t)i; }
    for (size_t i = 0; i < sizeof(pkt_b); i++) { pkt_b[i] = (uint8_t)(0xF0 ^ i); }
    ap2cl_test_rtx_store(client, 1000, pkt_a, (int)sizeof(pkt_a));
    ap2cl_test_rtx_store(client, 1001, pkt_b, (int)sizeof(pkt_b));

    int peer = socket(AF_INET, SOCK_DGRAM, 0);
    assert(peer >= 0);
    struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
    setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons((uint16_t)ctrl_port);

    /* marker|0x55, request seq 7, first missing seq 1000, count 2 */
    uint8_t req[8] = {0x80, 0xd5, 0x00, 0x07, 0x03, 0xe8, 0x00, 0x02};
    assert(sendto(peer, req, sizeof(req), 0,
                  (struct sockaddr *)&to, sizeof(to)) == (ssize_t)sizeof(req));

    bool seen_a = false, seen_b = false;
    for (int i = 0; i < 2; i++) {
        uint8_t resp[512];
        ssize_t n = recv(peer, resp, sizeof(resp), 0);
        assert(n == 4 + (ssize_t)sizeof(pkt_a));
        assert(resp[0] == 0x80 && resp[1] == 0xd6);
        assert(((resp[2] << 8) | resp[3]) == 7);   /* echoes the request seq */
        if (!memcmp(resp + 4, pkt_a, sizeof(pkt_a))) seen_a = true;
        if (!memcmp(resp + 4, pkt_b, sizeof(pkt_b))) seen_b = true;
    }
    assert(seen_a && seen_b);
    /* The responder counts a resend only once the datagram is away, so the
     * second packet can reach us here before the counter catches up. */
    for (int i = 0; i < 30 && ap2cl_test_rtx_answered(client) < 2; i++)
        usleep(50000);
    assert(ap2cl_test_rtx_answered(client) == 2);

    /* The largest packet the realtime path can produce — a 24-bit stereo
     * chunk whose ALAC frame does not compress (escape frame), fully wrapped:
     * [12B RTP][352*6+8 payload][16B tag][8B nonce] — must fit a ring slot
     * and come back whole. */
    enum { RTX_WORST_CASE = 12 + 352 * 6 + 8 + 16 + 8 };
    static uint8_t pkt_c[RTX_WORST_CASE];
    for (size_t i = 0; i < sizeof(pkt_c); i++) { pkt_c[i] = (uint8_t)(i * 7); }
    ap2cl_test_rtx_store(client, 1002, pkt_c, (int)sizeof(pkt_c));
    uint8_t big_req[8] = {0x80, 0xd5, 0x00, 0x09, 0x03, 0xea, 0x00, 0x01};
    assert(sendto(peer, big_req, sizeof(big_req), 0,
                  (struct sockaddr *)&to, sizeof(to)) == (ssize_t)sizeof(big_req));
    static uint8_t big_resp[4 + RTX_WORST_CASE + 64];
    ssize_t bn = recv(peer, big_resp, sizeof(big_resp), 0);
    assert(bn == 4 + (ssize_t)sizeof(pkt_c));
    assert(big_resp[0] == 0x80 && big_resp[1] == 0xd6);
    assert(!memcmp(big_resp + 4, pkt_c, sizeof(pkt_c)));
    for (int i = 0; i < 30 && ap2cl_test_rtx_answered(client) < 3; i++)
        usleep(50000);
    assert(ap2cl_test_rtx_answered(client) == 3);

    /* A packet that has already aged out is counted, not answered. */
    uint8_t stale[8] = {0x80, 0xd5, 0x00, 0x08, 0x00, 0x2a, 0x00, 0x01};
    assert(sendto(peer, stale, sizeof(stale), 0,
                  (struct sockaddr *)&to, sizeof(to)) == (ssize_t)sizeof(stale));
    for (int i = 0; i < 30 && ap2cl_test_rtx_expired(client) == 0; i++)
        usleep(50000);
    assert(ap2cl_test_rtx_expired(client) == 1);
    assert(ap2cl_test_rtx_answered(client) == 3);

    close(peer);
    ap2cl_test_stop_rtx(client);
    ap2cl_destroy(client);
    puts("ap2_client retransmit responder tests passed");
}

/* Play the receiver end: time the NTP responder and check that it answers on
 * the clock the NTP sync packets carry. */
static void test_ntp_responder_answers_on_sync_clock(void)
{
    struct ap2_ptp_ctx *ptp = ap2_ptp_create();
    assert(ptp && ap2_ptp_start(ptp, "127.0.0.1"));

    int peer = socket(AF_INET, SOCK_DGRAM, 0);
    assert(peer >= 0);
    struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
    setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons((uint16_t)ap2_ptp_get_timing_port(ptp));

    /* Timing request whose send time (bytes 24-31) the reply must echo. */
    uint8_t req[32] = {0x80, 0xd2, 0x00, 0x07};
    for (int i = 24; i < 32; i++) req[i] = (uint8_t)i;
    uint64_t before = raopcl_get_ntp(NULL);
    assert(sendto(peer, req, sizeof(req), 0,
                  (struct sockaddr *)&to, sizeof(to)) == (ssize_t)sizeof(req));
    uint8_t resp[32];
    assert(recv(peer, resp, sizeof(resp), 0) == (ssize_t)sizeof(resp));
    uint64_t after = raopcl_get_ntp(NULL);

    assert(resp[0] == 0x80 && resp[1] == 0xd3);
    assert(!memcmp(resp + 8, req + 24, 8));
    uint64_t received = 0;
    for (int i = 16; i < 24; i++) received = (received << 8) | resp[i];
    assert(received >= before && received <= after);
    assert(!memcmp(resp + 24, resp + 16, 8));

    close(peer);
    ap2_ptp_stop(ptp);
    ap2_ptp_destroy(ptp);
    puts("ap2_client NTP responder clock test passed");
}

/* The wall clock in ms exactly as the client reads it (ap2_ntp_to_unix_ms of
 * the NTP clock), which lands an exact millisecond one lower than a plain
 * read of the same clock does. Reading it the same way keeps a test's reads
 * and the client's in order, so a call's clock reads can be bracketed. */
static uint64_t test_now_unix_ms(void)
{
    uint64_t ntp = raopcl_get_ntp(NULL);
    return (ntp >> 32) * 1000ULL + (((ntp & 0xFFFFFFFFULL) * 1000ULL) >> 32);
}

typedef struct {
    uint8_t header;
    uint32_t announced;
    uint64_t ntp;
    uint32_t head;
} ntp_sync_t;

/* Take the next NTP sync packet off the fake receiver's control port. */
static ntp_sync_t read_ntp_sync(int fd)
{
    uint8_t pkt[64];
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    assert(poll(&pfd, 1, 2000) == 1);
    assert(recv(fd, pkt, sizeof(pkt), 0) == 20);
    assert(pkt[1] == 0xd4 && pkt[2] == 0x00 && pkt[3] == 0x07);
    ntp_sync_t sync = {.header = pkt[0]};
    for (int i = 0; i < 4; i++) sync.announced = (sync.announced << 8) | pkt[4 + i];
    for (int i = 0; i < 8; i++) sync.ntp = (sync.ntp << 8) | pkt[8 + i];
    for (int i = 0; i < 4; i++) sync.head = (sync.head << 8) | pkt[16 + i];
    return sync;
}

/* Play the receiver end of an NTP session: a sync packet must place the
 * started line where START committed it, however far ahead the queue runs,
 * and never announce a frame beyond the head it carries. */
static void test_ntp_sync_announces_start_line(void)
{
    int receiver = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    socklen_t addr_len = sizeof(addr);
    assert(receiver >= 0);
    assert(bind(receiver, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(receiver, (struct sockaddr *)&addr, &addr_len) == 0);

    ap2_device_info_t device = {
        .name = "ntp sync", .address = "127.0.0.1", .port = 7000};
    ap2_audio_format_t format = {
        .sample_rate = 44100, .bit_depth = 16, .channels = 2};
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_splice(client, true);
    ap2cl_test_set_session_state(client, AP2_CONNECTED);
    assert(ap2cl_test_set_ctrl_peer(client, ntohs(addr.sin_port)));

    assert(ap2cl_start(client, test_now_unix_ms() + 500, NULL) == AP2_COMMIT_OK);
    uint64_t start_ts = ap2cl_test_head_ts(client);
    uint32_t first_rtp = ap2cl_test_rtp_timestamp(client);

    /* With the head far ahead, however long this test takes, the started
     * line alone decides the announced frame: the 0x0007 flag has the
     * receiver play it 11025 frames after the packet's NTP time, so it is
     * first_rtp shifted by the time from the start instant. */
    ap2cl_test_set_head_ts(client, start_ts + 30 * 44100);
    assert(ap2cl_test_send_periodic_sync(client));
    ntp_sync_t sync = read_ntp_sync(receiver);
    assert(sync.header == 0x80);
    assert(sync.announced ==
           first_rtp + 11025 + (uint32_t)(NTP2TS(sync.ntp, 44100) - start_ts));
    assert(sync.head == first_rtp + 30 * 44100);

    /* A head that fell behind the line, as while catching up after a stall,
     * holds a periodic packet back... */
    uint64_t lapsed = start_ts - 44100;
    ap2cl_test_set_head_ts(client, lapsed);
    assert(!ap2cl_test_send_periodic_sync(client));
    struct pollfd pfd = {.fd = receiver, .events = POLLIN};
    assert(poll(&pfd, 1, 200) == 0);

    /* ...while a first packet announces the head itself, at its own instant
     * on the line. */
    assert(ap2cl_test_send_first_sync(client));
    sync = read_ntp_sync(receiver);
    assert(sync.header == 0x90);
    assert(sync.announced == first_rtp - 44100 && sync.head == sync.announced);
    int64_t off = (int64_t)NTP2TS(sync.ntp, 44100) - (int64_t)(lapsed - 11025);
    assert(off >= -1 && off <= 0);

    ap2cl_destroy(client);
    close(receiver);
    puts("ap2_client NTP sync start line test passed");
}

/* Metadata, artwork and progress pushed before the first START land on the
 * stream's RTP timeline, just before its first frame: a receiver that holds
 * metadata until playback reaches its rtptime (Bose) shows it at the start.
 * After START, metadata rides the wire head as before. */
static void test_metadata_before_start_on_stream_timeline(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    command_peer_t *peer = calloc(1, sizeof(*peer));
    assert(peer);
    peer->fd = sockets[1];
    peer->expected_requests = 4;
    pthread_t peer_thread;
    assert(pthread_create(&peer_thread, NULL, run_command_peer, peer) == 0);

    ap2_device_info_t device = {
        .name = "timeline metadata test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=Era 100",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    ap2cl_test_set_splice(client, true);

    /* START is commanded far enough out that every request before it goes
     * out first, however slow the runner. */
    uint64_t t0_ms = NTP2MS(raopcl_get_ntp(NULL));
    uint64_t start_ms = t0_ms + 10000;

    /* Before START: DMAP metadata, DMAP artwork, then progress. */
    assert(ap2cl_set_metadata_ex(client, "Station", "Artist", "Album", 0,
                                 "item-1", "image/jpeg", k_baseline_jpeg,
                                 (int)sizeof(k_baseline_jpeg), NULL, NULL,
                                 NULL, NULL));
    assert(ap2cl_set_progress(client, 0, 0));

    uint64_t at = 0;
    assert(ap2cl_start(client, start_ms, &at) == AP2_COMMIT_OK);
    assert(at == start_ms);
    uint32_t first_frame = ap2cl_test_rtp_timestamp(client);

    /* After START: a new item rides the wire head. */
    assert(ap2cl_set_metadata_ex(client, "Next", "Artist", "Album", 0,
                                 "item-2", NULL, NULL, 0, NULL, NULL, NULL,
                                 NULL));

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer->ok);
    assert(peer->request_count == 4);

    /* The pre-START stamps fall between the first request and the first
     * frame (plus 10 ms for rounding). */
    const int32_t max_ahead =
        (int32_t)((start_ms - t0_ms) * 44100 / 1000) + 441;
    assert(request_has(&peer->requests[0], "mlit"));
    assert(bytes_contain(peer->requests[1].body,
                         (size_t)peer->requests[1].body_len,
                         k_baseline_jpeg, sizeof(k_baseline_jpeg)));
    for (int i = 0; i < 2; i++) {
        assert(peer->requests[i].has_rtptime);
        int32_t ahead = (int32_t)(first_frame - peer->requests[i].rtptime);
        assert(ahead > 0 && ahead <= max_ahead);
    }
    unsigned progress_start = 0, progress_now = 0, progress_end = 0;
    char progress_body[COMMAND_PEER_BODY_MAX + 1];
    memcpy(progress_body, peer->requests[2].body,
           (size_t)peer->requests[2].body_len);
    progress_body[peer->requests[2].body_len] = '\0';
    assert(sscanf(progress_body, "progress: %u/%u/%u", &progress_start,
                  &progress_now, &progress_end) == 3);
    int32_t progress_ahead = (int32_t)(first_frame - (uint32_t)progress_now);
    assert(progress_ahead > 0 && progress_ahead <= max_ahead);

    assert(request_has(&peer->requests[3], "Next"));
    assert(peer->requests[3].has_rtptime);
    assert(peer->requests[3].rtptime == first_frame);

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    free(peer);
    puts("ap2_client metadata before start timeline tests passed");
}

/* The native flow sends a dB volume as given, clamped to -144 (mute) .. 0,
 * and a percent on the -30..0 scale. */
static void test_native_volume(void)
{
    static const char *const bodies[] = {
        "volume: -28.650000\r\n",
        "volume: -28.500000\r\n",
        "volume: -60.000000\r\n",
        "volume: -144.000000\r\n",
        "volume: 0.000000\r\n",
    };
    const int count = (int)(sizeof(bodies) / sizeof(bodies[0]));
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    command_peer_t *peer = calloc(1, sizeof(*peer));
    assert(peer);
    peer->fd = sockets[1];
    peer->expected_requests = count;
    pthread_t peer_thread;
    assert(pthread_create(&peer_thread, NULL, run_command_peer, peer) == 0);

    ap2_device_info_t device = {
        .name = "volume test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);

    assert(ap2cl_set_volume_db(client, -28.65f));
    assert(ap2cl_set_volume(client, 5));
    assert(ap2cl_set_volume_db(client, -60.0f));
    assert(ap2cl_set_volume_db(client, -200.0f));
    assert(ap2cl_set_volume_db(client, 3.0f));

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer->ok);
    assert(peer->request_count == count);
    for (int i = 0; i < count; i++) {
        assert(strcmp(peer->requests[i].method, "SET_PARAMETER") == 0);
        assert(peer->requests[i].body_len == (int)strlen(bodies[i]));
        assert(memcmp(peer->requests[i].body, bodies[i],
                      strlen(bodies[i])) == 0);
    }

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    free(peer);
    puts("ap2_client native volume tests passed");
}

/* run_command_peer on the first connection to the listening socket in fd. */
static void *run_accepting_command_peer(void *arg)
{
    command_peer_t *peer = arg;
    int listener = peer->fd;
    peer->fd = accept(listener, NULL, NULL);
    close(listener);
    if (peer->fd < 0) {
        peer->ok = false;
        return NULL;
    }
    return run_command_peer(peer);
}

/* The RAOP routes (AirPlay 1 and the AirPlay 2 compatibility flow) stamp
 * metadata in libraop (patches/libraop-raop_client.patch): before the first
 * frame it lands on the stream's RTP timeline too, at the head that frame will
 * carry plus the latency libraop adds once streaming. */
static void test_raopcl_metadata_before_first_frame_on_stream_timeline(void)
{
    const uint32_t latency = 88200;
    uint16_t port = 0;
    command_peer_t *peer = calloc(1, sizeof(*peer));
    assert(peer);
    peer->fd = listen_loopback(&port);
    /* ANNOUNCE, SETUP, RECORD, three SET_PARAMETERs, FLUSH, TEARDOWN */
    peer->expected_requests = 8;
    peer->setup_headers = "Transport: RTP/AVP/UDP;unicast;mode=record;"
                          "server_port=6000;control_port=6001;"
                          "timing_port=6002\r\nSession: 1\r\n";
    pthread_t peer_thread;
    assert(pthread_create(&peer_thread, NULL, run_accepting_command_peer,
                          peer) == 0);

    struct in_addr any = {.s_addr = htonl(INADDR_ANY)};
    struct in_addr loopback = {.s_addr = htonl(INADDR_LOOPBACK)};
    struct raopcl_s *raopcl = raopcl_create(
        any, 0, 0, "0011223344556677", "1", RAOP_ALAC_RAW, 352, latency,
        RAOP_CLEAR, false, "", NULL, "0,1", "0,1,2", NULL, 44100, 16, 2, -144.0f);
    assert(raopcl);
    assert(raop_rtsp_claim());
    assert(raopcl_connect(raopcl, loopback, port, false));

    uint32_t before = (uint32_t)NTP2TS(raopcl_get_ntp(NULL), 44100);
    assert(raopcl_set_daap(raopcl, 4, "minm", 's', "Station", "asar", 's',
                           "Artist", "asal", 's', "Album", "astn", 'i', 1));
    assert(raopcl_set_artwork(raopcl, "image/jpeg",
                              (int)sizeof(k_baseline_jpeg),
                              (char *)k_baseline_jpeg));
    uint32_t after = (uint32_t)NTP2TS(raopcl_get_ntp(NULL), 44100);

    uint64_t start_ntp = raopcl_get_ntp(NULL) + MS2NTP(500);
    assert(raopcl_start_at(raopcl, start_ntp));
    assert(raopcl_set_daap(raopcl, 4, "minm", 's', "Station", "asar", 's',
                           "Artist", "asal", 's', "Album", "astn", 'i', 1));

    assert(raopcl_destroy(raopcl));
    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer->ok);
    assert(peer->request_count == 8);
    assert(strcmp(peer->requests[2].method, "RECORD") == 0);

    /* Before START: now on the stream timeline, plus the latency. */
    for (int i = 3; i < 5; i++) {
        assert(strcmp(peer->requests[i].method, "SET_PARAMETER") == 0);
        assert(peer->requests[i].has_rtptime);
        uint32_t stamp = peer->requests[i].rtptime - latency;
        assert((int32_t)(stamp - before) >= 0);
        assert((int32_t)(after - stamp) >= 0);
    }
    /* After START, before the first frame: the commanded start head. */
    assert(peer->requests[5].has_rtptime);
    assert(peer->requests[5].rtptime ==
           (uint32_t)(NTP2TS(start_ntp, 44100) + latency));

    assert(close(peer->fd) == 0);
    free(peer);
    puts("raopcl metadata before first frame timeline tests passed");
}

/* Length of the DMAP item whose 4-byte tag starts at item. */
static uint32_t dmap_item_len(const uint8_t *item)
{
    uint32_t len;
    memcpy(&len, item + 4, sizeof(len));
    return ntohl(len);
}

/* libraop sizes a DMAP metadata block from its items
 * (patches/libraop-rtsp_client.patch), so a text of several KB, such as a
 * track description sent as the album, goes out whole. */
static void test_raopcl_long_metadata_text(void)
{
    char album[3000];
    memset(album, 'a', sizeof(album) - 1);
    album[sizeof(album) - 1] = '\0';
    const uint32_t album_len = (uint32_t)strlen(album);

    uint16_t port = 0;
    command_peer_t *peer = calloc(1, sizeof(*peer));
    assert(peer);
    peer->fd = listen_loopback(&port);
    /* ANNOUNCE, SETUP, RECORD, SET_PARAMETER, FLUSH, TEARDOWN */
    peer->expected_requests = 6;
    peer->setup_headers = "Transport: RTP/AVP/UDP;unicast;mode=record;"
                          "server_port=6000;control_port=6001;"
                          "timing_port=6002\r\nSession: 1\r\n";
    pthread_t peer_thread;
    assert(pthread_create(&peer_thread, NULL, run_accepting_command_peer,
                          peer) == 0);

    struct in_addr any = {.s_addr = htonl(INADDR_ANY)};
    struct in_addr loopback = {.s_addr = htonl(INADDR_LOOPBACK)};
    struct raopcl_s *raopcl = raopcl_create(
        any, 0, 0, "0011223344556677", "1", RAOP_ALAC_RAW, 352, 88200,
        RAOP_CLEAR, false, "", NULL, "0,1", "0,1,2", NULL, 44100, 16, 2, -144.0f);
    assert(raopcl);
    assert(raop_rtsp_claim());
    assert(raopcl_connect(raopcl, loopback, port, false));
    assert(raopcl_set_daap(raopcl, 4, "minm", 's', "Title", "asar", 's',
                           "Artist", "asal", 's', album, "astn", 'i', 1));
    assert(raopcl_destroy(raopcl));
    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer->ok);
    assert(peer->request_count == 6);

    /* mlit, holding the mikd, minm, asar, asal and astn items */
    const command_peer_request_t *req = &peer->requests[3];
    assert(strcmp(req->method, "SET_PARAMETER") == 0);
    const uint32_t mlit_len = 9 + (8 + 5) + (8 + 6) + (8 + album_len) + 10;
    assert(req->body_len == (int)(8 + mlit_len));
    assert(memcmp(req->body, "mlit", 4) == 0);
    assert(dmap_item_len(req->body) == mlit_len);
    const uint8_t *asal = req->body + 8 + 9 + (8 + 5) + (8 + 6);
    assert(memcmp(asal, "asal", 4) == 0);
    assert(dmap_item_len(asal) == album_len);
    assert(memcmp(asal + 8, album, album_len) == 0);
    assert(memcmp(asal + 8 + album_len, "astn", 4) == 0);

    assert(close(peer->fd) == 0);
    free(peer);
    puts("raopcl long metadata text tests passed");
}

/* A loopback UDP socket standing in for one of a receiver's RTP ports. */
static int bind_loopback_udp(uint16_t *port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    *port = ntohs(addr.sin_port);
    return fd;
}

static void drain_datagrams(int fd)
{
    uint8_t pkt[2048];
    while (recv(fd, pkt, sizeof(pkt), MSG_DONTWAIT) > 0) {
    }
}

/* RTP timestamp of the next packet on the fake receiver's audio port, which
 * must open a stream (marker bit set). */
static uint32_t read_first_audio_rtptime(int fd)
{
    uint8_t pkt[2048];
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    assert(poll(&pfd, 1, 2000) == 1);
    assert(recv(fd, pkt, sizeof(pkt), 0) > 12);
    assert(pkt[0] == 0x80 && pkt[1] == 0xe0);
    return (uint32_t)pkt[4] << 24 | (uint32_t)pkt[5] << 16 |
           (uint32_t)pkt[6] << 8 | pkt[7];
}

/* Send count chunks of silence the way the audio loop does: one per slot
 * raopcl_accept_frames grants. */
static void raopcl_feed(struct raopcl_s *raopcl, int count)
{
    static uint8_t silence[352 * 4];
    uint64_t playtime;
    for (int sent = 0, waits = 0; sent < count;) {
        if (raopcl_accept_frames(raopcl)) {
            assert(raopcl_send_chunk(raopcl, silence, 352, &playtime));
            sent++;
        } else {
            assert(++waits < 2000);
            usleep(1000);
        }
    }
}

/* A receiver drops everything below a FLUSH's rtptime (shairport-sync). A
 * restart after a seek or a pause, commanded less than one latency out, still
 * puts its first audio right on that line, behind a sync packet that maps it
 * to the commanded instant (patches/libraop-raop_client.patch). */
static void test_raopcl_restart_after_flush_on_the_line(void)
{
    uint16_t port = 0, audio_port = 0, ctrl_port = 0;
    int audio = bind_loopback_udp(&audio_port);
    int ctrl = bind_loopback_udp(&ctrl_port);
    char setup_headers[160];
    snprintf(setup_headers, sizeof(setup_headers),
             "Transport: RTP/AVP/UDP;unicast;mode=record;server_port=%u;"
             "control_port=%u;timing_port=6002\r\nSession: 1\r\n",
             audio_port, ctrl_port);
    command_peer_t *peer = calloc(1, sizeof(*peer));
    assert(peer);
    peer->fd = listen_loopback(&port);
    /* ANNOUNCE, SETUP, RECORD, FLUSH (seek), SET_PARAMETER, FLUSH (pause),
     * FLUSH, TEARDOWN */
    peer->expected_requests = 8;
    peer->setup_headers = setup_headers;
    pthread_t peer_thread;
    assert(pthread_create(&peer_thread, NULL, run_accepting_command_peer,
                          peer) == 0);

    struct in_addr any = {.s_addr = htonl(INADDR_ANY)};
    struct in_addr loopback = {.s_addr = htonl(INADDR_LOOPBACK)};
    struct raopcl_s *raopcl = raopcl_create(
        any, 0, 0, "0011223344556677", "1", RAOP_ALAC_RAW, 352, 88200,
        RAOP_CLEAR, false, "", NULL, "0,1", "0,1,2", NULL, 44100, 16, 2, -144.0f);
    assert(raopcl);
    assert(raop_rtsp_claim());
    assert(raopcl_connect(raopcl, loopback, port, false));
    const uint64_t latency_ntp = TS2NTP(raopcl_latency(raopcl), 44100);
    raopcl_feed(raopcl, 20);

    /* Seek as raop_session does: stop, flush, start 500 ms out, which puts
     * the start 1.75 s (latency minus lead) below the flushed head. */
    raopcl_stop(raopcl);
    assert(raopcl_flush(raopcl));
    drain_datagrams(audio);
    drain_datagrams(ctrl);
    uint64_t restart_ntp = raopcl_get_ntp(NULL);
    uint64_t start_ntp = restart_ntp + MS2NTP(500) - latency_ntp;
    assert(raopcl_start_at(raopcl, start_ntp));
    bool held_with_sync = false, meta_sent = false;
    for (int waits = 0; !raopcl_accept_frames(raopcl); waits++) {
        assert(waits < 2000);
        struct pollfd pfd = {.fd = ctrl, .events = POLLIN};
        if (poll(&pfd, 1, 0) == 1) held_with_sync = true;
        /* the server sends a START's metadata right after it */
        if (held_with_sync && !meta_sent)
            meta_sent = raopcl_set_daap(raopcl, 1, "minm", 's', "Title");
        usleep(1000);
    }
    uint64_t released_ntp = raopcl_get_ntp(NULL);
    raopcl_feed(raopcl, 10);
    uint32_t seek_rtptime = read_first_audio_rtptime(audio);
    /* skip a periodic sync (0x80) that raced the flush */
    ntp_sync_t sync;
    do sync = read_ntp_sync(ctrl);
    while (sync.header != 0x90);

    /* Pause and resume 200 ms out as raop_session does: the resume re-sends
     * the backlog from one chunk before its start. */
    raopcl_pause(raopcl);
    assert(raopcl_flush(raopcl));
    drain_datagrams(audio);
    assert(raopcl_start_at(raopcl,
                           raopcl_get_ntp(NULL) + MS2NTP(200) - latency_ntp));
    raopcl_feed(raopcl, 1);
    uint32_t resume_rtptime = read_first_audio_rtptime(audio);

    assert(raopcl_destroy(raopcl));
    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer->ok);
    assert(peer->request_count == 8);
    const command_peer_request_t *seek_flush = &peer->requests[3];
    const command_peer_request_t *seek_meta = &peer->requests[4];
    const command_peer_request_t *pause_flush = &peer->requests[5];
    assert(strcmp(seek_flush->method, "FLUSH") == 0 && seek_flush->has_rtptime);
    assert(strcmp(pause_flush->method, "FLUSH") == 0 && pause_flush->has_rtptime);

    /* The first audio after each restart is on the flushed line, not below. */
    assert(seek_rtptime == seek_flush->rtptime);
    assert(resume_rtptime == pause_flush->rtptime);

    /* The sync for the moved timeline came 50 ms (less rounding) ahead of the
     * audio and maps its first frame to the commanded start. */
    assert(held_with_sync);
    assert(released_ntp - restart_ntp >= MS2NTP(49));
    assert(sync.head == seek_rtptime);
    assert(sync.head - sync.announced == 88200);
    int64_t off = (int64_t)NTP2TS(sync.ntp, 44100) -
                  (int64_t)NTP2TS(start_ntp, 44100);
    assert(off >= -1 && off <= 0);

    /* Metadata sent while the audio is held is stamped on the moved timeline. */
    assert(meta_sent);
    assert(strcmp(seek_meta->method, "SET_PARAMETER") == 0 && seek_meta->has_rtptime);
    assert(seek_meta->rtptime == seek_rtptime + 88200);

    assert(close(peer->fd) == 0);
    assert(close(audio) == 0);
    assert(close(ctrl) == 0);
    free(peer);
    puts("raopcl restart after flush on the line tests passed");
}

#define RAOP_PAIRING_SECRET \
    "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
#define RAOP_AGENT_ITUNES "iTunes/7.6.2 (Windows; N;)"
#define RAOP_AGENT_AIRPLAY "AirPlay/999.0.0"

/* Run a raopcl connect to a receiver of model `am` that rejects the first
 * request, which must be `method` sent as `user_agent`, and tear the failed
 * client down. The receiver answers nothing after that, which the cleanup must
 * not wait for (patches/libraop-raop_client.patch). */
static void raopcl_connect_rejected(char *secret, const char *am,
                                    const char *method, const char *user_agent)
{
    uint16_t port = 0;
    command_peer_t *peer = calloc(1, sizeof(*peer));
    assert(peer);
    peer->fd = listen_loopback(&port);
    peer->expected_requests = 1;
    peer->reject_request = 1;
    pthread_t peer_thread;
    assert(pthread_create(&peer_thread, NULL, run_accepting_command_peer,
                          peer) == 0);

    struct in_addr any = {.s_addr = htonl(INADDR_ANY)};
    struct in_addr loopback = {.s_addr = htonl(INADDR_LOOPBACK)};
    struct raopcl_s *raopcl = raopcl_create(
        any, 0, 0, "0011223344556677", "1", RAOP_ALAC_RAW, 352, 88200,
        RAOP_CLEAR, false, secret, NULL, "0,1", "0,1,2", am, 44100, 16, 2, -144.0f);
    assert(raopcl);
    assert(raop_rtsp_claim());
    uint64_t started = test_monotonic_ms();
    assert(!raopcl_connect(raopcl, loopback, port, false));
    assert(test_monotonic_ms() - started < 5000);
    assert(raopcl_destroy(raopcl));

    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer->ok);
    assert(peer->request_count == 1);
    assert(strcmp(peer->requests[0].method, method) == 0);
    assert(strcmp(peer->requests[0].user_agent, user_agent) == 0);
    assert(close(peer->fd) == 0);
    free(peer);
}

/* libraop starts its timing thread after pair-verify and its control thread
 * after RECORD: a connect that fails earlier tears down only what it started
 * (patches/libraop-raop_client.patch). */
static void test_raopcl_connect_failure_teardown(void)
{
    /* Pair-verify rejected: neither thread runs. */
    raopcl_connect_rejected(RAOP_PAIRING_SECRET, NULL, "POST",
                            RAOP_AGENT_ITUNES);
    /* ANNOUNCE rejected: only the timing thread runs. */
    raopcl_connect_rejected("", NULL, "ANNOUNCE", RAOP_AGENT_ITUNES);
    puts("raopcl connect failure teardown tests passed");
}

/* libraop names its RTSP user agent after the receiver's model: an Apple TV or
 * HomePod is told AirPlay, every other receiver iTunes. */
static void test_raopcl_user_agent(void)
{
    raopcl_connect_rejected(RAOP_PAIRING_SECRET, "AppleTV3,2", "POST",
                            RAOP_AGENT_AIRPLAY);
    raopcl_connect_rejected(RAOP_PAIRING_SECRET, "AudioAccessory5,1", "POST",
                            RAOP_AGENT_AIRPLAY);
    raopcl_connect_rejected(RAOP_PAIRING_SECRET, "AirPort10,115", "POST",
                            RAOP_AGENT_ITUNES);
    puts("raopcl user agent tests passed");
}

/* A connect the system refuses must fail and leave no socket behind. libraop
 * otherwise carries on with its requests on the dead socket, each of which can
 * wait 10 s for an answer (patches/libraop-cross_net.patch,
 * patches/libraop-rtsp_client.patch). */
static void test_rtspcl_connect_refused(void)
{
    uint16_t port = 0;
    assert(close(listen_loopback(&port)) == 0);

    struct in_addr loopback = {.s_addr = htonl(INADDR_LOOPBACK)};
    struct rtspcl_s *rtsp = rtspcl_create("test");
    assert(rtsp);
    assert(!rtspcl_connect(rtsp, loopback, loopback, port, "1"));
    assert(rtspcl_get_serv_sock(rtsp) == -1);
    assert(rtspcl_destroy(rtsp));
    puts("rtspcl refused connect test passed");
}

static void test_info_txt_fallback(void)
{
    /* DNS wire format: [len][key=value]...; the whitespace, NUL and empty
     * entries are dropped. */
    const uint8_t blob[] = {
        15, 'm','o','d','e','l','=','A','u','d','i','o','A','c','c','.',
        5, 'i','g','l','=','1',
        7, 'a','=','b',' ','c','=','d',
        5, 'n','=','a','\0','b',
        0,
        8, 'o','s','v','e','r','s','=','2',
    };
    char *txt = ap2cl_test_txt_from_dns(blob, sizeof(blob));
    assert(txt && strcmp(txt, "model=AudioAcc. igl=1 osvers=2") == 0);
    free(txt);

    /* Malformed or empty blobs yield nothing. */
    const uint8_t overrun[] = { 5, 'a','=','b' };
    assert(!ap2cl_test_txt_from_dns(overrun, sizeof(overrun)));
    const uint8_t only_blank[] = { 0, 0, 3, 'a',' ','b' };
    assert(!ap2cl_test_txt_from_dns(only_blank, sizeof(only_blank)));
    assert(!ap2cl_test_txt_from_dns(blob, 0));

    const uint8_t ho[] = {
        20, 'm','o','d','e','l','=','A','u','d','i','o','A','c','c','e','s','s','o','r','y',
    };
    struct ap2_bplist *bp = ap2_bplist_create();
    ap2_bplist_add_data(bp, "txtAirPlay", ho, sizeof(ho));
    uint8_t *plist = NULL;
    int plen = ap2_bplist_serialize(bp, &plist);
    assert(plen > 0);

    /* No caller TXT: taken from /info, and the Apple model follows. */
    bool apple = false;
    txt = ap2cl_test_adopt_info_txt(NULL, plist, (size_t)plen, &apple);
    assert(txt && strcmp(txt, "model=AudioAccessory") == 0 && apple);
    free(txt);
    txt = ap2cl_test_adopt_info_txt("", plist, (size_t)plen, &apple);
    assert(txt && strcmp(txt, "model=AudioAccessory") == 0);
    free(txt);

    /* A caller-supplied TXT is never replaced. */
    apple = false;
    txt = ap2cl_test_adopt_info_txt("model=Era 100", plist, (size_t)plen, &apple);
    assert(txt && strcmp(txt, "model=Era 100") == 0 && !apple);
    free(txt);

    /* A reply without txtAirPlay changes nothing. */
    assert(!ap2cl_test_adopt_info_txt(NULL, (const uint8_t *)"junk", 4, NULL));
    free(plist);
    ap2_bplist_free(bp);
    puts("ap2_client /info TXT fallback tests passed");
}

static void test_apple_model_resolution(void)
{
    assert(ap2cl_test_apple_model_default(
        "model=AppleTV11,1 features=0x4A7FDFD5,0x3C177FDE", NULL));
    assert(ap2cl_test_apple_model_default(NULL, "AudioAccessory5,1"));
    assert(ap2cl_test_apple_model_default("model=Mac16,10", NULL));
    /* HomePod mini 2: needs SETPEERSX (ap2_build_setpeers). */
    assert(ap2cl_test_apple_model_default("acl=0 model=AudioAccessory11,1 osvers=27.2", NULL));
    /* HomeView. */
    assert(ap2cl_test_apple_model_default("model=HomeAccessory17,1 osvers=27.2", NULL));
    assert(ap2cl_test_apple_model_default(NULL, "HomeAccessory17,1"));
    assert(!ap2cl_test_apple_model_default("model=Era 100", NULL));
    assert(!ap2cl_test_apple_model_default("model=HW-LS60D", NULL));
    assert(!ap2cl_test_apple_model_default(NULL, "Era 100"));
    assert(!ap2cl_test_apple_model_default(NULL, NULL));
    puts("ap2_client apple model resolution tests passed");
}

/* MediaRemote (now-playing + the reverse event channel that carries Siri and
 * touch-surface commands) needs an encrypted session and an Apple receiver.
 * A standalone HomePod with "Everyone on the same network" access pairs
 * transiently, so a transient Apple session must qualify too. */
static void test_mrp_session_eligibility(void)
{
    /* Stored credentials (pair-verified Apple TV / HomePod): eligible, as
     * before. */
    assert(ap2cl_test_mrp_session_eligible(true, true, true));
    assert(ap2cl_test_mrp_session_eligible(true, true, false));
    /* Transient Apple model (a HomePod open to everyone): eligible. */
    assert(ap2cl_test_mrp_session_eligible(true, false, true));
    assert(ap2cl_test_apple_model_default(
        "acl=0 model=AudioAccessory5,1 osvers=27.0", NULL));
    /* Transient third-party speaker (Sonos, WiiM, ...): never. */
    assert(!ap2cl_test_mrp_session_eligible(true, false, false));
    /* No encrypted session (no HAP context): never. */
    assert(!ap2cl_test_mrp_session_eligible(false, true, true));
    assert(!ap2cl_test_mrp_session_eligible(false, false, true));
    puts("ap2_client MediaRemote session eligibility tests passed");
}

/* The pacing window is a duration, so every term scales with the stream rate:
 * the margin held back from the receiver's reported buffer, the default that
 * stands in for a buffer it never reported, and the splice depth that caps
 * both. Same frame counts at 44.1 kHz, ~8.8% more at 48 kHz. */
static void test_pacing_window_rate_scaling(void)
{
    static const struct {
        int rate;
        uint64_t unreported;    /* no latencyMax echoed: the 1.75 s default */
        uint32_t reported;      /* a 2.0 s receiver buffer, in frames */
        uint64_t windowed;      /* that buffer less the 250 ms margin */
        uint32_t under_margin;  /* a buffer no deeper than the margin */
        uint32_t shallow;       /* an 800 ms buffer: under the splice depth */
        uint64_t shallow_win;
        uint64_t splice_depth;  /* 600 ms, the cap on the splice timeline */
    } cases[] = {
        {44100, 77175, 88200, 77175, 4410, 35280, 24255, 26460},
        {48000, 84000, 96000, 84000, 4800, 38400, 26400, 28800},
    };

    ap2_device_info_t device = {
        .name = "pacing test",
        .address = "127.0.0.1",
        .port = 7000,
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ap2_audio_format_t format = {
            .sample_rate = cases[i].rate,
            .bit_depth = 16,
            .channels = 2,
        };
        struct ap2cl_s *client = ap2cl_create(
            &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
        assert(client);
        ap2cl_force_native(client);

        /* Receiver echoes no latencyMax (Sonos, and both Samsung sets in the
         * late-join field logs): the assumed buffer less the margin. */
        assert(ap2cl_test_pacing_window_frames(client) == cases[i].unreported);

        /* A reported buffer: the margin held back scales with the rate too. */
        ap2cl_test_set_dev_latency_max(client, cases[i].reported);
        assert(ap2cl_test_pacing_window_frames(client) == cases[i].windowed);

        /* A buffer inside the margin leaves nothing to hold back, so the
         * default stands rather than underflowing the subtraction. */
        ap2cl_test_set_dev_latency_max(client, cases[i].under_margin);
        assert(ap2cl_test_pacing_window_frames(client) == cases[i].unreported);

        /* On the splice timeline the shallow queue depth caps the window —
         * unless the receiver reports a buffer shallower still, which then
         * caps the room a corrected late join's content skip has to drain. */
        ap2cl_test_set_splice(client, true);
        ap2cl_test_set_dev_latency_max(client, cases[i].reported);
        assert(ap2cl_test_pacing_window_frames(client) == cases[i].splice_depth);
        ap2cl_test_set_dev_latency_max(client, cases[i].shallow);
        assert(ap2cl_test_pacing_window_frames(client) == cases[i].shallow_win);

        assert(ap2cl_destroy(client));
    }
    puts("ap2_client pacing window rate scaling tests passed");
}

/* An explicit depth override outranks the buffer the receiver never reported,
 * but never the one it did: a starving renderer can be given the headroom it
 * needs, while a device that named its limit still bounds the delivery. The
 * depth drives ms-domain consumers (warm lead, clock-verification windows)
 * as well as the frame-domain pacing window, so both are pinned. */
static void test_splice_depth_override_vs_reported_buffer(void)
{
    static const struct {
        int rate;
        uint64_t override_unreported; /* a 3000 ms override, no window echoed */
        uint32_t reported;            /* a 2.0 s receiver buffer, in frames */
        uint64_t override_reported;   /* that buffer less the 250 ms margin */
        uint32_t under_margin;        /* a buffer no deeper than the margin */
    } cases[] = {
        {44100, 132300, 88200, 77175, 4410},
        {48000, 144000, 96000, 84000, 4800},
    };

    ap2_device_info_t device = {
        .name = "depth override test",
        .address = "127.0.0.1",
        .port = 7000,
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ap2_audio_format_t format = {
            .sample_rate = cases[i].rate,
            .bit_depth = 16,
            .channels = 2,
        };
        struct ap2cl_s *client =
            ap2cl_create(&device, &format, NULL, NULL, NULL, NULL, 2000, 100);
        assert(client);
        ap2cl_force_native(client);
        ap2cl_test_set_splice(client, true);

        /* Nothing reported: a 3000 ms override clears the 1.75 s assumed
         * window untouched, in both the frame and the ms domain. */
        ap2cl_set_splice_depth_ms(client, 3000);
        assert(ap2cl_test_pacing_window_frames(client) == cases[i].override_unreported);
        assert(ap2cl_warm_lead_ms(client) == 3000);

        /* A reported 2.0 s buffer clamps the same override to that buffer
         * less the 250 ms margin. */
        ap2cl_test_set_dev_latency_max(client, cases[i].reported);
        assert(ap2cl_test_pacing_window_frames(client) == cases[i].override_reported);
        assert(ap2cl_warm_lead_ms(client) == 1750);

        /* A report at or under the margin leaves nothing to hold back, so it
         * counts as no report and the override stands again. */
        ap2cl_test_set_dev_latency_max(client, cases[i].under_margin);
        assert(ap2cl_test_pacing_window_frames(client) == cases[i].override_unreported);

        assert(ap2cl_destroy(client));
    }
    puts("ap2_client splice depth override tests passed");
}

/* A receiver that reports no window leaves the override unbounded, so the
 * setter bounds it: past the maximum the depth is clamped rather than taken,
 * keeping it inside the caller's EOF drain budget. */
static void test_splice_depth_bounds(void)
{
    ap2_device_info_t device = {
        .name = "depth bounds test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client =
        ap2cl_create(&device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_splice(client, true);

    /* Nothing set yet: the compiled default, itself under the assumed window. */
    assert(ap2cl_warm_lead_ms(client) == 600);

    /* Junk and negatives stay ignored, leaving the default in place. */
    ap2cl_set_splice_depth_ms(client, 0);
    assert(ap2cl_warm_lead_ms(client) == 600);
    ap2cl_set_splice_depth_ms(client, -1750);
    assert(ap2cl_warm_lead_ms(client) == 600);

    /* The maximum itself is taken as given. */
    ap2cl_set_splice_depth_ms(client, 3000);
    assert(ap2cl_warm_lead_ms(client) == 3000);

    /* Beyond it the depth is clamped, not truncated to junk or refused: the
     * pacing window follows the clamped depth, not the value asked for. */
    ap2cl_set_splice_depth_ms(client, 60000);
    assert(ap2cl_warm_lead_ms(client) == 3000);
    assert(ap2cl_test_pacing_window_frames(client) == 132300);

    /* A clamped depth is still an override, so it outranks the assumed window
     * and a reported buffer still clamps it further. */
    ap2cl_test_set_dev_latency_max(client, 88200);
    assert(ap2cl_warm_lead_ms(client) == 1750);

    assert(ap2cl_destroy(client));
    puts("ap2_client splice depth bounds tests passed");
}

/* A start committed before the receiver's first timing probe arms the
 * post-commit verification; the poll then verifies, corrects forward, or
 * closes the window, exactly once per commit. */
static void test_clock_verified_anchor(void)
{
    ap2_device_info_t device = {
        .name = "clock test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=Era 100",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_splice(client, true);
    ap2cl_test_set_use_ptp(client, true);
    ap2_clock_verify_event_t ev;

    /* Cold clock at commit: the commanded instant stands, verification arms. */
    uint64_t start_ms = test_now_unix_ms() + 5000;
    uint64_t at = 0;
    assert(ap2cl_start(client, start_ms, &at) == AP2_COMMIT_OK);
    assert(at == start_ms);
    assert(ap2cl_clock_verify_armed(client));

    /* No probe yet and a wide-open window: nothing to report. */
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_IDLE);
    assert(ap2cl_clock_verify_armed(client));

    /* A streak whose lock window ends before the anchor verifies it. */
    ap2cl_test_inject_clock_exchange(client, 2, 100, 0);
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_VERIFIED);
    assert(ev.margin_ms > 3000 && ev.margin_ms < 4000);
    assert(!ap2cl_clock_verify_armed(client));
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_IDLE);

    /* An origin start short of readiness is observed, never moved. */
    start_ms = test_now_unix_ms() + 1200;
    assert(ap2cl_start(client, start_ms, &at) == AP2_COMMIT_OK);
    assert(ap2cl_clock_verify_armed(client));
    uint64_t origin_head = ap2cl_test_head_ts(client);
    ap2cl_test_inject_clock_exchange(client, 1, 0, 0);
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_UNVERIFIED);
    assert(ap2cl_test_head_ts(client) == origin_head);
    assert(!ap2cl_clock_verify_armed(client));

    /* A join-marked start short of readiness withholds its ack and moves the
     * still-unsent line forward onto readiness exactly — no round-trip slack
     * on top, since the caller commits nothing back — with the wire head
     * following. The event carries the ack, so the caller maps its content
     * onto the acked instant and NO cut is taken: doing both would advance the
     * content twice. The 1.2 s anchor falls 50 ms short of the 1.25 s lock
     * window the injected streak starts. */
    start_ms = test_now_unix_ms() + 1200;
    ap2cl_set_start_join(client, true);
    assert(ap2cl_start(client, start_ms, &at) == AP2_COMMIT_OK);
    assert(at == start_ms);
    assert(ap2cl_clock_verify_armed(client));
    assert(ap2cl_start_ack_deferred(client));
    assert(ap2cl_content_skip_bytes(client) == 0);
    ap2cl_test_inject_clock_exchange(client, 1, 0, 0);
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_CORRECTED);
    assert(ev.start_ack);
    assert(ev.from_unix_ms == start_ms);
    assert(ev.at_unix_ms >= start_ms + 50);
    assert(ev.at_unix_ms < start_ms + 150);
    assert(ev.content_cut_ms == 0);
    assert(ap2cl_content_skip_bytes(client) == 0);
    uint64_t head_ms_at_rate =
        ap2cl_test_head_ts(client) * 1000ULL / format.sample_rate;
    assert(head_ms_at_rate + 5 > ev.at_unix_ms &&
           head_ms_at_rate < ev.at_unix_ms + 5);
    /* Answered exactly once: the flag is consumed with the result, so a second
     * poll can neither re-deliver it nor produce another event. */
    assert(!ap2cl_start_ack_deferred(client));
    assert(!ap2cl_clock_verify_armed(client));
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_IDLE);
    assert(!ev.start_ack);

    /* The fallback: a join re-anchored through resume acks at commit, so a
     * later correction takes the cut instead — the caller already mapped its
     * content to the instant it was acked. */
    start_ms = test_now_unix_ms() + 1200;
    ap2cl_set_start_join(client, true);
    assert(ap2cl_resume(client, start_ms, &at) == AP2_COMMIT_OK);
    assert(ap2cl_clock_verify_armed(client));
    assert(!ap2cl_start_ack_deferred(client));
    ap2cl_test_inject_clock_exchange(client, 1, 0, 0);
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_CORRECTED);
    assert(!ev.start_ack);
    assert(ev.content_cut_ms == ev.at_unix_ms - ev.from_unix_ms);
    /* 16-bit stereo: 4 bytes per input frame. */
    assert(ap2cl_content_skip_bytes(client) ==
           ev.content_cut_ms * format.sample_rate / 1000 * 4);
    ap2cl_content_skip_consume(client, 128);
    assert(ap2cl_content_skip_bytes(client) ==
           ev.content_cut_ms * format.sample_rate / 1000 * 4 - 128);

    /* A new commit clears an undrained cut. */
    assert(ap2cl_start(client, 0, &at) == AP2_COMMIT_OK);
    assert(ap2cl_content_skip_bytes(client) == 0);

    /* So does a flush, and every other reset of the corrected timeline. */
    start_ms = test_now_unix_ms() + 1200;
    ap2cl_set_start_join(client, true);
    assert(ap2cl_resume(client, start_ms, &at) == AP2_COMMIT_OK);
    ap2cl_test_inject_clock_exchange(client, 1, 0, 0);
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_CORRECTED);
    assert(ap2cl_content_skip_bytes(client) > 0);
    assert(ap2cl_flush(client));
    assert(ap2cl_content_skip_bytes(client) == 0);

    /* A disarm before the verification resolves drops both flags together:
     * that is how the audio loop knows the withheld ack will never be
     * answered and must emit it with the instant that stands. */
    start_ms = test_now_unix_ms() + 1500;
    ap2cl_set_start_join(client, true);
    assert(ap2cl_start(client, start_ms, &at) == AP2_COMMIT_OK);
    assert(ap2cl_clock_verify_armed(client));
    assert(ap2cl_start_ack_deferred(client));
    assert(ap2cl_flush(client));
    assert(!ap2cl_clock_verify_armed(client));
    assert(!ap2cl_start_ack_deferred(client));

    /* An origin start never withholds its ack: it is acked at commit and the
     * verification only observes. */
    start_ms = test_now_unix_ms() + 1200;
    assert(ap2cl_start(client, start_ms, &at) == AP2_COMMIT_OK);
    assert(ap2cl_clock_verify_armed(client));
    assert(!ap2cl_start_ack_deferred(client));
    ap2cl_test_inject_clock_exchange(client, 1, 0, 0);
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_UNVERIFIED);
    assert(!ev.start_ack);

    /* The Apple fast bound (third exchange + settle) verifies an anchor the
     * full lock window would have corrected. */
    ap2cl_test_set_apple_model(client, true);
    start_ms = test_now_unix_ms() + 1200;
    assert(ap2cl_start(client, start_ms, &at) == AP2_COMMIT_OK);
    ap2cl_test_inject_clock_exchange(client, 3, 0, 0);
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_VERIFIED);
    assert(!ap2cl_clock_verify_armed(client));
    ap2cl_test_set_apple_model(client, false);

    /* A join whose anchor the receiver can already seat is acked at the
     * instant it committed to — the ack is withheld for the answer, not for a
     * correction. */
    ap2cl_test_set_apple_model(client, true);
    start_ms = test_now_unix_ms() + 1500;
    ap2cl_set_start_join(client, true);
    assert(ap2cl_start(client, start_ms, &at) == AP2_COMMIT_OK);
    assert(ap2cl_start_ack_deferred(client));
    ap2cl_test_inject_clock_exchange(client, 3, 400, 200);
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_VERIFIED);
    assert(ev.start_ack);
    assert(ev.at_unix_ms == start_ms);
    assert(ap2cl_content_skip_bytes(client) == 0);
    ap2cl_test_set_apple_model(client, false);

    /* Audio already on the wire closes the window: without a probe the
     * anchor stands unverified... */
    start_ms = test_now_unix_ms() + 5000;
    assert(ap2cl_start(client, start_ms, &at) == AP2_COMMIT_OK);
    ap2cl_test_bump_audio_sent(client);
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_UNVERIFIED);
    assert(!ap2cl_clock_verify_armed(client));

    /* ...and even a join cannot move a line with audio already on it. That
     * terminal outcome still answers the withheld ack, with the instant that
     * stands, so the caller is never left waiting on it. */
    start_ms = test_now_unix_ms() + 1200;
    ap2cl_set_start_join(client, true);
    assert(ap2cl_start(client, start_ms, &at) == AP2_COMMIT_OK);
    assert(ap2cl_start_ack_deferred(client));
    uint64_t head_before = ap2cl_test_head_ts(client);
    ap2cl_test_bump_audio_sent(client);
    ap2cl_test_inject_clock_exchange(client, 1, 0, 0);
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_UNVERIFIED);
    assert(ev.start_ack);
    assert(ev.at_unix_ms == start_ms);
    assert(ap2cl_test_head_ts(client) == head_before);
    assert(ap2cl_content_skip_bytes(client) == 0);
    assert(!ap2cl_clock_verify_armed(client));

    /* An anchor without room to act before the fill never arms — and a join
     * that never arms never withholds its ack, or nothing would emit it. */
    ap2cl_set_start_join(client, true);
    assert(ap2cl_start(client, 0, &at) == AP2_COMMIT_OK);
    assert(!ap2cl_clock_verify_armed(client));
    assert(!ap2cl_start_ack_deferred(client));

    /* A flush disarms a pending verification. */
    start_ms = test_now_unix_ms() + 5000;
    assert(ap2cl_start(client, start_ms, &at) == AP2_COMMIT_OK);
    assert(ap2cl_clock_verify_armed(client));
    assert(ap2cl_flush(client));
    assert(!ap2cl_clock_verify_armed(client));

    ap2cl_destroy(client);
    puts("ap2_client clock verified anchor tests passed");
}

enum { ANCHOR_PEER_MAX_REQUESTS = 6 };

typedef struct {
    int fd;
    int requests;       /* SETRATEANCHORTIME/FLUSHBUFFERED requests to serve */
    int refuse;         /* index of the one request answered 400, or -1 */
    bool refuse_every;  /* answer every request 400 */
    int hold_ms;        /* hold each 400 this long, as a receiver whose clock
                         * is still locking does */
    int hold_ms_at[ANCHOR_PEER_MAX_REQUESTS];   /* per request, over hold_ms */
    int served;         /* requests read in full */
    bool ok;
    uint64_t rtp[ANCHOR_PEER_MAX_REQUESTS];
    uint64_t rate[ANCHOR_PEER_MAX_REQUESTS];
    uint64_t anchor_ms[ANCHOR_PEER_MAX_REQUESTS];
    bool flush[ANCHOR_PEER_MAX_REQUESTS];   /* it was a FLUSHBUFFERED */
    uint64_t flush_until_seq;   /* from the last FLUSHBUFFERED */
} anchor_peer_t;

/* Serve SETRATEANCHORTIME requests, refusing one as a receiver does before
 * its clock is seated, and record what each one anchors. A FLUSHBUFFERED is
 * answered too, recording its cut point. */
static void *run_anchor_peer(void *arg)
{
    anchor_peer_t *peer = arg;
    peer->ok = false;
    for (int request = 0; request < peer->requests; request++) {
        uint8_t buffer[4096];
        size_t fill = 0;
        char *body = NULL;
        while (!body) {
            ssize_t n = read(peer->fd, buffer + fill, sizeof(buffer) - fill - 1);
            if (n <= 0) return NULL;
            fill += (size_t)n;
            buffer[fill] = 0;
            body = strstr((char *)buffer, "\r\n\r\n");
        }
        body += 4;
        int cseq = 0;
        int body_len = 0;
        char *cseq_header = strstr((char *)buffer, "\r\nCSeq: ");
        char *len_header = strstr((char *)buffer, "\r\nContent-Length: ");
        bool flush = strncmp((char *)buffer, "FLUSHBUFFERED ", 14) == 0;
        if ((!flush &&
             strncmp((char *)buffer, "SETRATEANCHORTIME ", 18) != 0) ||
            !cseq_header || sscanf(cseq_header, "\r\nCSeq: %d", &cseq) != 1 ||
            !len_header ||
            sscanf(len_header, "\r\nContent-Length: %d", &body_len) != 1)
            return NULL;
        size_t header_len = (size_t)(body - (char *)buffer);
        while (fill < header_len + (size_t)body_len) {
            ssize_t n = read(peer->fd, buffer + fill, sizeof(buffer) - fill - 1);
            if (n <= 0) return NULL;
            fill += (size_t)n;
        }
        peer->flush[request] = flush;
        if (flush) {
            if (!ap2_bplist_find_uint((uint8_t *)body, (size_t)body_len,
                                      "flushUntilSeq", &peer->flush_until_seq))
                return NULL;
        } else {
            uint64_t secs = 0, frac = 0, flags = 1;
            /* HomePod OS 27 refuses an anchor without networkTimeFlags
             * (400). */
            if (!ap2_bplist_find_uint((uint8_t *)body, (size_t)body_len,
                                      "networkTimeFlags", &flags) ||
                flags != 0 ||
                !ap2_bplist_find_uint((uint8_t *)body, (size_t)body_len,
                                      "rtpTime", &peer->rtp[request]) ||
                !ap2_bplist_find_uint((uint8_t *)body, (size_t)body_len,
                                      "rate", &peer->rate[request]) ||
                !ap2_bplist_find_uint((uint8_t *)body, (size_t)body_len,
                                      "networkTimeSecs", &secs) ||
                !ap2_bplist_find_uint((uint8_t *)body, (size_t)body_len,
                                      "networkTimeFrac", &frac))
                return NULL;
            peer->anchor_ms[request] =
                secs * 1000ULL + (((frac >> 32) * 1000ULL) >> 32);
        }
        peer->served = request + 1;
        bool refused = peer->refuse_every || request == peer->refuse;
        int hold_ms = peer->hold_ms_at[request] ? peer->hold_ms_at[request]
                                                : peer->hold_ms;
        if (refused && hold_ms) usleep((useconds_t)hold_ms * 1000);
        char response[96];
        int response_len = snprintf(
            response, sizeof(response),
            "RTSP/1.0 %s\r\nCSeq: %d\r\nContent-Length: 0\r\n\r\n",
            refused ? "400 Bad Request" : "200 OK", cseq);
        /* an answer held past the client's timeout meets a shut-down channel:
         * that has to fail the write, not kill the test with SIGPIPE */
#ifdef MSG_NOSIGNAL
        ssize_t sent = send(peer->fd, response, (size_t)response_len,
                            MSG_NOSIGNAL);
#else
        ssize_t sent = write(peer->fd, response, (size_t)response_len);
#endif
        if (sent != response_len)
            return NULL;
    }
    peer->ok = true;
    return NULL;
}

/* A buffered start whose anchor is refused once acks the instant the retry
 * actually scheduled, and its head moves to that instant. */
static void test_buffered_anchor_retry_acks_scheduled_instant(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    anchor_peer_t peer = {.fd = sockets[1], .requests = 2, .refuse = 0};
    pthread_t peer_thread;
    assert(pthread_create(
               &peer_thread, NULL, run_anchor_peer, &peer) == 0);

    ap2_device_info_t device = {
        .name = "buffered anchor test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_use_buffered(client, true);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);

    uint64_t at = 0;
    assert(ap2cl_start(client, 0, &at) == AP2_COMMIT_OK);
    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.ok);
    int64_t ack_error_ms = (int64_t)at - (int64_t)peer.anchor_ms[1];
    assert(ack_error_ms >= -10 && ack_error_ms <= 10);
    int64_t head_error_frames = (int64_t)ap2cl_test_head_ts(client) -
                                (int64_t)(at * format.sample_rate / 1000);
    assert(head_error_frames >= -441 && head_error_frames <= 441);

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
}

/* An anchor retried after a refusal lands the retry lead past the try the
 * receiver accepts, while the first try keeps the caller's instant even inside
 * that lead. */
static void test_buffered_anchor_retry_lead(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    anchor_peer_t peer = {.fd = sockets[1], .requests = 2, .refuse = 0};
    pthread_t peer_thread;
    assert(pthread_create(
               &peer_thread, NULL, run_anchor_peer, &peer) == 0);

    ap2_device_info_t device = {
        .name = "buffered anchor lead test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_use_buffered(client, true);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);

    uint64_t before = test_now_unix_ms();
    uint64_t start_ms = before + 400;
    uint64_t at = 0;
    assert(ap2cl_start(client, start_ms, &at) == AP2_COMMIT_OK);
    uint64_t after = test_now_unix_ms();
    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.ok);
    int64_t first_error_ms = (int64_t)peer.anchor_ms[0] - (int64_t)start_ms;
    assert(first_error_ms >= -10 && first_error_ms <= 10);
    /* The retry samples the clock a retry interval (500 ms) after the call
     * began at the earliest and before it returned at the latest. */
    assert(peer.anchor_ms[1] >= before + 500 + 750 - 1);
    assert(peer.anchor_ms[1] <= after + 750);
    int64_t ack_error_ms = (int64_t)at - (int64_t)peer.anchor_ms[1];
    assert(ack_error_ms >= -10 && ack_error_ms <= 10);

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client buffered anchor retry lead tests passed");
}

static struct ap2cl_s *anchor_test_client(int fd)
{
    ap2_device_info_t device = {
        .name = "buffered anchor hold test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_use_buffered(client, true);
    ap2cl_test_attach_rtsp_socket(client, fd);
    return client;
}

/* A receiver that holds its anchor answer until its clock has locked, and
 * then refuses it after more than the 2 s control budget (an Edifier MS50A),
 * still gets its retry: the start succeeds on the next try. */
static void test_buffered_anchor_held_answer(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    anchor_peer_t peer = {
        .fd = sockets[1], .requests = 2, .refuse = 0, .hold_ms = 2100};
    pthread_t peer_thread;
    assert(pthread_create(
               &peer_thread, NULL, run_anchor_peer, &peer) == 0);
    struct ap2cl_s *client = anchor_test_client(sockets[0]);

    uint64_t at = 0;
    assert(ap2cl_start(client, 0, &at) == AP2_COMMIT_OK);
    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.ok);
    int64_t ack_error_ms = (int64_t)at - (int64_t)peer.anchor_ms[1];
    assert(ack_error_ms >= -10 && ack_error_ms <= 10);

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client buffered anchor held answer tests passed");
}

/* Tries whose answers are held stop within the anchor window: two 400s held
 * 2.5 s each leave no room for a third try, so the start fails well before
 * the server's 7 s start wait instead of retrying on. */
static void test_buffered_anchor_window_bounds_retries(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    anchor_peer_t peer = {
        .fd = sockets[1], .requests = 2, .refuse = -1, .refuse_every = true,
        .hold_ms = 2500};
    pthread_t peer_thread;
    assert(pthread_create(
               &peer_thread, NULL, run_anchor_peer, &peer) == 0);
    struct ap2cl_s *client = anchor_test_client(sockets[0]);

    uint64_t began = test_monotonic_ms();
    uint64_t at = 0;
    assert(ap2cl_start(client, 0, &at) == AP2_COMMIT_FAILED);
    uint64_t took = test_monotonic_ms() - began;
    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.ok);
    assert(took >= 5000 && took <= 6100);
    /* no third try went out */
    uint8_t byte;
    assert(recv(sockets[1], &byte, 1, MSG_DONTWAIT) < 0 &&
           (errno == EAGAIN || errno == EWOULDBLOCK));

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client buffered anchor window tests passed");
}

/* A try waits for its answer only as long as the anchor window has left: a
 * second try sent ~3.5 s in, whose answer is held 3.5 s, gives up when the
 * window ends at 6 s instead of waiting its full per-try timeout. */
static void test_buffered_anchor_try_gets_what_is_left(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    anchor_peer_t peer = {
        .fd = sockets[1], .requests = 2, .refuse = -1, .refuse_every = true,
        .hold_ms_at = {3000, 3500}};
    pthread_t peer_thread;
    assert(pthread_create(
               &peer_thread, NULL, run_anchor_peer, &peer) == 0);
    struct ap2cl_s *client = anchor_test_client(sockets[0]);

    uint64_t began = test_monotonic_ms();
    uint64_t at = 0;
    assert(ap2cl_start(client, 0, &at) == AP2_COMMIT_FAILED);
    uint64_t took = test_monotonic_ms() - began;
    /* the window ends at 6 s; the held answer would have come at ~7 s */
    assert(took >= 5800 && took <= 6400);
    assert(pthread_join(peer_thread, NULL) == 0);
    /* both tries went out; the late answer may find the channel shut down
     * already (Linux refuses that write), so it need not go through */
    assert(peer.served == 2);

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client buffered anchor remaining window tests passed");
}

/* A buffered resume whose anchor is accepted late still anchors the frame the
 * receiver holds: the wire head stays put and only the schedule moves later. */
static void test_buffered_resume_anchor_retry_keeps_held_frame(void)
{
    enum { QUEUED = 8 * 352 };
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    int data_fd = dup(sockets[0]);
    assert(data_fd >= 0);
    anchor_peer_t peer = {.fd = sockets[1], .requests = 4, .refuse = 2};
    pthread_t peer_thread;
    assert(pthread_create(
               &peer_thread, NULL, run_anchor_peer, &peer) == 0);

    ap2_device_info_t device = {
        .name = "buffered resume test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_splice(client, false);
    ap2cl_test_set_use_buffered(client, true);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);

    uint64_t at = 0;
    assert(ap2cl_start(client, test_now_unix_ms() + 5000, &at) == AP2_COMMIT_OK);
    ap2cl_test_set_buffered_sock(client, data_fd);
    /* The write head runs ahead of the still-future anchor, so the pause
     * freezes on the anchor frame with QUEUED frames held behind it. */
    ap2cl_test_set_head_ts(client, ap2cl_test_head_ts(client) + QUEUED);
    ap2cl_pause(client);
    uint32_t wire_rtp = ap2cl_test_rtp_timestamp(client);

    uint64_t before_ts = test_now_unix_ms() * format.sample_rate / 1000;
    ap2cl_play(client);
    uint64_t after_ts = test_now_unix_ms() * format.sample_rate / 1000;
    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.ok);
    assert(peer.rate[1] == 0 && peer.rate[2] == 1 && peer.rate[3] == 1);

    uint32_t paused_rtp = (uint32_t)peer.rtp[0];
    assert(peer.rtp[1] == paused_rtp);
    assert(wire_rtp == paused_rtp + QUEUED);
    assert(peer.rtp[3] == paused_rtp);
    assert(peer.rtp[2] == peer.rtp[3]);
    assert(ap2cl_test_rtp_timestamp(client) == wire_rtp);

    /* The retry moved the head the retry lead past its own clock sample, which
     * came a retry interval after the resume plan; one minimum lead of slack
     * bounds it from above. */
    uint64_t lead = 250 * format.sample_rate / 1000;
    uint64_t retry_lead = 750 * format.sample_rate / 1000;
    uint64_t head = ap2cl_test_head_ts(client);
    assert(head > before_ts + 2 * lead + retry_lead + QUEUED);
    assert(head < after_ts + retry_lead + lead + QUEUED);

    /* Re-deriving the wire head from the moved head through the shifted offset
     * lands on the same frame. */
    ap2cl_test_set_head_ts(client, head);
    assert(ap2cl_test_rtp_timestamp(client) == wire_rtp);

    ap2cl_test_set_buffered_sock(client, -1);
    ap2cl_test_detach_rtsp_socket(client);
    assert(close(data_fd) == 0);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client buffered resume anchor retry tests passed");
}

/* A buffered flush names its cut point in the numbering receivers read from
 * a buffered packet (RTP header bytes 1-3 below the marker bit). Receivers
 * drop packets until they reach flushUntilSeq, so any other numbering leaves
 * them silent for the rest of the session. */
static void test_buffered_flush_names_wire_sequence(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    anchor_peer_t peer = {.fd = sockets[1], .requests = 3, .refuse = -1};
    pthread_t peer_thread;
    assert(pthread_create(
               &peer_thread, NULL, run_anchor_peer, &peer) == 0);

    ap2_device_info_t device = {
        .name = "buffered flush test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 48000,
        .bit_depth = 24,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_splice(client, false);
    ap2cl_test_set_use_buffered(client, true);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);
    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);

    /* The marker bit flags only the first packet; the number below it is the
     * same either way. */
    uint8_t first[12], next[12];
    ap2cl_test_set_first_packet(client, true);
    ap2cl_test_buffered_rtp_header(client, first);
    ap2cl_test_set_first_packet(client, false);
    ap2cl_test_buffered_rtp_header(client, next);
    assert(first[0] == 0x80 && next[0] == 0x80);
    assert(first[1] == (next[1] | 0x80) && !(next[1] & 0x80));
    assert(memcmp(first + 2, next + 2, 10) == 0);
    uint32_t wire_seq = ((uint32_t)next[1] << 16) |
                        ((uint32_t)next[2] << 8) | next[3];

    assert(ap2cl_flush(client));
    /* the peer gives up instead of waiting when a request stays out */
    assert(shutdown(sockets[0], SHUT_WR) == 0);
    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.ok);
    assert(peer.flush_until_seq == wire_seq);

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client buffered flush wire sequence tests passed");
}

/* AAC goes only to a receiver that lists it for its buffered stream and is
 * known to play it; any other session keeps the ALAC stream it had. */
static void test_aac_codec_choice(void)
{
    enum { AAC_44 = 1 << 22, AAC_48 = 1 << 23, ALAC_44 = 1 << 18, ALAC_48 = 1 << 20 };
    /* features: SupportsBufferedAudio (bit 40) + SupportsPTP (bit 41) */
    const char *homepod = "model=AudioAccessory5,1 features=0x0,0x300";
    const char *sonos = "model=Port features=0x0,0x300";
    const char *apple_tv = "model=AppleTV14,1 features=0x0,0x300";
    const char *realtime_only = "model=Port features=0x0,0x200";
    const uint64_t both = AAC_44 | AAC_48;
    const struct {
        const char *txt;
        bool requested;
        bool ptp;
        const char *env;      /* CLIAIRPLAY_BUFFERED */
        int sample_rate;
        int channels;
        uint64_t listed;      /* bufferStream table, 0 = none in /info */
        uint64_t sent;        /* the audioFormat the session settles on */
        uint64_t available;
    } cases[] = {
        {homepod, true, true, NULL, 44100, 2, both | ALAC_44, AAC_44, both},
        {homepod, true, true, NULL, 48000, 2, both | ALAC_44, AAC_48, both},
        {sonos, true, true, NULL, 44100, 2, both | ALAC_44, AAC_44, both},
        /* not asked for: reported, not sent */
        {homepod, false, true, NULL, 44100, 2, both, ALAC_44, both},
        {apple_tv, true, true, NULL, 44100, 2, both, ALAC_44, 0},
        {realtime_only, true, true, NULL, 44100, 2, both, ALAC_44, 0},
        {homepod, true, false, NULL, 44100, 2, both, ALAC_44, 0},
        {homepod, true, true, "0", 44100, 2, both, ALAC_44, 0},
        {homepod, true, true, NULL, 48000, 2, AAC_44, ALAC_48, AAC_44},
        {homepod, true, true, NULL, 44100, 2, ALAC_44, ALAC_44, 0},
        {homepod, true, true, NULL, 44100, 2, 0, ALAC_44, 0},
        {homepod, true, true, NULL, 44100, 1, both, ALAC_44, 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ap2_device_info_t device = {
            .name = "codec test",
            .address = "127.0.0.1",
            .port = 7000,
            .txt_records = (char *)cases[i].txt,
        };
        ap2_audio_format_t format = {
            .sample_rate = cases[i].sample_rate,
            .bit_depth = 16,
            .channels = cases[i].channels,
        };
        struct ap2cl_s *client = ap2cl_create(
            &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
        assert(client);
        ap2cl_force_native(client);
        ap2cl_test_set_splice(client, true);
        ap2cl_test_set_use_ptp(client, cases[i].ptp);
        ap2cl_set_aac(client, cases[i].requested);
        if (cases[i].env) setenv("CLIAIRPLAY_BUFFERED", cases[i].env, 1);
        ap2cl_test_settle_codec(client, cases[i].listed);
        unsetenv("CLIAIRPLAY_BUFFERED");

        ap2_format_capabilities_t caps;
        ap2cl_format_capabilities(client, &caps);
        assert(caps.requested == cases[i].sent);
        assert(caps.aac_formats == cases[i].available);
        assert(caps.buffered_formats == cases[i].listed);
        /* AAC leaves the splice timeline for the buffered stream, whose SSRC
         * names the format; ALAC stays on the timeline it had. */
        bool aac = cases[i].sent & both;
        assert((ap2cl_warm_lead_ms(client) == 0) == aac);
        assert((ap2cl_encoder_tail_frames(client) > 0) == aac);
        uint8_t header[12];
        ap2cl_test_buffered_rtp_header(client, header);
        if (aac) assert(header[8] == (cases[i].sent == AAC_44 ? 22 : 23));
        assert(ap2cl_destroy(client));
    }
    puts("ap2_client AAC codec choice tests passed");
}

/* Send chunks of audio and read the packets they complete from the receiver's
 * end of the data connection. Returns how many there were. */
static int send_aac_chunks(struct ap2cl_s *client, int fd, int chunks,
                           uint32_t rtp[], int max)
{
    static uint8_t pcm[352 * 4];
    for (size_t i = 0; i < sizeof(pcm); i++) pcm[i] = (uint8_t)(i * 37 % 61);
    ap2cl_test_set_audio_key(client, true);
    for (int i = 0; i < chunks; i++)
        assert(ap2cl_send_chunk(client, pcm, 352) == AP2_SEND_SENT);
    ap2cl_test_set_audio_key(client, false);
    int count = 0;
    uint8_t prefix[2];
    while (recv(fd, prefix, 2, MSG_DONTWAIT) == 2) {
        uint8_t packet[4096];
        size_t len = ((size_t)prefix[0] << 8 | prefix[1]) - 2;
        assert(len > 12 && len <= sizeof(packet) && count < max);
        assert(read(fd, packet, len) == (ssize_t)len);
        rtp[count++] = (uint32_t)packet[4] << 24 | (uint32_t)packet[5] << 16 |
                       (uint32_t)packet[6] << 8 | packet[7];
    }
    return count;
}

/* AAC packets are stamped with the audio they decode to. A held pause keeps
 * the sequence going; a flush starts a new one at the new anchor, with
 * nothing in it from before the cut. */
static void test_aac_unit_timestamps(void)
{
    enum { UNIT = 1024, MAX = 16 };
    int control[2], data[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, control) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, data) == 0);
    anchor_peer_t peer = {.fd = control[1], .requests = 6, .refuse = -1};
    pthread_t peer_thread;
    assert(pthread_create(&peer_thread, NULL, run_anchor_peer, &peer) == 0);

    struct ap2cl_s *client = anchor_test_client(control[0]);
    ap2cl_test_set_splice(client, false);
    ap2cl_test_set_use_ptp(client, true);
    ap2cl_set_aac(client, true);
    setenv("CLIAIRPLAY_BUFFERED", "1", 1);
    ap2cl_test_settle_codec(client, 1 << 22);
    unsetenv("CLIAIRPLAY_BUFFERED");
    ap2cl_test_set_use_ptp(client, false);

    uint32_t rtp[MAX];
    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);
    ap2cl_test_set_buffered_sock(client, data[0]);
    int count = send_aac_chunks(client, data[1], 20, rtp, MAX);
    assert(count == 20 * 352 / UNIT - 1);
    uint32_t start = (uint32_t)peer.rtp[0];
    for (int i = 0; i < count; i++)
        assert(rtp[i] == start + (uint32_t)((i - 1) * UNIT));
    uint32_t last = rtp[count - 1];

    ap2cl_pause(client);
    ap2cl_play(client);
    count = send_aac_chunks(client, data[1], 10, rtp, MAX);
    assert(count > 0 && rtp[0] == last + UNIT);
    uint32_t head = ap2cl_test_rtp_timestamp(client);
    assert(head == start + 30 * 352);

    assert(ap2cl_flush(client));
    assert(ap2cl_resume(client, 0, NULL) == AP2_COMMIT_OK);
    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.ok);
    uint32_t restart = (uint32_t)peer.rtp[5];
    assert((int32_t)(restart - head) >= 4410);
    count = send_aac_chunks(client, data[1], 20, rtp, MAX);
    assert(count == 20 * 352 / UNIT - 1);
    for (int i = 0; i < count; i++)
        assert(rtp[i] == restart + (uint32_t)((i - 1) * UNIT));

    ap2cl_test_set_buffered_sock(client, -1);
    ap2cl_test_detach_rtsp_socket(client);
    for (int i = 0; i < 2; i++)
        assert(close(control[i]) == 0 && close(data[i]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client AAC unit timestamp tests passed");
}

/* A buffered flush stops an anchored receiver with a rate-0 anchor before it
 * discards the audio, and discards it also when the rate 0 is refused. Nothing
 * is anchored after that: another flush is only the discard, and the next
 * start sends a rate-1 anchor. */
static void test_buffered_flush_stops_playback_first(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    anchor_peer_t peer = {.fd = sockets[1], .requests = 5, .refuse = 1};
    pthread_t peer_thread;
    assert(pthread_create(
               &peer_thread, NULL, run_anchor_peer, &peer) == 0);

    ap2_device_info_t device = {
        .name = "buffered flush order test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_splice(client, false);
    ap2cl_test_set_use_buffered(client, true);
    ap2cl_test_attach_rtsp_socket(client, sockets[0]);

    assert(ap2cl_start(client, 0, NULL) == AP2_COMMIT_OK);
    assert(ap2cl_flush(client));
    assert(ap2cl_flush(client));
    assert(ap2cl_resume(client, 0, NULL) == AP2_COMMIT_OK);
    assert(shutdown(sockets[0], SHUT_WR) == 0);
    assert(pthread_join(peer_thread, NULL) == 0);
    assert(peer.ok);
    assert(!peer.flush[0] && peer.rate[0] == 1);
    assert(!peer.flush[1] && peer.rate[1] == 0);
    assert(peer.flush[2] && peer.flush[3]);
    assert(!peer.flush[4] && peer.rate[4] == 1);

    ap2cl_test_detach_rtsp_socket(client);
    assert(close(sockets[0]) == 0);
    assert(close(sockets[1]) == 0);
    assert(ap2cl_destroy(client));
    puts("ap2_client buffered flush order tests passed");
}

/* Readiness reported from connect, so a caller can plan a join anchor the
 * receiver can actually meet instead of guessing a headroom. */
static void test_clock_readiness_report(void)
{
    ap2_device_info_t device = {
        .name = "readiness test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=Era 100",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_splice(client, true);
    ap2cl_test_set_session_state(client, AP2_CONNECTED);
    ap2_clock_readiness_t r;

    /* NTP timing — including a PTP session that fell back on a 319/320 bind
     * failure: readiness is not measurable, and the caller is told so rather
     * than left waiting for a reading that will never come. */
    ap2cl_test_set_use_ptp(client, false);
    assert(!ap2cl_uses_ptp(client));
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);
    assert(r.streak_ms == 0 && r.exchanges == 0);
    assert(r.ready_in_ms == 0 && r.ready_at_unix_ms == 0);

    /* PTP with no probe recorded: a receiver that just connected, or one the
     * engine has no peer slot left to serve. Cold, with nothing to plan
     * against — the caller times out instead of waiting forever. */
    ap2cl_test_set_use_ptp(client, true);
    assert(ap2cl_uses_ptp(client));
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);
    assert(r.streak_ms == 0 && r.exchanges == 0);
    assert(r.ready_in_ms == 0 && r.ready_at_unix_ms == 0);

    /* A live streak projects readiness one lock window from its start, and
     * carries the same two numbers the commit-time floor logs. */
    uint64_t before = test_now_unix_ms();
    ap2cl_test_inject_clock_exchange(client, 2, 100, 0);
    ap2cl_clock_readiness(client, &r);
    uint64_t after = test_now_unix_ms();
    assert(r.state == AP2_CLOCK_PROBING);
    assert(r.streak_ms >= 100 && r.streak_ms <= 100 + after - before);
    assert(r.exchanges == 2);
    assert(r.ready_in_ms > 1050 && r.ready_in_ms <= 1150);
    /* The projection reads the clock once inside the call, so bracketing it by
     * the call's own span pins it exactly however long the call takes. */
    assert(r.ready_at_unix_ms >= before + 1150);
    assert(r.ready_at_unix_ms <= after + 1150);

    /* A streak whose projection has passed reports ready, with no wait left. */
    before = test_now_unix_ms();
    ap2cl_test_inject_clock_exchange(client, 12, 3000, 0);
    ap2cl_clock_readiness(client, &r);
    after = test_now_unix_ms();
    assert(r.state == AP2_CLOCK_READY);
    assert(r.ready_in_ms == 0);
    assert(r.ready_at_unix_ms != 0);
    assert(r.streak_ms >= 3000 && r.streak_ms <= 3000 + after - before);
    assert(r.exchanges == 12);

    /* The Apple fast bound moves readiness in: the streak still probing on a
     * generic receiver is already ready on an Apple one. */
    ap2cl_test_inject_clock_exchange(client, 3, 400, 300);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_PROBING);
    ap2cl_test_set_apple_model(client, true);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_READY);
    ap2cl_test_set_apple_model(client, false);

    /* The projection is recomputed per call, never cached. */
    uint64_t first_at = r.ready_at_unix_ms;
    usleep(30000);
    ap2cl_test_inject_clock_exchange(client, 4, 400, 300);
    ap2cl_clock_readiness(client, &r);
    assert(r.ready_at_unix_ms > first_at);

    ap2cl_destroy(client);
    puts("ap2_client clock readiness report tests passed");
}

/* The shared daemon's snapshot is refreshed once per poll round, so a reading
 * can find it up to a round old. It still projects from the streak's real
 * start, as a fresh query would, and the verification corrects a join onto
 * that same instant. */
static void test_clock_readiness_from_aged_snapshot(void)
{
    ap2_device_info_t device = {
        .name = "aged snapshot test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=Era 100",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_splice(client, true);
    ap2cl_test_set_use_ptp(client, true);
    ap2cl_test_set_session_state(client, AP2_CONNECTED);
    ap2_clock_readiness_t r;

    ap2cl_test_inject_clock_exchange(client, 2, 100, 0);
    ap2cl_clock_readiness(client, &r);
    uint64_t fresh_at = r.ready_at_unix_ms;
    usleep(AP2_CLOCK_VERIFY_POLL_MS * 1000);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_PROBING);
    assert(r.ready_at_unix_ms == fresh_at);
    assert(r.streak_ms >= 100 + AP2_CLOCK_VERIFY_POLL_MS);

    /* A snapshot older than the streak gap is no streak any more. */
    ap2cl_test_age_clock_exchange(client, AP2_PTP_EXCHANGE_GAP_MS);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);

    uint64_t start_ms = test_now_unix_ms() + 1200;
    uint64_t at = 0;
    ap2cl_set_start_join(client, true);
    assert(ap2cl_start(client, start_ms, &at) == AP2_COMMIT_OK);
    assert(ap2cl_clock_verify_armed(client));
    uint64_t before = test_now_unix_ms();
    ap2cl_test_inject_clock_exchange(client, 1, 0, 0);
    uint64_t after = test_now_unix_ms();
    usleep(200000);
    ap2_clock_verify_event_t ev;
    assert(ap2cl_clock_verify_poll(client, &ev) == AP2_CLOCK_VERIFY_CORRECTED);
    assert(ev.at_unix_ms >= before + 1250 && ev.at_unix_ms <= after + 1250);

    ap2cl_destroy(client);
    puts("ap2_client clock readiness from aged snapshot tests passed");
}

/* A receiver that never probes is reported as such: a permanently dead
 * receiver clock is otherwise indistinguishable from the cold state every
 * healthy receiver passes through on its way to probing. */
static void test_clock_stall_detection(void)
{
    ap2_device_info_t device = {
        .name = "stall test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=Era 100",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_splice(client, true);
    ap2cl_test_set_use_ptp(client, true);
    ap2cl_test_set_session_state(client, AP2_CONNECTED);
    ap2_clock_readiness_t r;

    /* No session yet: nothing has started the window the stall is measured
     * against, so there is nothing to be late for. */
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);

    /* Inside the window: the receiver measured slowest took 1.078 s to its
     * first probe, so a second in this is still the normal cold state. */
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 1000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);
    assert(r.streak_ms == 0 && r.exchanges == 0);
    assert(r.ready_in_ms == 0 && r.ready_at_unix_ms == 0);

    /* Past it with still no probe: the receiver never slaved to our clock. */
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 6000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_STALLED);
    assert(r.streak_ms == 0 && r.exchanges == 0);
    assert(r.ready_in_ms == 0 && r.ready_at_unix_ms == 0);

    /* An NTP-timed session has no streak to be missing, however long it has
     * been up, so it stays cold rather than raising a false alarm. */
    ap2cl_test_set_use_ptp(client, false);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);
    ap2cl_test_set_use_ptp(client, true);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_STALLED);

    /* Stalled is not terminal: a receiver that starts probing late is picked
     * up on the next sample and runs on to ready as usual. */
    uint64_t before = test_now_unix_ms();
    ap2cl_test_inject_clock_exchange(client, 2, 100, 0);
    ap2cl_clock_readiness(client, &r);
    uint64_t after = test_now_unix_ms();
    assert(r.state == AP2_CLOCK_PROBING);
    assert(r.streak_ms >= 100 && r.streak_ms <= 100 + after - before);
    assert(r.exchanges == 2);
    assert(r.ready_in_ms > 1050 && r.ready_in_ms <= 1150);
    ap2cl_test_inject_clock_exchange(client, 20, 3000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_READY);
    assert(r.ready_in_ms == 0);

    /* One empty snapshot is a lost round-trip, not a receiver that went away:
     * the window runs from the streak seen a poll ago, so a session a minute
     * past connect still reports nothing to measure rather than a stall. */
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 60000, 0);
    ap2cl_test_inject_clock_exchange(client, 40, 8000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_READY);
    ap2cl_test_clear_clock_exchange(client);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);

    /* A mark kept current — by the shared daemon's poller, or by the re-arm
     * restarting the window — makes a lost round-trip on that very cycle only
     * a blip. */
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 600000,
                               test_now_unix_ms() - 200);
    ap2cl_test_clear_clock_exchange(client);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);

    /* Only an absence lasting the whole window is the real thing, and it is
     * measured from that last streak, not from the far older connect. */
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 600000,
                               test_now_unix_ms() - 6000);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_STALLED);

    /* Restarting the watch is what earns a re-armed session the same grace as
     * a cold one: without it the in-process engine, which has no poller, would
     * measure the stall against a mark left behind while reporting was
     * terminal and condemn a healthy receiver on the first reading. */
    ap2cl_clock_watch_restart(client);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);

    /* Once the session is down there is no receiver to answer for: the marks
     * survive teardown, so a reading taken afterwards must not read as a stall. */
    ap2cl_test_set_session_state(client, AP2_DOWN);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);

    /* The snapshot survives teardown too, so the same has to hold with a streak
     * still planted — a torn-down session must not answer with a live one. */
    ap2cl_test_inject_clock_exchange(client, 40, 8000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);
    assert(r.exchanges == 0 && r.ready_at_unix_ms == 0);

    ap2cl_destroy(client);
    puts("ap2_client clock stall detection tests passed");
}

/* Shairport Sync never probes our clock, so its readiness is counted from
 * connect over the 800 ms its nqptp needs, and its silence never reads as a
 * stall — while any other receiver that stays silent, a HomePod included,
 * still does. */
static void test_clock_unprobed_receiver(void)
{
    ap2_device_info_t device = {
        .name = "unprobed test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "model=ShairportSync",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_splice(client, true);
    ap2cl_test_set_use_ptp(client, true);
    ap2cl_test_set_session_state(client, AP2_CONNECTED);
    ap2_clock_readiness_t r;

    /* Nothing to count from before connect. */
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);

    /* Just after connect: nqptp's window from connect, with no probe
     * claimed. The two clock reads inside the call can be a millisecond
     * apart, so the projection is bracketed by the call's own span. */
    uint64_t connected = test_now_unix_ms() - 300;
    ap2cl_test_set_clock_marks(client, connected, 0);
    uint64_t before = test_now_unix_ms();
    ap2cl_clock_readiness(client, &r);
    uint64_t after = test_now_unix_ms();
    assert(r.state == AP2_CLOCK_PROBING);
    assert(r.exchanges == 0);
    assert(r.ready_at_unix_ms >= connected + 800);
    assert(r.ready_at_unix_ms <= connected + 800 + (after - before));
    assert(r.ready_in_ms >= r.ready_at_unix_ms - after);
    assert(r.ready_in_ms <= r.ready_at_unix_ms - before);

    /* A second after connect it is ready, before the 1.25 s servo-lock
     * window a probing third-party receiver still gets. */
    connected = test_now_unix_ms() - 1000;
    ap2cl_test_set_clock_marks(client, connected, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_READY);
    assert(r.ready_in_ms == 0);

    /* Well past the stall window with still no probe: ready, not stalled, and
     * a watch restart at the re-arm leaves the projection where it was. */
    connected = test_now_unix_ms() - 6000;
    ap2cl_test_set_clock_marks(client, connected, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_READY);
    assert(r.ready_in_ms == 0);
    ap2cl_clock_watch_restart(client);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_READY);

    /* A join committed inside the projection is moved onto it, with no
     * verification armed and no ack withheld for a probe that never comes. */
    connected = test_now_unix_ms();
    ap2cl_test_set_clock_marks(client, connected, 0);
    uint64_t at = 0;
    ap2cl_set_start_join(client, true);
    assert(ap2cl_start(client, connected + 500, &at) == AP2_COMMIT_OK);
    assert(at >= connected + 800);
    assert(at < connected + 1250);
    assert(!ap2cl_clock_verify_armed(client));
    assert(!ap2cl_start_ack_deferred(client));
    ap2cl_destroy(client);

    /* The RAOP model field identifies it just as well. */
    device.txt_records = "features=0x1C340405D4A00";
    client = ap2cl_create(&device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_set_raop_props(client, NULL, NULL, NULL, NULL, "ShairportSync");
    ap2cl_force_native(client);
    ap2cl_test_set_use_ptp(client, true);
    ap2cl_test_set_session_state(client, AP2_CONNECTED);
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 6000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_READY);
    ap2cl_destroy(client);

    /* A HomePod that stays silent is a real fault and still stalls. */
    device.txt_records = "model=AudioAccessory5,1";
    client = ap2cl_create(&device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_use_ptp(client, true);
    ap2cl_test_set_session_state(client, AP2_CONNECTED);
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 6000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_STALLED);
    ap2cl_destroy(client);

    puts("ap2_client unprobed receiver clock tests passed");
}

typedef struct {
    uint8_t header;      /* 0x90 announces a stream start, 0x80 a periodic sync */
    uint32_t frame;
    uint64_t wall_ns;
    uint64_t clock_id;
} sync_packet_t;

/* Take the next PTP sync packet off the fake receiver's control port. */
static sync_packet_t read_sync_packet(int fd)
{
    uint8_t pkt[64];
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    assert(poll(&pfd, 1, 2000) == 1);
    assert(recv(fd, pkt, sizeof(pkt), 0) == 28);
    assert(pkt[1] == 0xd7);
    sync_packet_t sync = {.header = pkt[0]};
    for (int i = 0; i < 4; i++) sync.frame = (sync.frame << 8) | pkt[4 + i];
    for (int i = 0; i < 8; i++) sync.wall_ns = (sync.wall_ns << 8) | pkt[8 + i];
    for (int i = 0; i < 8; i++) sync.clock_id = (sync.clock_id << 8) | pkt[20 + i];
    return sync;
}

/* A connected PTP session to `txt`, with the follow policy a connect resolves. */
static struct ap2cl_s *follow_test_client(const char *txt, struct ap2_ptp_ctx **ptp)
{
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    ap2_device_info_t device = {
        .name = "follow test",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = (char *)txt,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);
    ap2cl_test_set_splice(client, true);
    ap2cl_test_set_use_ptp(client, true);
    ap2cl_test_set_session_state(client, AP2_CONNECTED);
    struct ap2_ptp_ctx *ctx = ap2cl_test_attach_ptp(client);
    assert(ctx);
    if (ptp) *ptp = ctx;
    return client;
}

/* A HomePod on OS 27 that leaves our clock unanswered is not reported stalled:
 * the session follows the HomePod's own clock instead, freezes a fresh anchor
 * once the timeline has moved onto it, and only reports the stall when that
 * clock stays silent too. CLIAIRPLAY_PTP_FOLLOW=0 takes the fallback away. */
static void test_follow_fallback(void)
{
    const char *homepod = "igl=1 model=AudioAccessory11,1 srcvers=1005.4 osvers=27.2";
    const uint64_t our_clock = 0x0200000000000001ULL;
    const uint64_t homepod_clock = 0x0A0B0C0D0E0F1011ULL;
    unsetenv("CLIAIRPLAY_PTP_FOLLOW");

    /* The fake receiver: it takes our sync packets and never probes our clock. */
    int receiver = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    socklen_t addr_len = sizeof(addr);
    assert(receiver >= 0);
    assert(bind(receiver, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(receiver, (struct sockaddr *)&addr, &addr_len) == 0);

    struct ap2_ptp_ctx *ptp = NULL;
    struct ap2cl_s *client = follow_test_client(homepod, &ptp);
    ap2_ptp_set_clock_id(ptp, our_clock);
    assert(ap2cl_test_set_ctrl_peer(client, ntohs(addr.sin_port)));
    assert(!ap2cl_test_follow_clock(client));
    ap2_clock_readiness_t r;

    /* The start is announced on our clock, and periodic syncs stay on it. */
    assert(ap2cl_start(client, test_now_unix_ms() + 2000, NULL) == AP2_COMMIT_OK);
    sync_packet_t start = read_sync_packet(receiver);
    assert(start.header == 0x90 && start.clock_id == our_clock);
    ap2cl_test_set_first_packet(client, false);
    assert(ap2cl_test_send_periodic_sync(client));
    sync_packet_t sync = read_sync_packet(receiver);
    assert(sync.header == 0x80 && sync.clock_id == our_clock);

    /* Inside the stall window nothing changes. */
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 1000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);
    assert(!ap2cl_test_follow_clock(client));

    /* Past it without a probe: the session follows the receiver's clock and
     * reads cold, never stalled, and the log names the unit that needed it. */
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 6000, 0);
    fflush(stderr);
    int saved_stderr = dup(2);
    int capture[2];
    assert(saved_stderr >= 0 && pipe(capture) == 0);
    assert(dup2(capture[1], 2) == 2);
    assert(close(capture[1]) == 0);
    test_log_level = lWARN;
    ap2cl_clock_readiness(client, &r);
    test_log_level = lSILENCE;
    fflush(stderr);
    assert(dup2(saved_stderr, 2) == 2);
    assert(close(saved_stderr) == 0);
    assert(r.state == AP2_CLOCK_COLD);
    assert(r.ready_at_unix_ms == 0);
    assert(ap2cl_test_follow_clock(client));
    char captured[512] = {0};
    assert(read(capture[0], captured, sizeof(captured) - 1) > 0);
    assert(close(capture[0]) == 0);
    assert(strstr(captured, "model=AudioAccessory11,1 osvers=27.2 srcvers=1005.4"));

    /* The followed clock gets a stall window of its own. */
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);

    /* Until that clock locks the timeline is still ours and the line stands. */
    assert(ap2cl_test_send_periodic_sync(client));
    sync = read_sync_packet(receiver);
    assert(sync.header == 0x80 && sync.clock_id == our_clock);
    assert(!ap2cl_test_first_packet(client));

    /* The receiver's clock locks and the timeline moves onto it: the next
     * sync freezes a fresh anchor there and announces it as a stream start,
     * on the schedule the start commanded. */
    ap2_ptp_set_clock_id(ptp, homepod_clock);
    assert(ap2cl_test_send_periodic_sync(client));
    sync = read_sync_packet(receiver);
    assert(sync.header == 0x90 && sync.clock_id == homepod_clock);
    assert(ap2cl_test_first_packet(client));
    int64_t frames = (int32_t)(sync.frame - start.frame);
    int64_t expected =
        (int64_t)(sync.wall_ns - start.wall_ns) * 44100 / 1000000000LL;
    assert(frames >= expected - 2 && frames <= expected + 2);

    /* That line stands from there on. */
    ap2cl_test_set_first_packet(client, false);
    assert(ap2cl_test_send_periodic_sync(client));
    sync = read_sync_packet(receiver);
    assert(sync.header == 0x80 && sync.clock_id == homepod_clock);

    /* The followed clock's own Syncs are its probe streak. */
    ap2cl_test_inject_clock_exchange(client, 24, 3000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_READY);
    ap2cl_destroy(client);

    /* A followed clock that never locks is the stall, and it stays one. */
    client = follow_test_client(homepod, NULL);
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 6000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);
    assert(ap2cl_test_follow_clock(client));
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 12000,
                               test_now_unix_ms() - 6000);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_COLD);
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 22000,
                               test_now_unix_ms() - 16000);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_STALLED);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_STALLED);
    ap2cl_destroy(client);

    /* A buffered stream cannot take a fresh anchor, so it has no fallback. */
    client = follow_test_client(homepod, NULL);
    ap2cl_test_set_use_buffered(client, true);
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 6000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_STALLED);
    assert(!ap2cl_test_follow_clock(client));
    ap2cl_destroy(client);

    /* Neither has a HomePod whose OS version cannot be read. */
    client = follow_test_client("igl=1 model=AudioAccessory5,1", NULL);
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 6000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_STALLED);
    assert(!ap2cl_test_follow_clock(client));
    ap2cl_destroy(client);

    /* CLIAIRPLAY_PTP_FOLLOW=0 never follows: the stall is reported as it is. */
    setenv("CLIAIRPLAY_PTP_FOLLOW", "0", 1);
    client = follow_test_client(homepod, NULL);
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 6000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_STALLED);
    assert(!ap2cl_test_follow_clock(client));
    ap2cl_destroy(client);

    /* CLIAIRPLAY_PTP_FOLLOW=1 follows from connect, so nothing is left to
     * fall back to. */
    setenv("CLIAIRPLAY_PTP_FOLLOW", "1", 1);
    client = follow_test_client(homepod, NULL);
    assert(ap2cl_test_follow_clock(client));
    ap2cl_test_set_clock_marks(client, test_now_unix_ms() - 16000, 0);
    ap2cl_clock_readiness(client, &r);
    assert(r.state == AP2_CLOCK_STALLED);
    ap2cl_destroy(client);
    unsetenv("CLIAIRPLAY_PTP_FOLLOW");

    assert(close(receiver) == 0);
    puts("ap2_client follow fallback tests passed");
}

static int64_t realtime_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void test_host_clock_defaults_to_realtime(void)
{
    int64_t offset;
    assert(!host_clock_offset_ns(&offset));
    int64_t gap = (int64_t)host_clock_now_ns() - realtime_ns();
    assert(gap > -100000000LL && gap < 100000000LL);
    puts("ap2_client host clock realtime default test passed");
}

/* Runs last: it leaves the host clock on the raw clock. */
static void test_libraop_ntp_follows_host_clock(void)
{
    host_clock_set_offset_ns(0);
    uint64_t ntp = raopcl_get_ntp(NULL);
    uint64_t ntp_ns = (ntp >> 32) * 1000000000ULL +
                      (((ntp & 0xFFFFFFFFULL) * 1000000000ULL) >> 32);
    uint64_t now = host_clock_now_ns();
    assert(now >= ntp_ns && now - ntp_ns < 100000000ULL);
    assert(realtime_ns() - (int64_t)now > 86400LL * 1000000000LL);
    puts("ap2_client libraop host clock test passed");
}

int main(int argc, char **argv)
{
    /* Emit real SETUP payloads for the independent Python plist decoder. */
    if ((argc == 4 || argc == 5) && strcmp(argv[1], "--session-setup") == 0) {
        assert(strcmp(argv[2], "PTP") == 0 || strcmp(argv[2], "NTP") == 0);
        uint8_t *data = NULL;
        int len = ap2cl_test_session_setup(strcmp(argv[2], "PTP") == 0,
                                           argv[3], argc == 5, &data);
        assert(len > 0);
        assert(fwrite(data, 1, (size_t)len, stdout) == (size_t)len);
        free(data);
        return 0;
    }
    assert(argc == 1);
    test_host_clock_defaults_to_realtime();
    test_retransmit_responder();
    test_ntp_responder_answers_on_sync_clock();
    test_ntp_sync_announces_start_line();
    test_route_with_password();
    test_buffered_route_resolution();
    test_forced_timing_and_compat_route();
    test_follow_policy_resolution();
    test_setpeers_body();
    test_route_explicit_airplay2();
    test_auth_error_kind();
    test_pair_verify_headers_only_reply();
    test_pairing_refusal_is_not_auth();
    test_pair_pin_start_names_the_client();
    test_info_format_tables();
    test_feedback_stream_counts();
    test_native_flush_resume_reuses_rtsp_session();
    test_native_flush_rejects_receiver_error();
    test_env_toggle_parsing();
    test_group_uuid();
    test_control_relay_eligibility();
    test_splice_default_resolution();
    test_rtp_ssrc();
    test_splice_timeline_warm_path();
    test_splice_delivery_gap_recovery();
    test_splice_pause_keeps_line_hot();
    test_stock_pause_resume_reanchors();
    test_mrp_bundle_and_pause_publish();
    test_grouped_apple_tv_pause(false);
    test_grouped_apple_tv_pause(true);
    test_splice_standby_publishes_paused();
    test_mrp_identical_metadata_skip();
    test_mrp_artwork_push_status();
    test_mrp_controls_change();
    test_mrp_shuffle_repeat_change();
    test_metadata_before_start_on_stream_timeline();
    test_native_volume();
    test_raopcl_metadata_before_first_frame_on_stream_timeline();
    test_raopcl_long_metadata_text();
    test_raopcl_restart_after_flush_on_the_line();
    test_raopcl_connect_failure_teardown();
    test_raopcl_user_agent();
    test_rtspcl_connect_refused();
    test_feedback_miss_tolerated_then_recovered();
    test_dead_channel_writes_farewell_teardown();
    test_raopcl_rtsp_hook();
    test_raop_rtsp_teardown_bounded();
    test_rtspcl_one_exchange_at_a_time();
    test_rtspcl_sends_nothing_after_peer_close();
    test_raop_rtsp_teardown_behind_exchange();
    test_raop_rtsp_peer_closed();
    test_native_teardown();
    test_native_teardown_after_ptp_quiet();
    test_ptp_quiet_holds_a_second_end_path();
    test_native_receiver_closed();
    test_apple_model_resolution();
    test_info_txt_fallback();
    test_mrp_session_eligibility();
    test_pacing_window_rate_scaling();
    test_splice_depth_override_vs_reported_buffer();
    test_splice_depth_bounds();
    test_clock_verified_anchor();
    test_buffered_anchor_retry_acks_scheduled_instant();
    test_buffered_anchor_held_answer();
    test_buffered_anchor_window_bounds_retries();
    test_buffered_anchor_try_gets_what_is_left();
    test_buffered_anchor_retry_lead();
    test_buffered_resume_anchor_retry_keeps_held_frame();
    test_buffered_flush_names_wire_sequence();
    test_aac_codec_choice();
    test_aac_unit_timestamps();
    test_buffered_flush_stops_playback_first();
    test_clock_readiness_report();
    test_clock_readiness_from_aged_snapshot();
    test_clock_stall_detection();
    test_clock_unprobed_receiver();
    test_follow_fallback();

    ap2_device_info_t device = {
        .name = "test",
        .address = "127.0.0.1",
        .port = 7000,
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, NULL, NULL, 2000, 100);
    assert(client);
    ap2cl_force_native(client);

    /* A client that has not connected reports no failure, and the accessor
     * stays usable on a NULL client so the caller's error path cannot crash. */
    int http = 1234;
    const char *detail = NULL;
    assert(ap2cl_connect_error(client, &http, &detail) == AP2_CONNECT_ERROR_NONE);
    assert(http == 0 && detail && *detail == '\0');
    assert(ap2cl_connect_error(NULL, NULL, NULL) == AP2_CONNECT_ERROR_GENERIC);

    health_check_t check = {
        .client = client,
    };
    atomic_init(&check.done, false);
    ap2cl_test_lock_mrp(client);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, run_health_check, &check) == 0);
    /* Completing while the MRP lock is held is the property under test, so
     * wait for the snapshot instead of assuming a fixed span was enough. */
    for (int i = 0; i < 30 && !atomic_load(&check.done); i++)
        usleep(50000);
    assert(atomic_load(&check.done));
    assert(check.healthy);
    ap2cl_test_unlock_mrp(client);
    assert(pthread_join(thread, NULL) == 0);

    assert(ap2cl_destroy(client));
    puts("ap2_client health snapshot test passed");
    test_libraop_ntp_follows_host_clock();
    return 0;
}
