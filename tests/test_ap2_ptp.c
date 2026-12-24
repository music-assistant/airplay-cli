#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ap2_nqptp.h"
#include "ap2_ptp.h"
#include "ap2_ptp_shm.h"
#include "cross_log.h"
#include "host_clock.h"
#include "raop_client.h"

static log_level test_log_level = lSILENCE;
log_level *loglevel = &test_log_level;

#define MAX_DESTS 128

/* Datagrams are counted per destination: a daemon serving many peers sends
 * hundreds per second, so a flat list would overflow within a test. */
static pthread_mutex_t sends_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { struct sockaddr_in addr; int count; } dests[MAX_DESTS];
static int ndests;

/* When each Announce was sent (monotonic ms); the tests that read these serve
 * a single peer, so each Announce is one datagram. */
#define MAX_ANNOUNCES 64
static uint64_t announce_ms[MAX_ANNOUNCES];
static int nannounces;

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* The port the engine's most recently bound socket really listens on, so a
 * test can play a receiver's timing messages into it. */
static uint16_t engine_port;

/* ap2_ptp.c is compiled with -Dbind/-Dsendto: bind to an ephemeral port instead
 * of privileged 319/320, and record every datagram instead of sending it. */
int ap2_ptp_test_bind(int fd, const struct sockaddr *addr, socklen_t len)
{
    struct sockaddr_in a;
    memcpy(&a, addr, sizeof(a));
    a.sin_port = 0;
    int rc = bind(fd, (const struct sockaddr *)&a, len);
    socklen_t bound_len = sizeof(a);
    if (rc == 0 && getsockname(fd, (struct sockaddr *)&a, &bound_len) == 0)
        engine_port = ntohs(a.sin_port);
    return rc;
}

ssize_t ap2_ptp_test_sendto(int fd, const void *buf, size_t len, int flags,
                            const struct sockaddr *dst, socklen_t dst_len)
{
    (void)fd; (void)flags; (void)dst_len;
    struct sockaddr_in d;
    memcpy(&d, dst, sizeof(d));
    pthread_mutex_lock(&sends_lock);
    if (len > 0 && ntohs(d.sin_port) == 320 && (((const uint8_t *)buf)[0] & 0x0F) == 0xB &&
        nannounces < MAX_ANNOUNCES)
        announce_ms[nannounces++] = monotonic_ms();
    int i = 0;
    for (; i < ndests; i++)
        if (dests[i].addr.sin_addr.s_addr == d.sin_addr.s_addr &&
            dests[i].addr.sin_port == d.sin_port) break;
    if (i == ndests && ndests < MAX_DESTS) {
        dests[ndests].addr = d;
        dests[ndests].count = 0;
        ndests++;
    }
    if (i < ndests) dests[i].count++;
    pthread_mutex_unlock(&sends_lock);
    return (ssize_t)len;
}

