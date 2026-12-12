#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cross_log.h"
#include "cross_util.h"
#include "raop_client.h"
#include "rtsp_client.h"
#include "raop_rtsp.h"
#include "ap2_client.h"

int rtspcl_get_serv_sock(struct rtspcl_s *p);

static log_level test_log_level = lSILENCE;
log_level *loglevel = &test_log_level;
log_level util_loglevel = lSILENCE;
log_level raop_loglevel = lSILENCE;

#define CHECK(condition) do {                                                \
    if (!(condition)) {                                                      \
        fprintf(stderr, "%s:%d: check failed: %s\n",                         \
                __FILE__, __LINE__, #condition);                             \
        return false;                                                        \
    }                                                                        \
} while (0)

#define MAX_CLIENTS 8
#define MAX_EVENTS 32
#define TEST_MODEL "Test1,1"

/* Like libraop's, each client owns an RTSP client made through the
 * raop_rtsp_create hook. */
struct raopcl_s {
    int id;
    raop_state_t state;
    uint32_t latency;
    uint32_t sample_rate;
    struct rtspcl_s *rtsp;
    bool connected;
    bool sane;
};

typedef enum {
    EVENT_CREATE,
    EVENT_CONNECT,
    EVENT_DISCONNECT,
    EVENT_DESTROY,
} event_type_t;

typedef struct {
    event_type_t type;
    int client_id;
} event_t;

static struct {
    struct raopcl_s clients[MAX_CLIENTS];
    event_t events[MAX_EVENTS];
    bool connect_results[MAX_CLIENTS];
    size_t event_count;
    size_t connect_result_count;
    int creates;
    int connect_calls;
    int disconnects;
    int destroys;
    int destroy_counts[MAX_CLIENTS];
    int stops;
    int pauses;
    int flushes;
    int starts;
    uint64_t last_start_time;  /* start_time the last start_at was given */
    uint64_t ntp_offset;       /* how far the mock clock has moved on */
    struct raopcl_s *last_transport_client;
    uint16_t rtsp_port;   /* nonzero: connect connects the RTSP client here */
    char am[32];          /* receiver model the last create was given */
    float create_volume;  /* volume the last create was given */
    bool set_volume;      /* set_volume the last connect was given */
    float volume;         /* volume last set through raopcl_set_volume */
} mock;

static void record_event(event_type_t type, int client_id)
{
    if (mock.event_count < MAX_EVENTS) {
        mock.events[mock.event_count].type = type;
        mock.events[mock.event_count].client_id = client_id;
    }
    mock.event_count++;
}

static void reset_mock(void)
{
    memset(&mock, 0, sizeof(mock));
}

struct raopcl_s *ap2_test_raopcl_create(
    struct in_addr host, uint16_t port_base, uint16_t port_range,
    char *dacp_id, char *active_remote,
    raop_codec_t codec, int frame_len, int latency_frames,
    raop_crypto_t crypto, bool auth, char *secret, char *password,
    char *et, char *md, const char *am,
    int sample_rate, int sample_size, int channels, float volume)
{
    (void)host;
    (void)port_base;
    (void)port_range;
    (void)dacp_id;
    (void)active_remote;
    (void)codec;
    (void)frame_len;
    (void)latency_frames;
    (void)crypto;
    (void)auth;
    (void)secret;
    (void)password;
    (void)et;
    (void)md;
    (void)sample_rate;
    (void)sample_size;
    (void)channels;

    int id = ++mock.creates;
    snprintf(mock.am, sizeof(mock.am), "%s", am ? am : "");
    mock.create_volume = volume;
    if (id >= MAX_CLIENTS) return NULL;
    mock.clients[id].id = id;
    mock.clients[id].state = RAOP_DOWN;
    mock.clients[id].latency = 11025;
    mock.clients[id].sample_rate = 44100;
    mock.clients[id].rtsp = raop_rtsp_create("test");
    mock.clients[id].connected = true;
    mock.clients[id].sane = true;
    record_event(EVENT_CREATE, id);
    return &mock.clients[id];
}

