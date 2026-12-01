#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cross_log.h"
#include "cross_util.h"
#include "rtsp_client.h"

log_level util_loglevel = lSILENCE;
log_level raop_loglevel = lSILENCE;

#define CHECK(condition) do {                                                \
    if (!(condition)) {                                                      \
        fprintf(stderr, "%s:%d: check failed: %s\n",                         \
                __FILE__, __LINE__, #condition);                             \
        return false;                                                        \
    }                                                                        \
} while (0)

#define MAX_ANNOUNCES 4

typedef struct {
    int fd;
    /* Status line and extra headers answering each ANNOUNCE in turn. */
    const char *answers[MAX_ANNOUNCES];
    int announces;
    bool authorized[MAX_ANNOUNCES];
} rtsp_peer_t;

/* Answers ANNOUNCEs from its script, anything else with 200, until the
 * sender closes the connection. */
static void *run_rtsp_peer(void *arg)
{
    rtsp_peer_t *peer = arg;
    char buffer[4096];
    size_t fill = 0;
    for (;;) {
        ssize_t n = read(peer->fd, buffer + fill, sizeof(buffer) - fill - 1);
        if (n <= 0) return NULL;
        fill += (size_t)n;
        buffer[fill] = '\0';
        char *end = strstr(buffer, "\r\n\r\n");
        if (!end) continue;
        int cseq = 0, clen = 0;
        char *header = strstr(buffer, "\r\nCSeq: ");
        if (!header || sscanf(header, "\r\nCSeq: %d", &cseq) != 1) return NULL;
        header = strstr(buffer, "\r\nContent-Length: ");
        if (header && header < end) sscanf(header, "\r\nContent-Length: %d", &clen);
        size_t request_len = (size_t)(end + 4 - buffer) + (size_t)clen;
        if (fill < request_len) continue;

        const char *answer = "200 OK";
        if (strncmp(buffer, "ANNOUNCE ", 9) == 0) {
            if (peer->announces == MAX_ANNOUNCES) return NULL;
            *end = '\0';
            peer->authorized[peer->announces] =
                strstr(buffer, "\r\nAuthorization: Digest ") != NULL;
            answer = peer->answers[peer->announces++];
            if (!answer) answer = "455 Method Not Valid In This State";
        }
        char response[256];
        int len = snprintf(response, sizeof(response),
                           "RTSP/1.0 %s\r\nCSeq: %d\r\n\r\n", answer, cseq);
        if (write(peer->fd, response, (size_t)len) != len) return NULL;
        fill -= request_len;
        memmove(buffer, buffer + request_len, fill);
    }
}

/* Runs one rtspcl_announce_sdp against a scripted loopback peer. */
static bool announce(rtsp_peer_t *peer, char *passwd, bool *result)
{
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    socklen_t len = sizeof(addr);
    CHECK(listener >= 0);
    CHECK(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    CHECK(listen(listener, 1) == 0);
    CHECK(getsockname(listener, (struct sockaddr *)&addr, &len) == 0);

    struct rtspcl_s *client = rtspcl_create("test");
    CHECK(client != NULL);
    CHECK(rtspcl_connect(client, addr.sin_addr, addr.sin_addr,
                         ntohs(addr.sin_port), "1"));
    peer->fd = accept(listener, NULL, NULL);
    CHECK(peer->fd >= 0);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, run_rtsp_peer, peer) == 0);

    char sdp[] = "v=0\r\ns=iTunes\r\n";
    *result = rtspcl_announce_sdp(client, sdp, passwd);
    rtspcl_destroy(client);
    CHECK(pthread_join(thread, NULL) == 0);
    close(peer->fd);
    close(listener);
    return true;
}

/* support#7241: a receiver without a password accepts the probe ANNOUNCE and
 * rejects a repeat with 455. */
static bool test_password_probe_accepted(void)
{
    rtsp_peer_t peer = {.answers = {"200 OK"}};
    bool result = false;
    CHECK(announce(&peer, "secret", &result));
    CHECK(result);
    CHECK(peer.announces == 1);
    return true;
}

static bool test_password_digest_challenge(void)
{
    rtsp_peer_t peer = {.answers = {
        "401 Unauthorized\r\nWWW-Authenticate: Digest realm=\"raop\", nonce=\"abc\"",
        "200 OK"}};
    bool result = false;
    CHECK(announce(&peer, "secret", &result));
    CHECK(result);
    CHECK(peer.announces == 2);
    CHECK(!peer.authorized[0]);
    CHECK(peer.authorized[1]);
    return true;
}

static bool test_password_probe_refused(void)
{
    rtsp_peer_t peer = {.answers = {"403 Forbidden"}};
    bool result = true;
    CHECK(announce(&peer, "secret", &result));
    CHECK(!result);
    CHECK(peer.announces == 1);
    return true;
}

static bool test_no_password(void)
{
    rtsp_peer_t peer = {.answers = {"200 OK"}};
    bool result = false;
    CHECK(announce(&peer, NULL, &result));
    CHECK(result);
    CHECK(peer.announces == 1);
    return true;
}

int main(void)
{
    if (!test_password_probe_accepted() ||
        !test_password_digest_challenge() ||
        !test_password_probe_refused() ||
        !test_no_password())
        return 1;
    puts("RAOP RTSP ANNOUNCE tests passed");
    return 0;
}