void get_mac(uint8_t mac[])
{
    static const uint8_t fixed[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    memcpy(mac, fixed, sizeof(fixed));
}

/* The NTP timing responder reads libraop's clock; these tests never start it
 * (test_ap2_client covers it against the real one). */
uint64_t raopcl_get_ntp(struct ntp_s *ntp)
{
    (void)ntp;
    return 0;
}

static int sends_count(void)
{
    pthread_mutex_lock(&sends_lock);
    int n = 0;
    for (int i = 0; i < ndests; i++) n += dests[i].count;
    pthread_mutex_unlock(&sends_lock);
    return n;
}

static void sends_reset(void)
{
    pthread_mutex_lock(&sends_lock);
    ndests = 0;
    nannounces = 0;
    pthread_mutex_unlock(&sends_lock);
}

/* Copy the Announce instants recorded so far; returns how many. */
static int announces(uint64_t *out)
{
    pthread_mutex_lock(&sends_lock);
    int n = nannounces;
    memcpy(out, announce_ms, (size_t)n * sizeof(*out));
    pthread_mutex_unlock(&sends_lock);
    return n;
}

/* Timing datagrams (PTP ports) recorded for `ip`; the daemon's control acks
 * go to a loopback port and are not counted. */
static int sends_to(const char *ip)
{
    struct in_addr want;
    assert(inet_pton(AF_INET, ip, &want) == 1);
    pthread_mutex_lock(&sends_lock);
    int n = 0;
    for (int i = 0; i < ndests; i++) {
        uint16_t port = ntohs(dests[i].addr.sin_port);
        if (dests[i].addr.sin_addr.s_addr == want.s_addr && (port == 319 || port == 320))
            n += dests[i].count;
    }
    pthread_mutex_unlock(&sends_lock);
    return n;
}

static bool wait_for_sends_to(const char *ip, int timeout_ms)
{
    for (int waited = 0; waited < timeout_ms; waited += 10) {
        if (sends_to(ip) > 0) return true;
        usleep(10000);
    }
    return false;
}

static bool wait_for_sends(int timeout_ms)
{
    for (int waited = 0; waited < timeout_ms; waited += 10) {
        if (sends_count() > 0) return true;
        usleep(10000);
    }
    return false;
}

/* Every recorded datagram went to `ip` on a PTP port; none to the multicast group. */
static void assert_all_sends_to(const char *ip)
{
    struct in_addr want;
    assert(inet_pton(AF_INET, ip, &want) == 1);
    pthread_mutex_lock(&sends_lock);
    for (int i = 0; i < ndests; i++) {
        assert(dests[i].addr.sin_addr.s_addr == want.s_addr);
        uint16_t port = ntohs(dests[i].addr.sin_port);
        assert(port == 319 || port == 320);
    }
    pthread_mutex_unlock(&sends_lock);
}

static void assert_silent_to(const char *ip, int window_ms)
{
    sends_reset();
    usleep((useconds_t)window_ms * 1000);
    assert(sends_to(ip) == 0);
}

static struct in_addr any_iface(void)
{
    struct in_addr a = {.s_addr = INADDR_ANY};
    return a;
}

static void test_engine_without_peers_stays_silent(void)
{
    sends_reset();
    struct ap2_ptp_ctx *ctx = ap2_ptp_create();
    assert(ctx);
    assert(ap2_ptp_engine_start(ctx, any_iface(), NULL));

    /* Several Sync intervals (125 ms) and the first Announce go by unsent. */
    usleep(400000);
    assert(sends_count() == 0);

    /* The same running engine starts serving a peer as soon as it has one. */
    const char *peers[1] = {"192.0.2.20"};
    ap2_ptp_set_peers(ctx, peers, 1);
    assert(wait_for_sends(2000));
    assert_all_sends_to("192.0.2.20");

    ap2_ptp_destroy(ctx);
}

static void test_engine_start_serves_device_before_setpeers(void)
{
    sends_reset();
    struct ap2_ptp_ctx *ctx = ap2_ptp_create();
    assert(ctx);
    assert(ap2_ptp_engine_start(ctx, any_iface(), "192.0.2.10"));

    assert(wait_for_sends(2000));
    assert_all_sends_to("192.0.2.10");

    ap2_ptp_destroy(ctx);
}

/* A running engine stops sending timing once its peers are cleared. */
static void test_engine_goes_quiet_when_peers_are_cleared(void)
{
    sends_reset();
    struct ap2_ptp_ctx *ctx = ap2_ptp_create();
    assert(ctx);
    assert(ap2_ptp_engine_start(ctx, any_iface(), "192.0.2.10"));
    assert(wait_for_sends(2000));

    ap2_ptp_set_peers(ctx, NULL, 0);
    /* A Sync being sent as the peers go is still counted. */
    usleep(50000);
    assert_silent_to("192.0.2.10", 400);

    ap2_ptp_destroy(ctx);
}

/* A receiver the engine serves stops being served the moment its own clock is
 * followed, on an engine that is already running. */
static void test_engine_follows_receiver_mid_session(void)
{
    sends_reset();
    struct ap2_ptp_ctx *ctx = ap2_ptp_create();
    assert(ctx);
    assert(ap2_ptp_engine_start(ctx, any_iface(), "192.0.2.30"));
    assert(wait_for_sends_to("192.0.2.30", 2000));

    assert(ap2_ptp_follow_receiver(ctx, "192.0.2.30"));
    /* A datagram already past the peer snapshot may still go out. */
    usleep(100000);
    assert_silent_to("192.0.2.30", 600);

    ap2_ptp_destroy(ctx);
}

/* A peer kick sends an Announce at once and exactly one more ~150 ms later;
 * the periodic one follows a full interval after the kick. */
static void test_engine_reannounces_once_after_peer_kick(void)
{
    sends_reset();
    struct ap2_ptp_ctx *ctx = ap2_ptp_create();
    assert(ctx);
    /* Registered before the worker starts, so its first round is the kick. */
    const char *peers[1] = {"192.0.2.60"};
    ap2_ptp_set_peers(ctx, peers, 1);
    assert(ap2_ptp_engine_start(ctx, any_iface(), NULL));

    uint64_t at[MAX_ANNOUNCES];
    usleep(1200000);
    assert(announces(at) >= 3);
    assert(at[1] - at[0] >= 140 && at[1] - at[0] < 400);
    assert(at[2] - at[0] >= 950);

    ap2_ptp_destroy(ctx);
}

/* A receiver served without a kick only gets the periodic Announces. */
static void test_engine_sends_no_extra_announce_without_kick(void)
{
    sends_reset();
    struct ap2_ptp_ctx *ctx = ap2_ptp_create();
    assert(ctx);
    assert(ap2_ptp_engine_start(ctx, any_iface(), "192.0.2.61"));

    uint64_t at[MAX_ANNOUNCES];
    usleep(1300000);
    assert(announces(at) >= 2);
    assert(at[1] - at[0] >= 950);

    ap2_ptp_destroy(ctx);
}

/* A second kick inside the window moves the extra Announce to 150 ms after
 * itself instead of adding another. */
static void test_engine_kick_inside_window_does_not_stack(void)
{
    const char *peers[1] = {"192.0.2.62"};
    uint64_t at[MAX_ANNOUNCES];
    int n = 0;
    /* The second kick has to land well inside the first one's window to tell
     * a re-armed extra Announce from the original one; a round that a
     * scheduler pause pushed out of it tests nothing and is run again. */
    for (int round = 0; round < 8 && n == 0; round++) {
        sends_reset();
        struct ap2_ptp_ctx *ctx = ap2_ptp_create();
        assert(ctx);
        ap2_ptp_set_peers(ctx, peers, 1);
        assert(ap2_ptp_engine_start(ctx, any_iface(), NULL));
        for (int i = 0; i < 100 && announces(at) == 0; i++) usleep(5000);
        assert(announces(at) >= 1);
        while (monotonic_ms() < at[0] + 50) usleep(2000);
        ap2_ptp_set_peers(ctx, peers, 1);
        usleep(800000);
        n = announces(at);
        ap2_ptp_destroy(ctx);
        if (n < 2 || at[1] - at[0] < 30 || at[1] - at[0] >= 130) {
            fprintf(stderr, "kick gap %llu ms outside the window, again\n",
                    n < 2 ? 0ULL : (unsigned long long)(at[1] - at[0]));
            n = 0;
        }
    }
    assert(n >= 3);
    assert(at[2] - at[1] >= 140 && at[2] - at[1] < 400);
    /* The next one is the periodic Announce a full interval after the first. */
    assert(n == 3 || at[3] - at[0] >= 950);
}

/* ---- shared daemon (--ptp-daemon) driven over its control channel ---- */

static volatile bool daemon_stop_flag;
static bool daemon_nqptp;

static void *daemon_thread(void *arg)
{
    (void)arg;
    ap2_ptp_run_daemon(any_iface(), 0, daemon_nqptp, &daemon_stop_flag);
    return NULL;
}

/* Start the daemon and wait until it has published its first clock sample
 * (a fresh shm reads as an all-zero sample, so the count has to move), which
 * happens only after the control socket is bound. */
static pthread_t daemon_start(void)
{
    sends_reset();
    daemon_stop_flag = false;
    pthread_t t;
    assert(pthread_create(&t, NULL, daemon_thread, NULL) == 0);
    struct ap2_ptp_shm_reader r;
    struct ap2_ptp_shm_sample s;
    bool up = false;
    for (int waited = 0; !up && waited < 3000; waited += 10) {
        usleep(10000);
        if (!ap2_ptp_shm_reader_open(&r)) continue;
        up = ap2_ptp_shm_read(&r, &s) && s.update_count > 0;
        ap2_ptp_shm_reader_close(&r);
    }
    assert(up);
    return t;
}

static void daemon_stop(pthread_t t)
{
    daemon_stop_flag = true;
    assert(pthread_join(t, NULL) == 0);
}

/* The test build records the daemon's acks instead of delivering them, so
 * commands are fire-and-forget; the daemon drains its socket within a tick. */
static void ctrl(const char *fmt, ...)
{
    char cmd[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);
    assert(ap2_ptp_ctrl_send(cmd, 0, NULL, 0));
    usleep(20000);
}

/* Receivers unregistered by earlier sessions free their slots: after eight
 * distinct receivers have come and gone, a ninth is still served. */
static void test_daemon_serves_new_receiver_after_old_ones_unregister(void)
{
    pthread_t t = daemon_start();
    pid_t me = getpid();
    for (int i = 1; i <= 8; i++) ctrl("R 192.0.2.%d pid=%d", i, (int)me);
    for (int i = 1; i <= 8; i++) ctrl("U 192.0.2.%d pid=%d", i, (int)me);
    ctrl("R 192.0.2.9 pid=%d", (int)me);
    assert(wait_for_sends_to("192.0.2.9", 2000));
    assert_silent_to("192.0.2.1", 600);
    daemon_stop(t);
}

/* A sync group larger than eight receivers: every member is served. */
static void test_daemon_serves_nine_receivers_at_once(void)
{
    pthread_t t = daemon_start();
    for (int i = 1; i <= 9; i++) ctrl("R 192.0.2.%d pid=%d", i, (int)getpid());
    for (int i = 1; i <= 9; i++) {
        char ip[INET_ADDRSTRLEN];
        snprintf(ip, sizeof(ip), "192.0.2.%d", i);
        assert(wait_for_sends_to(ip, 2000));
    }
    daemon_stop(t);
}

/* A stream killed before it could unregister (SIGKILL from the server) must
 * not keep its receiver in the peer set: the daemon reaps dead owners. A live
 * owner's receiver stays served. */
static void test_daemon_reaps_receivers_of_dead_clients(void)
{
    pthread_t t = daemon_start();
    ctrl("R 192.0.2.41 pid=%d", (int)getpid());

    /* The child registers its receiver and stays alive, without ever
     * unregistering, until its receiver is being served; then it exits. */
    int hold[2];
    assert(pipe(hold) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(hold[1]);
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "R 192.0.2.40 pid=%d", (int)getpid());
        ap2_ptp_ctrl_send(cmd, 0, NULL, 0);
        char c;
        while (read(hold[0], &c, 1) < 0) {}
        _exit(0);
    }
    close(hold[0]);
    assert(wait_for_sends_to("192.0.2.40", 2000));
    close(hold[1]);
    assert(waitpid(child, NULL, 0) == child);

    /* Reaping is periodic (1 s); well past that the dead owner's receiver is
     * silent while the live owner's is still served. */
    usleep(2500000);
    assert_silent_to("192.0.2.40", 600);
    assert(sends_to("192.0.2.41") > 0);
    daemon_stop(t);
}