bool ap2_test_raopcl_connect(
    struct raopcl_s *client, struct in_addr host,
    uint16_t port, bool set_volume)
{
    (void)host;
    (void)port;

    mock.set_volume = set_volume;
    record_event(EVENT_CONNECT, client->id);
    int call = mock.connect_calls++;
    bool connected = call < (int)mock.connect_result_count
        ? mock.connect_results[call] : false;
    if (connected) client->state = RAOP_FLUSHED;
    if (connected && mock.rtsp_port) {
        struct in_addr loopback = {.s_addr = htonl(INADDR_LOOPBACK)};
        connected = rtspcl_connect(client->rtsp, loopback, loopback,
                                   mock.rtsp_port, "1");
    }
    return connected;
}

bool ap2_test_raopcl_disconnect(struct raopcl_s *client)
{
    mock.disconnects++;
    record_event(EVENT_DISCONNECT, client->id);
    return true;
}

bool ap2_test_raopcl_destroy(struct raopcl_s *client)
{
    mock.destroys++;
    mock.destroy_counts[client->id]++;
    record_event(EVENT_DESTROY, client->id);
    rtspcl_destroy(client->rtsp);
    client->rtsp = NULL;
    return true;
}

bool ap2_test_raopcl_is_connected(struct raopcl_s *client)
{
    return client->connected;
}

bool ap2_test_raopcl_is_sane(struct raopcl_s *client)
{
    return client->sane;
}

raop_state_t ap2_test_raopcl_state(struct raopcl_s *client)
{
    return client->state;
}

void ap2_test_raopcl_stop(struct raopcl_s *client)
{
    mock.stops++;
    mock.last_transport_client = client;
}

void ap2_test_raopcl_pause(struct raopcl_s *client)
{
    mock.pauses++;
    mock.last_transport_client = client;
}

bool ap2_test_raopcl_flush(struct raopcl_s *client)
{
    mock.flushes++;
    mock.last_transport_client = client;
    client->state = RAOP_FLUSHED;
    return true;
}

bool ap2_test_raopcl_start_at(
    struct raopcl_s *client, uint64_t start_time)
{
    mock.last_start_time = start_time;
    mock.starts++;
    mock.last_transport_client = client;
    client->state = RAOP_STREAMING;
    return true;
}

uint64_t ap2_test_raopcl_get_ntp(struct ntp_s *ntp)
{
    (void)ntp;
    return (((uint64_t)1700000000) << 32) + mock.ntp_offset;
}

uint32_t ap2_test_raopcl_latency(struct raopcl_s *client)
{
    return client->latency;
}

uint32_t ap2_test_raopcl_sample_rate(struct raopcl_s *client)
{
    return client->sample_rate;
}

bool ap2_test_raopcl_set_volume(struct raopcl_s *client, float volume)
{
    (void)client;
    mock.volume = volume;
    return true;
}

static struct ap2cl_s *create_test_client(void)
{
    ap2_device_info_t device = {
        .name = "RAOP lifecycle test",
        .hostname = "localhost",
        .address = "127.0.0.1",
        .port = 7000,
        .txt_records = "",
    };
    ap2_audio_format_t format = {
        .sample_rate = 44100,
        .bit_depth = 16,
        .channels = 2,
    };
    struct ap2cl_s *client = ap2cl_create(
        &device, &format, NULL, NULL, "0011223344556677", "1", 2000, 50);
    if (client)
        ap2cl_set_raop_props(client, NULL, NULL, NULL, NULL, TEST_MODEL);
    return client;
}

static bool check_events(const event_t *expected, size_t count)
{
    CHECK(mock.event_count == count);
    for (size_t i = 0; i < count; i++) {
        CHECK(mock.events[i].type == expected[i].type);
        CHECK(mock.events[i].client_id == expected[i].client_id);
    }
    return true;
}

static bool test_disconnect_reconnect_and_failure_cleanup(void)
{
    reset_mock();
    mock.connect_results[0] = true;
    mock.connect_results[1] = true;
    mock.connect_results[2] = false;
    mock.connect_result_count = 3;

    struct ap2cl_s *client = create_test_client();
    CHECK(client != NULL);
    CHECK(ap2cl_connect(client));
    CHECK(ap2cl_disconnect(client));
    CHECK(ap2cl_connect(client));
    CHECK(ap2cl_disconnect(client));
    CHECK(!ap2cl_connect(client));
    CHECK(ap2cl_destroy(client));

    static const event_t expected[] = {
        {EVENT_CREATE, 1},
        {EVENT_CONNECT, 1},
        {EVENT_DISCONNECT, 1},
        {EVENT_DESTROY, 1},
        {EVENT_CREATE, 2},
        {EVENT_CONNECT, 2},
        {EVENT_DISCONNECT, 2},
        {EVENT_DESTROY, 2},
        {EVENT_CREATE, 3},
        {EVENT_CONNECT, 3},
        {EVENT_DESTROY, 3},
    };
    CHECK(check_events(expected, sizeof(expected) / sizeof(expected[0])));
    CHECK(mock.creates == 3);
    CHECK(strcmp(mock.am, TEST_MODEL) == 0);
    CHECK(mock.destroys == 3);
    CHECK(mock.destroy_counts[1] == 1);
    CHECK(mock.destroy_counts[2] == 1);
    CHECK(mock.destroy_counts[3] == 1);
    return true;
}