/* A stream that registers its receiver again as followed turns that one
 * receiver over to its own clock; the others stay served. */
static void test_daemon_follows_receiver_on_reregistration(void)
{
    pthread_t t = daemon_start();
    pid_t me = getpid();
    ctrl("R 192.0.2.50 pid=%d", (int)me);
    ctrl("R 192.0.2.51 pid=%d", (int)me);
    assert(wait_for_sends_to("192.0.2.50", 2000));

    ctrl("R 192.0.2.50 F pid=%d", (int)me);
    usleep(100000);
    assert_silent_to("192.0.2.50", 600);
    assert(sends_to("192.0.2.51") > 0);
    daemon_stop(t);
}

/* A timing message as a receiver at 127.0.0.1 sends it: `type` with the
 * receiver's port identity, and for an Announce the grandmaster it names. */
static void receiver_send(int fd, int type, uint64_t grandmaster)
{
    uint8_t msg[64] = {0};
    int len = type == 0xB ? 64 : 44;
    msg[0] = 0x10 | type;
    msg[1] = 2;
    msg[3] = (uint8_t)len;
    for (int i = 0; i < 8; i++) msg[20 + i] = 0xA0 + i;
    for (int i = 0; i < 8; i++) msg[34 + 19 + i] = (grandmaster >> (56 - 8 * i)) & 0xFF;
    struct sockaddr_in dst = {.sin_family = AF_INET, .sin_port = htons(engine_port)};
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(sendto(fd, msg, (size_t)len, 0, (struct sockaddr *)&dst, sizeof(dst)) == len);
}

/* Probe the engine's clock and wait for its answer, which also proves it has
 * taken in everything the receiver sent before the probe. */
static void receiver_probe(int fd)
{
    int answered = sends_to("127.0.0.1");
    receiver_send(fd, 0x1, 0);
    for (int waited = 0; sends_to("127.0.0.1") == answered; waited += 5) {
        assert(waited < 2000);
        usleep(5000);
    }
}

/* Run `step` with the engine's log captured; returns what it logged. */
static const char *captured_log(void (*step)(int fd), int fd)
{
    static char log[1024];
    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    FILE *capture = tmpfile();
    assert(saved >= 0 && capture);
    assert(dup2(fileno(capture), STDERR_FILENO) >= 0);
    test_log_level = lINFO;
    step(fd);
    test_log_level = lSILENCE;
    fflush(stderr);
    assert(dup2(saved, STDERR_FILENO) >= 0);
    close(saved);
    rewind(capture);
    size_t n = fread(log, 1, sizeof(log) - 1, capture);
    log[n] = '\0';
    fclose(capture);
    return log;
}

static void announce_own_grandmaster(int fd)
{
    receiver_send(fd, 0xB, 0x1122334455667788ULL);
    receiver_probe(fd);
}

static void announce_our_grandmaster(int fd)
{
    /* The fixed test MAC gives the engine this clock identity. */
    receiver_send(fd, 0xB, 0x020000FFFE000001ULL);
    receiver_probe(fd);
}