static bool test_final_cleanup_order(void)
{
    reset_mock();
    mock.connect_results[0] = true;
    mock.connect_result_count = 1;

    struct ap2cl_s *client = create_test_client();
    CHECK(client != NULL);
    CHECK(ap2cl_connect(client));
    CHECK(ap2cl_destroy(client));

    static const event_t expected[] = {
        {EVENT_CREATE, 1},
        {EVENT_CONNECT, 1},
        {EVENT_DISCONNECT, 1},
        {EVENT_DESTROY, 1},
    };
    CHECK(check_events(expected, sizeof(expected) / sizeof(expected[0])));
    CHECK(mock.creates == 1);
    CHECK(mock.disconnects == 1);
    CHECK(mock.destroys == 1);
    CHECK(mock.destroy_counts[1] == 1);
    return true;
}

static bool test_standby_reuses_raop_compatible_connection(void)
{
    reset_mock();
    mock.connect_results[0] = true;
    mock.connect_result_count = 1;

    struct ap2cl_s *client = create_test_client();
    CHECK(client != NULL);
    CHECK(ap2cl_connect(client));
    struct raopcl_s *transport_client = &mock.clients[1];
    CHECK(ap2cl_start(client, 1700000003000ULL, NULL) == AP2_COMMIT_OK);
    CHECK(ap2cl_state(client) == AP2_STREAMING);
    CHECK(mock.starts == 1);

    ap2cl_standby(client);
    CHECK(ap2cl_state(client) == AP2_CONNECTED);
    CHECK(mock.last_transport_client == transport_client);
    CHECK(mock.stops == 1);
    CHECK(mock.flushes == 1);
    CHECK(mock.disconnects == 0);
    CHECK(mock.destroys == 0);

    /* A warm seek is now FLUSH (discard receiver buffer) + START (re-anchor):
     * flush stops the flushed stream again, resume re-arms start-at. No extra
     * receiver flush, so mock.flushes stays 1. */
    CHECK(ap2cl_flush(client));
    CHECK(ap2cl_resume(client, 1700000008000ULL, NULL) == AP2_COMMIT_OK);
    CHECK(ap2cl_state(client) == AP2_STREAMING);
    CHECK(mock.last_transport_client == transport_client);
    CHECK(mock.stops == 2);
    CHECK(mock.flushes == 1);
    CHECK(mock.starts == 2);
    CHECK(mock.disconnects == 0);
    CHECK(mock.destroys == 0);

    CHECK(ap2cl_destroy(client));
    CHECK(mock.disconnects == 1);
    CHECK(mock.destroys == 1);
    return true;
}

/* The receiver drops audio stamped below the head a flush named
 * (philippe44/libraop#60). On the RAOP-compatible flow a warm START therefore
 * lands beyond that head, and the flow reports the lead that takes. */