/* A receiver that probes our clock yet keeps announcing a grandmaster of its
 * own, seconds apart within one probe streak, is logged once per streak. The
 * burst of Announces every receiver sends as a session starts is not, and
 * neither is a receiver that names our clock as its grandmaster.
 * Runs last: it leaves the host clock on the raw clock, stepped forward. */
static void test_engine_notes_receiver_announcing_own_grandmaster(void)
{
    const char *noted = "keeps announcing its own grandmaster";
    host_clock_set_offset_ns(0);
    sends_reset();
    struct ap2_ptp_ctx *ctx = ap2_ptp_create();
    assert(ctx);
    assert(ap2_ptp_engine_start(ctx, any_iface(), NULL));
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);

    /* The session-start burst: several Announces within a moment. */
    receiver_probe(fd);
    assert(!strstr(captured_log(announce_own_grandmaster, fd), noted));
    assert(!strstr(captured_log(announce_own_grandmaster, fd), noted));

    /* Naming our clock later in the streak is a receiver that took it. */
    host_clock_set_offset_ns(2600000000LL);
    receiver_probe(fd);
    host_clock_set_offset_ns(5200000000LL);
    assert(!strstr(captured_log(announce_our_grandmaster, fd), noted));

    /* Its own grandmaster again, this long after the first: noted, once. */
    const char *log = captured_log(announce_own_grandmaster, fd);
    assert(strstr(log, noted) && strstr(log, "gm=1122334455667788"));
    host_clock_set_offset_ns(7800000000LL);
    assert(!strstr(captured_log(announce_own_grandmaster, fd), noted));

    close(fd);
    ap2_ptp_destroy(ctx);
}

/* A stale shm object of an older, smaller layout (a daemon that was killed)
 * is replaced, not reused, so the new layout never writes past its end. */
static void test_daemon_replaces_stale_smaller_shm(void)
{
    shm_unlink(AP2_PTP_SHM_NAME);
    int fd = shm_open(AP2_PTP_SHM_NAME, O_CREAT | O_RDWR, 0644);
    assert(fd >= 0 && ftruncate(fd, 64) == 0);
    close(fd);

    pthread_t t = daemon_start();
    struct stat st;
    fd = shm_open(AP2_PTP_SHM_NAME, O_RDONLY, 0);
    assert(fd >= 0 && fstat(fd, &st) == 0);
    close(fd);
    /* Platforms that round object sizes up to a page report more than asked. */
    assert(st.st_size >= (off_t)sizeof(struct ap2_ptp_shm));
    daemon_stop(t);
}

/* ---- NQPTP compatibility (--nqptp-compat) ---- */

#define NQ_NAME "/cliairplay-nq-test"

static void nqptp_send(const char *msg)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(AP2_NQPTP_CTRL_PORT)};
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    /* With the NUL, as shairport-sync sends it. */
    assert(sendto(s, msg, strlen(msg) + 1, 0, (struct sockaddr *)&to, sizeof(to)) > 0);
    close(s);
}

/* nqptp clients read the raw clock, which a realtime host clock cannot be
 * converted to. Runs before any test sets a host clock offset. */
static void test_daemon_nqptp_needs_the_raw_clock(void)
{
    int64_t off;
    assert(!host_clock_offset_ns(&off));
    volatile bool stop = true;
    assert(ap2_ptp_run_daemon(any_iface(), 0, true, &stop) == AP2_PTP_DAEMON_EXIT_ERROR);
}

/* A real nqptp holding the control port is reported with its own exit code,
 * so the server can tell it apart and fall back. */
static void test_daemon_nqptp_port_taken(void)
{
    host_clock_set_offset_ns(0);
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(AP2_NQPTP_CTRL_PORT)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(s, (struct sockaddr *)&a, sizeof(a)) == 0);
    volatile bool stop = true;
    assert(ap2_ptp_run_daemon(any_iface(), 0, true, &stop) == AP2_PTP_DAEMON_EXIT_NQPTP);
    close(s);
}

/* shairport-sync's startup: a bare "T", then it needs a readable version-11
 * clock within 0.5 s. Naming a sender then makes it a followed timing peer,
 * which the daemon never sends its own grandmaster timing to. */
static void test_daemon_nqptp_serves_shairport_sync(void)
{
    host_clock_set_offset_ns(0);
    shm_unlink(NQ_NAME);
    daemon_nqptp = true;
    pthread_t t = daemon_start();

    nqptp_send(NQ_NAME " T");
    int fd = -1;
    for (int waited = 0; fd < 0 && waited < 500; waited += 10) {
        fd = shm_open(NQ_NAME, O_RDONLY, 0);
        if (fd < 0) usleep(10000);
    }
    assert(fd >= 0);
    struct ap2_nqptp_smi *smi = mmap(NULL, sizeof(*smi), PROT_READ, MAP_SHARED, fd, 0);
    assert(smi != MAP_FAILED);
    close(fd);
    assert(smi->version == AP2_NQPTP_SMI_VERSION);
    assert(smi->main.master_clock_id == 0);

    /* The sender is followed, so our grandmaster is not offered to it, while
     * a stream's receiver is still served. */
    nqptp_send(NQ_NAME " T 192.0.2.60");
    nqptp_send(NQ_NAME " B");
    ctrl("R 192.0.2.61 pid=%d", (int)getpid());
    assert(wait_for_sends_to("192.0.2.61", 2000));
    assert_silent_to("192.0.2.60", 600);
    /* No Sync from the sender yet: still no clock. */
    assert(smi->main.master_clock_id == 0);

    daemon_stop(t);
    daemon_nqptp = false;
    /* Left for its holder, saying there is no clock. */
    assert(smi->version == AP2_NQPTP_SMI_VERSION && smi->main.master_clock_id == 0);
    munmap(smi, sizeof(*smi));
    shm_unlink(NQ_NAME);
}