static bool test_compat_start_clears_flushed_head(void)
{
    reset_mock();
    mock.connect_results[0] = true;
    mock.connect_result_count = 1;

    struct ap2cl_s *client = create_test_client();
    CHECK(client != NULL);
    CHECK(ap2cl_connect(client));
    struct raopcl_s *transport_client = &mock.clients[1];
    /* 11025 frames of latency plus two 352-frame chunks at 44.1 kHz */
    CHECK(ap2cl_warm_lead_ms(client) == 266);
    CHECK(ap2cl_start(client, 1700000003000ULL, NULL) == AP2_COMMIT_OK);

    mock.ntp_offset = ((uint64_t)10) << 32;
    const uint64_t now_ms = 1700000010000ULL;
    uint64_t at_ms = 0;
    CHECK(ap2cl_flush(client));
    CHECK(ap2cl_resume(client, now_ms + 100, &at_ms) == AP2_COMMIT_OK);
    CHECK(at_ms >= now_ms + 265 + 200);

    mock.ntp_offset = ((uint64_t)20) << 32;
    CHECK(ap2cl_flush(client));
    CHECK(ap2cl_resume(client, now_ms + 10000 + 266, &at_ms) == AP2_COMMIT_OK);
    CHECK(at_ms == now_ms + 10000 + 266);

    mock.ntp_offset = ((uint64_t)30) << 32;
    ap2cl_pause(client);
    CHECK(mock.pauses == 1);
    CHECK(mock.last_transport_client == transport_client);
    /* An un-pause continues the paused backlog at the minimum lead. */
    ap2cl_play(client);
    const uint64_t latency_ntp = TS2NTP(transport_client->latency,
                                        transport_client->sample_rate);
    CHECK(mock.last_start_time + latency_ntp ==
          mock.ntp_offset + (((uint64_t)1700000000) << 32) + MS2NTP(200));
    /* Its re-sent backlog runs the head one latency past it, so a flush
     * right after names a line that much further out. */
    CHECK(ap2cl_flush(client));
    CHECK(ap2cl_resume(client, now_ms + 20000 + 300, &at_ms) == AP2_COMMIT_OK);
    CHECK(at_ms >= now_ms + 20000 + 200 + 265 + 200);

    CHECK(ap2cl_destroy(client));
    return true;
}

/* A flush right after the first START names the head of that start, which
 * can lie further out than one latency from the flush. */
static bool test_compat_flush_after_first_start_clears_its_head(void)
{
    reset_mock();
    mock.connect_results[0] = true;
    mock.connect_result_count = 1;

    struct ap2cl_s *client = create_test_client();
    CHECK(client != NULL);
    CHECK(ap2cl_connect(client));
    const uint64_t now_ms = 1700000000000ULL;
    uint64_t at_ms = 0;
    CHECK(ap2cl_start(client, now_ms + 3000, &at_ms) == AP2_COMMIT_OK);
    CHECK(at_ms == now_ms + 3000);

    CHECK(ap2cl_flush(client));
    CHECK(ap2cl_resume(client, now_ms + 266 + 150, &at_ms) == AP2_COMMIT_OK);
    CHECK(at_ms >= now_ms + 3000 + 15 + 200);

    CHECK(ap2cl_destroy(client));
    return true;
}

/* The RAOP-compatible flow is only as healthy as libraop's channel. */
static bool test_compat_control_health(void)
{
    reset_mock();
    mock.connect_results[0] = true;
    mock.connect_result_count = 1;

    struct ap2cl_s *client = create_test_client();
    CHECK(client != NULL);
    CHECK(ap2cl_connect(client));
    CHECK(ap2cl_control_healthy(client));
    mock.clients[1].connected = false;
    CHECK(!ap2cl_control_healthy(client));
    mock.clients[1].connected = true;
    mock.clients[1].sane = false;
    CHECK(!ap2cl_control_healthy(client));
    mock.clients[1].sane = true;
    CHECK(ap2cl_control_healthy(client));
    CHECK(ap2cl_destroy(client));
    return true;
}

/* The RAOP-compatible flow hands libraop the dB volume clamped to -144 (mute)
 * .. 0, and a client created later starts at its nearest percent. */
static bool test_compat_volume_db(void)
{
    reset_mock();
    for (int i = 0; i < 4; i++) mock.connect_results[i] = true;
    mock.connect_result_count = 4;

    struct ap2cl_s *client = create_test_client();
    CHECK(client != NULL);
    CHECK(ap2cl_connect(client));
    CHECK(mock.create_volume == raopcl_float_volume(50));

    CHECK(ap2cl_set_volume_db(client, -28.65f));
    CHECK(mock.volume == -28.65f);
    CHECK(ap2cl_disconnect(client));
    CHECK(ap2cl_connect(client));
    CHECK(mock.create_volume == raopcl_float_volume(5));
    CHECK(mock.set_volume);

    CHECK(ap2cl_set_volume_db(client, -200.0f));
    CHECK(mock.volume == -144.0f);
    CHECK(ap2cl_disconnect(client));
    CHECK(ap2cl_connect(client));
    CHECK(mock.create_volume == -144.0f);
    CHECK(!mock.set_volume);

    CHECK(ap2cl_set_volume_db(client, 3.0f));
    CHECK(mock.volume == 0.0f);
    CHECK(ap2cl_disconnect(client));
    CHECK(ap2cl_connect(client));
    CHECK(mock.create_volume == 0.0f);
    CHECK(mock.set_volume);
    CHECK(ap2cl_destroy(client));
    return true;
}