/* A phone at 127.0.0.1 playing to shairport-sync, its clock ahead of ours. */
struct phone {
    int fd;
    uint16_t seq;
    uint64_t grandmaster;
    int64_t ahead_ns;
    uint64_t stopped_at;            /* its clock stands still at this time; 0: it runs */
};

#define PHONE_CLOCK 0xA0A1A2A3A4A5A6A7ULL     /* the identity in receiver_send() */
#define PHONE_MARGIN_NS 200000000LL           /* a busy machine takes a Sync in late */

/* One Announce, two-step Sync and Follow_Up, as the phone repeats them. */
static void phone_send(struct phone *p)
{
    receiver_send(p->fd, 0xB, p->grandmaster);
    struct sockaddr_in dst = {.sin_family = AF_INET, .sin_port = htons(engine_port)};
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    uint64_t at = p->stopped_at ? p->stopped_at
                                : host_clock_now_ns() + (uint64_t)p->ahead_ns;
    uint8_t msg[44] = {0};
    msg[1] = 2;
    msg[3] = sizeof(msg);
    for (int i = 0; i < 8; i++) msg[20 + i] = 0xA0 + i;
    p->seq++;
    msg[30] = p->seq >> 8;
    msg[31] = p->seq & 0xFF;
    msg[0] = 0x10;                  /* Sync, its time follows */
    msg[6] = 0x02;
    assert(sendto(p->fd, msg, sizeof(msg), 0, (struct sockaddr *)&dst, sizeof(dst)) > 0);
    msg[0] = 0x18;                  /* Follow_Up, with a correction of 90 to 105 us */
    msg[6] = 0;
    uint64_t corr = (90000ULL + 1000 * (p->seq % 16)) << 16;
    for (int i = 0; i < 8; i++) msg[8 + i] = (corr >> (56 - 8 * i)) & 0xFF;
    uint64_t sec = at / 1000000000ULL;
    uint32_t ns = (uint32_t)(at % 1000000000ULL);
    for (int i = 0; i < 6; i++) msg[34 + i] = (sec >> (40 - 8 * i)) & 0xFF;
    for (int i = 0; i < 4; i++) msg[40 + i] = (ns >> (24 - 8 * i)) & 0xFF;
    assert(sendto(p->fd, msg, sizeof(msg), 0, (struct sockaddr *)&dst, sizeof(dst)) > 0);
}

/* Keep the phone sending until shairport-sync reads this clock (0: none). */
static struct ap2_nqptp_smi_set phone_until(struct phone *p, struct ap2_nqptp_smi *smi,
                                            uint64_t clock_id)
{
    for (int waited = 0; smi->main.master_clock_id != clock_id; waited += 20) {
        assert(waited < 3000);
        phone_send(p);
        usleep(20000);
    }
    return smi->main;
}

static void assert_reads_phone(struct ap2_nqptp_smi_set s, const struct phone *p)
{
    int64_t error = (int64_t)s.local_to_master_time_offset - p->ahead_ns;
    if (llabs(error) >= PHONE_MARGIN_NS) fprintf(stderr, "%lld ns off\n", (long long)error);
    assert(llabs(error) < PHONE_MARGIN_NS);
}

/* shairport-sync reads the sender's clock through the daemon: that clock moving
 * to another grandmaster or standing still during a pause gives it the right time
 * at once, without the 400 ms it holds back for a clock it has not used before. */