static int listen_loopback(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    socklen_t len = sizeof(addr);
    if (fd < 0 || bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(fd, 1) != 0 ||
        getsockname(fd, (struct sockaddr *)&addr, &len) != 0)
        return -1;
    mock.rtsp_port = ntohs(addr.sin_port);
    return fd;
}

typedef struct {
    int fd;
    int teardowns;
    bool closed_after;
} teardown_peer_t;

/* Answers TEARDOWNs with 200 until the sender closes the connection. */
static void *run_teardown_peer(void *arg)
{
    teardown_peer_t *peer = arg;
    char buffer[2048];
    size_t fill = 0;
    for (;;) {
        ssize_t n = read(peer->fd, buffer + fill, sizeof(buffer) - fill - 1);
        if (n <= 0) {
            peer->closed_after = n == 0 && fill == 0;
            return NULL;
        }
        fill += (size_t)n;
        buffer[fill] = '\0';
        char *end = strstr(buffer, "\r\n\r\n");
        if (!end) continue;
        int cseq = 0;
        char *header = strstr(buffer, "\r\nCSeq: ");
        if (strncmp(buffer, "TEARDOWN ", 9) != 0 || !header ||
            sscanf(header, "\r\nCSeq: %d", &cseq) != 1)
            return NULL;
        peer->teardowns++;
        char response[96];
        int len = snprintf(response, sizeof(response),
                           "RTSP/1.0 200 OK\r\nCSeq: %d\r\n\r\n", cseq);
        if (write(peer->fd, response, (size_t)len) != len) return NULL;
        fill -= (size_t)(end + 4 - buffer);
        memmove(buffer, end + 4, fill);
    }
}

/* The RAOP-compatible flow claims libraop's RTSP client at connect, so STOP's
 * TEARDOWN and the receiver closing the session reach the channel libraop
 * talks on, and the exit cleanup sends no second TEARDOWN. */
static bool test_compat_teardown_and_receiver_closed(void)
{
    reset_mock();
    mock.connect_results[0] = true;
    mock.connect_results[1] = true;
    mock.connect_result_count = 2;

    int listener = listen_loopback();
    CHECK(listener >= 0);
    struct ap2cl_s *client = create_test_client();
    CHECK(client != NULL);
    CHECK(ap2cl_connect(client));
    teardown_peer_t peer = {.fd = accept(listener, NULL, NULL)};
    CHECK(peer.fd >= 0);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, run_teardown_peer, &peer) == 0);
    CHECK(!ap2cl_receiver_closed(client));
    CHECK(ap2cl_teardown(client));
    CHECK(ap2cl_destroy(client));
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(peer.teardowns == 1);
    CHECK(peer.closed_after);
    close(peer.fd);

    client = create_test_client();
    CHECK(client != NULL);
    CHECK(ap2cl_connect(client));
    int receiver = accept(listener, NULL, NULL);
    CHECK(receiver >= 0);
    CHECK(!ap2cl_receiver_closed(client));
    close(receiver);
    struct pollfd pfd = {.fd = rtspcl_get_serv_sock(mock.clients[2].rtsp),
                         .events = POLLIN};
    CHECK(poll(&pfd, 1, 2000) == 1);
    CHECK(ap2cl_receiver_closed(client));
    CHECK(ap2cl_destroy(client));
    close(listener);
    return true;
}

int main(void)
{
    if (!test_disconnect_reconnect_and_failure_cleanup() ||
        !test_final_cleanup_order() ||
        !test_standby_reuses_raop_compatible_connection() ||
        !test_compat_start_clears_flushed_head() ||
        !test_compat_flush_after_first_start_clears_its_head() ||
        !test_compat_control_health() ||
        !test_compat_volume_db() ||
        !test_compat_teardown_and_receiver_closed())
        return 1;
    puts("AP2 RAOP reconnect lifecycle tests passed");
    return 0;
}