static void test_daemon_nqptp_tracks_the_senders_clock(void)
{
    host_clock_set_offset_ns(0);
    shm_unlink(NQ_NAME);
    daemon_nqptp = true;
    pthread_t t = daemon_start();
    nqptp_send(NQ_NAME " T 127.0.0.1");
    nqptp_send(NQ_NAME " B");
    int fd = -1;
    for (int waited = 0; fd < 0; waited += 10) {
        assert(waited < 2000);
        usleep(10000);
        fd = shm_open(NQ_NAME, O_RDONLY, 0);
    }
    struct ap2_nqptp_smi *smi = mmap(NULL, sizeof(*smi), PROT_READ, MAP_SHARED, fd, 0);
    assert(smi != MAP_FAILED);
    close(fd);

    struct phone p = {.fd = socket(AF_INET, SOCK_DGRAM, 0), .grandmaster = PHONE_CLOCK,
                      .ahead_ns = 7000000000LL};
    assert(p.fd >= 0);
    struct ap2_nqptp_smi_set first = phone_until(&p, smi, PHONE_CLOCK);
    assert_reads_phone(first, &p);
    assert(first.master_clock_start_time != 0);

    /* A pause: the clock stands still, so it falls behind ours meanwhile. */
    uint64_t paused_ns = host_clock_now_ns();
    p.stopped_at = paused_ns + (uint64_t)p.ahead_ns;
    phone_until(&p, smi, 0);
    for (int i = 0; i < 20; i++) {
        phone_send(&p);
        usleep(20000);
    }
    assert(smi->main.master_clock_id == 0);
    p.ahead_ns -= (int64_t)(host_clock_now_ns() - paused_ns);
    p.stopped_at = 0;
    struct ap2_nqptp_smi_set resumed = phone_until(&p, smi, PHONE_CLOCK);
    assert_reads_phone(resumed, &p);
    assert(resumed.master_clock_start_time == first.master_clock_start_time);
    assert(resumed.clock_change_offset == 0);

    /* A HomePod joins and becomes the grandmaster. */
    p.grandmaster = 0x1122334455667788ULL;
    p.ahead_ns += 5000000000LL;
    struct ap2_nqptp_smi_set moved = phone_until(&p, smi, p.grandmaster);
    assert_reads_phone(moved, &p);
    assert(moved.master_clock_start_time == first.master_clock_start_time);
    int64_t change = (int64_t)moved.clock_change_offset;
    assert(llabs(change + 5000000000LL) < PHONE_MARGIN_NS);

    close(p.fd);
    daemon_stop(t);
    daemon_nqptp = false;
    munmap(smi, sizeof(*smi));
    shm_unlink(NQ_NAME);
}

struct named_test { const char *name; void (*fn)(void); };

int main(int argc, char **argv)
{
    static const struct named_test tests[] = {
        {"engine_without_peers_stays_silent", test_engine_without_peers_stays_silent},
        {"engine_start_serves_device_before_setpeers",
         test_engine_start_serves_device_before_setpeers},
        {"engine_goes_quiet_when_peers_are_cleared",
         test_engine_goes_quiet_when_peers_are_cleared},
        {"engine_follows_receiver_mid_session", test_engine_follows_receiver_mid_session},
        {"engine_reannounces_once_after_peer_kick",
         test_engine_reannounces_once_after_peer_kick},
        {"engine_sends_no_extra_announce_without_kick",
         test_engine_sends_no_extra_announce_without_kick},
        {"engine_kick_inside_window_does_not_stack",
         test_engine_kick_inside_window_does_not_stack},
        {"daemon_serves_new_receiver_after_old_ones_unregister",
         test_daemon_serves_new_receiver_after_old_ones_unregister},
        {"daemon_serves_nine_receivers_at_once", test_daemon_serves_nine_receivers_at_once},
        {"daemon_reaps_receivers_of_dead_clients", test_daemon_reaps_receivers_of_dead_clients},
        {"daemon_follows_receiver_on_reregistration",
         test_daemon_follows_receiver_on_reregistration},
        {"daemon_replaces_stale_smaller_shm", test_daemon_replaces_stale_smaller_shm},
        {"daemon_nqptp_needs_the_raw_clock", test_daemon_nqptp_needs_the_raw_clock},
        {"daemon_nqptp_port_taken", test_daemon_nqptp_port_taken},
        {"daemon_nqptp_serves_shairport_sync", test_daemon_nqptp_serves_shairport_sync},
        {"daemon_nqptp_tracks_the_senders_clock", test_daemon_nqptp_tracks_the_senders_clock},
        {"engine_notes_receiver_announcing_own_grandmaster",
         test_engine_notes_receiver_announcing_own_grandmaster},
    };
    /* An optional argument runs one test by name. */
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        tests[i].fn();
    }
    printf("test_ap2_ptp: all tests passed\n");
    return 0;
}
