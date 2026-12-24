/*
 * AirPlay 2 PTP - sender-side timing engine
 *
 * AirPlay 2 receivers slave to the SENDER's clock via PTP in the gPTP
 * (IEEE 802.1AS) dialect over UDP 319/320: every TX message carries
 * majorSdoId=1 (receivers silently discard plain-1588 framing), the announce
 * dataset mirrors iOS senders (priority 128, clockClass 6, PATH_TRACE TLV),
 * and timing is served UNICAST to the session's timing peers. The engine
 * always holds grandmaster for its session — receivers only follow a clock
 * from the timing-peer list and cannot anchor to their own — and answers
 * Delay_Req/Pdelay_Req/Signaling from the receivers.
 *
 * Deployment modes:
 *   - In-process: a single stream runs the engine itself (binds 319/320).
 *   - Shared daemon (`cliairplay --ptp-daemon` + per-stream `--ptp-shared`):
 *     one process per host owns 319/320 and publishes the clock over POSIX
 *     shm (see ap2_ptp_shm.h); streams attach read-only, so any number of
 *     concurrent players share one timeline for multi-room sync.
 *
 * This file also implements a minimal NTP timing responder, which native
 * AirPlay 2 sessions use instead of the PTP engine with `--timing ntp`, for
 * receivers without SupportsPTP, or when UDP 319/320 cannot be bound.
 *
 * Copyright (C) 2024-2026 Music Assistant Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <time.h>
#include <signal.h>

#include "../libraop/crosstools/src/platform.h"
#include "../libraop/crosstools/src/cross_net.h"
#include "../libraop/src/raop_client.h"
#include "cross_log.h"
#include "ap2_nqptp.h"
#include "ap2_ptp.h"
#include "ap2_ptp_offset.h"
#include "ap2_ptp_peers.h"
#include "ap2_ptp_shm.h"
#include "host_clock.h"

extern log_level *loglevel;

/* ---- PTP (IEEE 1588-2008) grandmaster constants ---- */

#define PTP_MCAST_ADDR      "224.0.1.129"   /* primary PTP multicast group */
#define PTP_EVENT_PORT      319             /* Sync, Delay_Req */
#define PTP_GENERAL_PORT    320             /* Announce, Follow_Up, Delay_Resp */
#define PTP_DOMAIN          0
#define PTP_VERSION         2
#define PTP_HDR_LEN         34

/* messageType (low nibble of byte 0) */
#define PTP_MSG_SYNC             0x0
#define PTP_MSG_DELAY_REQ        0x1
#define PTP_MSG_PDELAY_REQ       0x2
#define PTP_MSG_PDELAY_RESP      0x3
#define PTP_MSG_FOLLOW_UP        0x8
#define PTP_MSG_DELAY_RESP       0x9
#define PTP_MSG_PDELAY_RESP_FUP  0xA
#define PTP_MSG_ANNOUNCE         0xB
#define PTP_MSG_SIGNALING        0xC

/* Unicast-negotiation TLVs (IEEE-1588 16.1). Apple receivers request unicast
 * Announce/Sync/Delay_Resp from the sender's clock via Signaling. */
#define PTP_TLV_REQUEST_UNICAST 0x0004
#define PTP_TLV_GRANT_UNICAST   0x0005

/* flagField, expressed as (octet6 << 8) | octet7 */
#define PTP_FLAG_TWO_STEP       0x0200
#define PTP_FLAG_UNICAST        0x0400
#define PTP_FLAG_PTP_TIMESCALE  0x0008

/* Best-master-clock advertisement. Lower Priority1 wins BMCA; ~248 is
 * competitive against the values observed from Apple grandmasters so we tend
 * to be selected as the group's grandmaster. */
/* The grandmaster dataset iOS senders announce (from owntone's libairptp, which
 * mirrors captured iOS traffic): priority 128, clockClass 6 (GPS-locked),
 * accuracy 0x21 (100ns), variance 0x436A, timeSource GPS. Receivers compare
 * this against their own clock (Sonos: 248/248/0xFE/0x436A), so it must
 * out-rank them for the session anchor to be valid. */
#define PTP_PRIORITY1       128
#define PTP_PRIORITY2       128
#define PTP_CLOCK_CLASS     6
#define PTP_CLOCK_ACCURACY  0x21
#define PTP_LOG_VARIANCE    0x436A
#define PTP_TIME_SOURCE     0x20            /* GPS */

#define PTP_ANNOUNCE_INTERVAL_NS  1000000000ULL   /* 1 s   -> logInterval 0  */
#define PTP_SYNC_INTERVAL_NS       125000000ULL   /* 125 ms -> logInterval -3 */
#define PTP_LOG_ANNOUNCE_INTERVAL  0
#define PTP_LOG_SYNC_INTERVAL      (-3)
/* One extra Announce this long after each peer kick: receivers such as Sonos,
 * Samsung and WiiM qualify our clock only after two Announces that arrive
 * once they have the peer list, and would otherwise wait for the next
 * periodic one. */
#define PTP_KICK_REANNOUNCE_NS     150000000ULL   /* 150 ms */

/* Sizes the fixed peer tables (engine peer list, exchange slots, the follow
 * table mirrored in shm), well above any real multi-room group. The daemon
 * reuses slots and reaps dead owners, so this caps receivers at one moment,
 * not over its lifetime. */
#define PTP_MAX_PEERS       AP2_PTP_MAX_PEERS

/* Per-peer exchange-streak slots, deliberately sized above PTP_MAX_PEERS so
 * evicted history (see ptp_track_exchange) is rare. */
#define PTP_EXCHANGE_SLOTS  (2 * PTP_MAX_PEERS)

/* ---- BMCA / slave tuning ---- */

/* Revert to grandmaster if the elected peer stops announcing for this long
 * (3x the 1 s announce interval, so a couple of dropped Announces don't flap). */
#define PTP_PEER_SILENCE_NS    3000000000ULL      /* 3 s */
/* A followed receiver's clock (struct ptp_follow) whose Sync has been silent
 * this long is dropped, so a stream to it falls back to our own timeline
 * rather than anchoring on a dead offset. */
#define PTP_FOLLOW_STALE_NS    60000000000ULL     /* 60 s */
/* Every followed receiver is also a timing peer (registered "R <ip> F"), so we
 * can never need to follow more receivers than we serve: size the follow table
 * to PTP_MAX_PEERS. Must equal AP2_PTP_SHM_MAX_FOLLOW, the daemon's mirror of
 * this table in shared memory. */
#define PTP_MAX_FOLLOW PTP_MAX_PEERS
_Static_assert(PTP_MAX_FOLLOW == AP2_PTP_SHM_MAX_FOLLOW,
               "engine and shm follow tables must match; bump AP2_PTP_SHM_MAX_FOLLOW "
               "(and AP2_PTP_SHM_VERSION) when PTP_MAX_PEERS changes");

/* A receiver whose own clock we follow instead of serving ours: a HomePod
 * that never takes a sender's clock stays silent on a sender-anchored stream.
 * Slaving to its clock (the unicast Sync/Follow_Up it sends us once we stop
 * offering ours) and expressing the session anchor in ITS timeline makes it
 * play. Kept per receiver so the engine can still serve its own grandmaster
 * to every other peer at the same time (multi-room with mixed receivers). */
struct ptp_follow {
    struct in_addr addr;            /* s_addr == 0: free slot */
    bool have_clock;                /* an Announce named its grandmaster */
    uint64_t clock_id;              /* its grandmasterIdentity (timeline id) */
    struct ap2_ptp_offset offset;   /* local -> its clock */
    uint64_t lock_ns;               /* local ns of its first offset sample; 0: none yet */
    uint64_t sync_origin_ns;        /* its clock's time in the last Sync */
    uint16_t sync_seq;              /* and that Sync's sequence id */
    bool stopped;                   /* its clock stands still */
    uint64_t last_ns;               /* local ns of its last Announce/Sync */
    bool pending_sync_valid;        /* two-step Sync awaiting its Follow_Up */
    uint16_t pending_sync_seq;
    uint64_t pending_sync_rx_ns;
    int64_t pending_sync_corr_ns;
};

/* A receiver mid-session probes at least ~1 Hz, so 3 s of silence means its
 * PTP client stopped (session teardown); the next probe then starts a NEW
 * streak, which is what clock-readiness is measured from. */
#define PTP_EXCHANGE_GAP_NS    ((uint64_t)AP2_PTP_EXCHANGE_GAP_MS * 1000000ULL)

/* A receiver that takes our clock announces a grandmaster of its own only in
 * the first moments of a session (three Announces within ~0.4 s). One that
 * still does this much later within one probe streak has not taken it. */
#define PTP_OWN_GM_SPAN_NS     5000000000ULL      /* 5 s */

/* An IEEE-1588 best-master dataset: the grandmaster attributes carried in an
 * Announce (or synthesised for ourselves), enough to run the dataset
 * comparison and to name the elected timeline. */
struct ptp_dataset {
    uint8_t  priority1;                    /* grandmasterPriority1 */
    uint8_t  clock_class;                  /* grandmasterClockQuality.clockClass */
    uint8_t  clock_accuracy;               /* grandmasterClockQuality.clockAccuracy */
    uint16_t offset_scaled_log_variance;   /* grandmasterClockQuality.offsetScaledLogVariance */
    uint8_t  priority2;                    /* grandmasterPriority2 */
    uint64_t grandmaster_identity;         /* grandmasterIdentity */
    uint16_t steps_removed;                /* stepsRemoved */
    uint64_t source_port_identity;         /* sourcePortIdentity clockId of the Announce sender */
};

struct ap2_ptp_ctx {
    /* NTP timing responder */
    int timing_sock;
    pthread_t timing_thread;
    bool running;
    char *device_ip;

    /* PTP grandmaster engine */
    uint64_t clock_id;
    bool clock_id_set;
    int event_sock;              /* UDP 319 */
    int general_sock;            /* UDP 320 */
    pthread_t ptp_thread;
    bool ptp_running;
    bool engine_active;
    struct in_addr bind_addr;    /* multicast join interface (INADDR_ANY = default) */
    struct in_addr mcast_addr;
    uint16_t sync_seq;
    uint16_t announce_seq;
    uint16_t signaling_seq;
    /* Timing messages go unicast to every entry here; Apple receivers consume
     * the session clock as unicast PTP and never join an open multicast election. */
    char *peers[PTP_MAX_PEERS];
    int npeers;

    /* ---- BMCA / slave state (guarded by lock) ---- */
    pthread_mutex_t lock;
    bool is_grandmaster;            /* true: we drive the timeline; false: slaved to a peer */
    /* The AirPlay sender is the session's timing authority: receivers only
     * consider masters from the SETPEERS timing-peer list (i.e. us) and cannot
     * follow their own clock, so surrendering the timeline mutes them. With
     * hold_master (the default) a competing Announce is recorded but never
     * wins the election; the BMCA/slave machinery below stays available for
     * diagnostics and the synthetic harness. */
    bool hold_master;
    bool hold_notice_logged;        /* one INFO line per session about an ignored peer GM */
    /* Followed receivers (see struct ptp_follow): the addresses registered
     * with ap2_ptp_follow_receiver() (in-process) or `R <ip> F` (daemon), and
     * the clocks learnt from their Announce/Sync. */
    struct ptp_follow follow[PTP_MAX_FOLLOW];
    struct in_addr follow_cfg[PTP_MAX_FOLLOW];
    int nfollow_cfg;
    /* The receiver this (streaming) context serves, for the getters below to
     * pick its followed clock: device_ip in-process, shared_ip via the daemon. */
    struct in_addr own_receiver;
    bool unicast_granted;           /* a peer negotiated unicast PTP via Signaling */
    bool peer_kick;                 /* send timing immediately after peer registration */
    uint64_t master_clock_id;       /* elected GM identity (peer's grandmasterIdentity when slaving) */
    struct ap2_ptp_offset master_offset; /* local -> master (add to local for master time) */
    bool have_peer;                 /* at least one peer Announce parsed */
    struct ptp_dataset best_peer;   /* most recent competing dataset */
    uint64_t last_peer_announce_ns; /* local ns of the most recent peer Announce (silence detect) */
    /* Two-step Sync/Follow_Up pairing (single outstanding, keyed by sequenceId). */
    bool pending_sync_valid;
    uint16_t pending_sync_seq;
    uint64_t pending_sync_rx_ns;    /* t2: local reception time of the Sync */
    int64_t pending_sync_corr_ns;   /* correctionField carried on the Sync */

    /* ---- receiver exchange-streak tracking (guarded by lock) ---- */
    /* Per-peer probe-streak state; see PTP_EXCHANGE_GAP_NS and
     * ptp_track_exchange(). addr.s_addr == 0 marks a free slot. */
    struct {
        struct in_addr addr;
        uint64_t first_ns, third_ns, last_ns;
        uint32_t count;
        uint64_t own_gm_ns;     /* first Announce of its own grandmaster this streak */
        bool own_gm_noted;      /* ptp_note_own_grandmaster logged this streak */
    } exchange[PTP_EXCHANGE_SLOTS];

    /* ---- shared daemon clock (streaming side, --ptp-shared) ---- */
    /* When shm_active, the master getters below read the elected clock from the
     * daemon's shared memory instead of this engine (which is not running in a
     * streaming process); ap2_client.c is oblivious to the source. */
    bool shm_active;
    struct ap2_ptp_shm_reader shm_reader;
    char *shared_ip;                /* receiver IP registered with the daemon (for unregister) */
};

/* ---- NTP timing responder ---- */

static void *timing_thread_func(void *arg)
{
    struct ap2_ptp_ctx *ctx = (struct ap2_ptp_ctx *)arg;
    uint8_t buf[256];
    struct sockaddr_in addr;
    socklen_t addr_len;

    struct timeval tv = {.tv_sec = 1};
    setsockopt(ctx->timing_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    while (ctx->running) {
        addr_len = sizeof(addr);
        int n = recvfrom(ctx->timing_sock, buf, sizeof(buf), 0,
                         (struct sockaddr *)&addr, &addr_len);
        if (n < 32 || !ctx->running) continue;

        /* Check for timing request: byte[1] == 0xD2 */
        if (buf[1] != 0xD2) continue;

        /* Build timing response */
        uint8_t resp[32];
        memset(resp, 0, 32);
        resp[0] = 0x80;
        resp[1] = 0xD3;  /* timing response */

        /* Reference time = request's send time (bytes 24-31) */
        memcpy(resp + 8, buf + 24, 8);

        /* Receive time = now, on the NTP clock the sync packets carry: the
         * receiver reads their times through the offset these replies give. */
        uint64_t now = raopcl_get_ntp(NULL);
        uint32_t sec = (uint32_t)(now >> 32);
        uint32_t frac = (uint32_t)now;

        resp[16] = (sec >> 24) & 0xFF;
        resp[17] = (sec >> 16) & 0xFF;
        resp[18] = (sec >> 8) & 0xFF;
        resp[19] = sec & 0xFF;
        resp[20] = (frac >> 24) & 0xFF;
        resp[21] = (frac >> 16) & 0xFF;
        resp[22] = (frac >> 8) & 0xFF;
        resp[23] = frac & 0xFF;

        /* Send time = same as receive time (we respond immediately) */
        memcpy(resp + 24, resp + 16, 8);

        sendto(ctx->timing_sock, resp, 32, 0,
               (struct sockaddr *)&addr, addr_len);
    }

    return NULL;
}

/* ---- PTP grandmaster engine ---- */

/* Write the 10-byte PTP timestamp: 48-bit seconds (BE) + 32-bit nanoseconds (BE). */
static void ptp_write_ts(uint8_t *b, uint64_t ns)
{
    uint64_t sec = ns / 1000000000ULL;
    uint32_t nsec = (uint32_t)(ns % 1000000000ULL);
    b[0] = (sec >> 40) & 0xFF;
    b[1] = (sec >> 32) & 0xFF;
    b[2] = (sec >> 24) & 0xFF;
    b[3] = (sec >> 16) & 0xFF;
    b[4] = (sec >> 8) & 0xFF;
    b[5] = sec & 0xFF;
    b[6] = (nsec >> 24) & 0xFF;
    b[7] = (nsec >> 16) & 0xFF;
    b[8] = (nsec >> 8) & 0xFF;
    b[9] = nsec & 0xFF;
}

/* Write the common 34-byte PTPv2 message header. */
static void ptp_write_hdr(uint8_t *b, int msg_type, uint16_t msg_len, uint16_t flags,
                          uint64_t clock_id, uint16_t seq, uint8_t control, int8_t log_interval)
{
    memset(b, 0, PTP_HDR_LEN);
    /* majorSdoId (transportSpecific) = 1: AirPlay receivers run the gPTP
     * (IEEE 802.1AS) profile over UDP and silently DISCARD any PTP message
     * with majorSdoId 0, so a plain-1588 first byte hides our clock from
     * them entirely (confirmed against a Sonos packet capture). */
    b[0] = 0x10 | (msg_type & 0x0F);
    b[1] = PTP_VERSION & 0x0F;       /* reserved=0 | versionPTP=2 */
    b[2] = (msg_len >> 8) & 0xFF;
    b[3] = msg_len & 0xFF;
    b[4] = PTP_DOMAIN;
    b[6] = (flags >> 8) & 0xFF;      /* flagField octet 6 */
    b[7] = flags & 0xFF;             /* flagField octet 7 */
    /* correctionField (8..15) and messageTypeSpecific (16..19) stay zero */
    for (int i = 0; i < 8; i++) b[20 + i] = (clock_id >> (56 - 8 * i)) & 0xFF;
    b[28] = 0x80; b[29] = 0x05;      /* sourcePortIdentity.portNumber, as iOS */
    b[30] = (seq >> 8) & 0xFF;
    b[31] = seq & 0xFF;
    b[32] = control;
    b[33] = (uint8_t)log_interval;
}

static bool ptp_follow_is_configured(struct ap2_ptp_ctx *ctx, struct in_addr addr);
static bool ptp_shared_send_register(const char *ip, bool follow, int timeout_ms,
                                     char *ack, int ack_len);

/* Send a PTP message unicast to every timing peer, as iOS senders do (never an
 * open multicast election). Without timing peers nothing is sent. */
static void ptp_send(struct ap2_ptp_ctx *ctx, int sock, uint16_t port,
                     const uint8_t *buf, int len)
{
    /* Snapshot the peer list under the lock: SETPEERS mutates it from the
     * session thread while this runs on the PTP thread. */
    struct in_addr peers[PTP_MAX_PEERS];
    int npeers = 0;
    pthread_mutex_lock(&ctx->lock);
    for (int i = 0; i < ctx->npeers && npeers < PTP_MAX_PEERS; i++) {
        if (inet_pton(AF_INET, ctx->peers[i], &peers[npeers]) != 1) continue;
        /* A followed receiver is the master of its own session: never offer
         * it our grandmaster, or it competes instead of syncing us. */
        if (ptp_follow_is_configured(ctx, peers[npeers])) continue;
        npeers++;
    }
    pthread_mutex_unlock(&ctx->lock);

    for (int i = 0; i < npeers; i++) {
        struct sockaddr_in u = {.sin_family = AF_INET, .sin_port = htons(port)};
        u.sin_addr = peers[i];
        sendto(sock, buf, len, 0, (struct sockaddr *)&u, sizeof(u));
    }
}

/* Periodic Signaling (iOS sends one per second to its timing peers): two
 * Apple ORGANIZATION_EXTENSION TLVs (OUI 00:0D:93, subtypes 1 and 5) whose
 * payload starts 00 00 03 01, remainder zero. 106 bytes total. */
static void ptp_send_signaling(struct ap2_ptp_ctx *ctx)
{
    uint16_t len = PTP_HDR_LEN + 10 + 26 + 36;
    uint8_t b[PTP_HDR_LEN + 10 + 26 + 36];
    memset(b, 0, sizeof(b));
    ptp_write_hdr(b, PTP_MSG_SIGNALING, len,
                  PTP_FLAG_UNICAST | PTP_FLAG_PTP_TIMESCALE,
                  ctx->clock_id, ctx->signaling_seq, 0x05, -128);
    /* targetPortIdentity left zero (wildcard) */
    uint8_t *tlv = b + PTP_HDR_LEN + 10;
    tlv[0] = 0x00; tlv[1] = 0x03; tlv[2] = 0x00; tlv[3] = 0x16;   /* len 22 */
    tlv[4] = 0x00; tlv[5] = 0x0D; tlv[6] = 0x93;
    tlv[7] = 0x00; tlv[8] = 0x00; tlv[9] = 0x01;
    tlv[10] = 0x00; tlv[11] = 0x00; tlv[12] = 0x03; tlv[13] = 0x01;
    tlv += 26;
    tlv[0] = 0x00; tlv[1] = 0x03; tlv[2] = 0x00; tlv[3] = 0x20;   /* len 32 */
    tlv[4] = 0x00; tlv[5] = 0x0D; tlv[6] = 0x93;
    tlv[7] = 0x00; tlv[8] = 0x00; tlv[9] = 0x05;
    tlv[10] = 0x00; tlv[11] = 0x00; tlv[12] = 0x03; tlv[13] = 0x01;
    ptp_send(ctx, ctx->general_sock, PTP_GENERAL_PORT, b, len);
    ctx->signaling_seq++;
}

static void ptp_send_announce(struct ap2_ptp_ctx *ctx)
{
    /* iOS-shaped Announce: flags UNICAST|TIMESCALE, originTimestamp 0,
     * currentUtcOffset 0, control 0, and a PATH_TRACE TLV carrying the clock
     * id (receivers running the gPTP profile expect it; 76 bytes total). */
    uint8_t b[96];
    uint16_t len = PTP_HDR_LEN + 30 + 12;
    ptp_write_hdr(b, PTP_MSG_ANNOUNCE, len, PTP_FLAG_UNICAST | PTP_FLAG_PTP_TIMESCALE,
                  ctx->clock_id, ctx->announce_seq, 0x00, PTP_LOG_ANNOUNCE_INTERVAL);
    uint8_t *body = b + PTP_HDR_LEN;
    memset(body, 0, 10);                          /* originTimestamp = 0 (as iOS) */
    body[10] = 0; body[11] = 0;                   /* currentUtcOffset = 0 (as iOS) */
    body[12] = 0;                                 /* reserved */
    body[13] = PTP_PRIORITY1;
    body[14] = PTP_CLOCK_CLASS;
    body[15] = PTP_CLOCK_ACCURACY;
    body[16] = (PTP_LOG_VARIANCE >> 8) & 0xFF;
    body[17] = PTP_LOG_VARIANCE & 0xFF;
    body[18] = PTP_PRIORITY2;
    for (int i = 0; i < 8; i++) body[19 + i] = (ctx->clock_id >> (56 - 8 * i)) & 0xFF;
    body[27] = 0; body[28] = 0;                   /* stepsRemoved = 0 */
    body[29] = PTP_TIME_SOURCE;
    /* PATH_TRACE TLV: type 0x0008, length 8, value = grandmaster clock id */
    body[30] = 0x00; body[31] = 0x08;
    body[32] = 0x00; body[33] = 0x08;
    for (int i = 0; i < 8; i++) body[34 + i] = (ctx->clock_id >> (56 - 8 * i)) & 0xFF;

    ptp_send(ctx, ctx->general_sock, PTP_GENERAL_PORT, b, len);
    LOG_DEBUG("[PTP] TX Announce seq=%u gm=%016" PRIx64 " prio1=%d", ctx->announce_seq,
              ctx->clock_id, PTP_PRIORITY1);
    ctx->announce_seq++;
}

/* Two-step master: emit Sync (empty originTimestamp) then Follow_Up carrying
 * the precise egress time. Both share one sequenceId. */
static void ptp_send_sync(struct ap2_ptp_ctx *ctx)
{
    uint16_t seq = ctx->sync_seq;
    uint16_t len = PTP_HDR_LEN + 10;

    uint8_t s[PTP_HDR_LEN + 10];
    ptp_write_hdr(s, PTP_MSG_SYNC, len,
                  PTP_FLAG_UNICAST | PTP_FLAG_PTP_TIMESCALE | PTP_FLAG_TWO_STEP,
                  ctx->clock_id, seq, 0x00, PTP_LOG_SYNC_INTERVAL);
    memset(s + PTP_HDR_LEN, 0, 10);               /* originTimestamp = 0 (two-step) */
    ptp_send(ctx, ctx->event_sock, PTP_EVENT_PORT, s, len);
    uint64_t egress = ap2_ptp_now_ns(ctx);        /* best-effort software egress time */

    /* Follow_Up carries the precise timestamp plus the two TLVs iOS appends:
     * the 802.1AS Follow_Up information TLV (zeroed rate/phase fields) and an
     * Apple TLV repeating the clock id. 96 bytes total. */
    uint16_t flen = PTP_HDR_LEN + 10 + 32 + 20;
    uint8_t f[PTP_HDR_LEN + 10 + 32 + 20];
    memset(f, 0, sizeof(f));
    ptp_write_hdr(f, PTP_MSG_FOLLOW_UP, flen,
                  PTP_FLAG_UNICAST | PTP_FLAG_PTP_TIMESCALE,
                  ctx->clock_id, seq, 0x00, PTP_LOG_SYNC_INTERVAL);
    ptp_write_ts(f + PTP_HDR_LEN, egress);        /* preciseOriginTimestamp */
    uint8_t *tlv = f + PTP_HDR_LEN + 10;
    /* 802.1AS Follow_Up information: ORG_EXT, len 28, OUI 00:80:C2 subtype 1 */
    tlv[0] = 0x00; tlv[1] = 0x03; tlv[2] = 0x00; tlv[3] = 0x1C;
    tlv[4] = 0x00; tlv[5] = 0x80; tlv[6] = 0xC2;
    tlv[7] = 0x00; tlv[8] = 0x00; tlv[9] = 0x01;  /* remaining 22 bytes zero */
    tlv += 32;
    /* Apple clock-id TLV: ORG_EXT, len 16, OUI 00:0D:93 subtype 4 + clock id */
    tlv[0] = 0x00; tlv[1] = 0x03; tlv[2] = 0x00; tlv[3] = 0x10;
    tlv[4] = 0x00; tlv[5] = 0x0D; tlv[6] = 0x93;
    tlv[7] = 0x00; tlv[8] = 0x00; tlv[9] = 0x04;
    for (int i = 0; i < 8; i++) tlv[10 + i] = (ctx->clock_id >> (56 - 8 * i)) & 0xFF;
    ptp_send(ctx, ctx->general_sock, PTP_GENERAL_PORT, f, flen);

    LOG_DEBUG("[PTP] TX Sync+Follow_Up seq=%u t=%" PRIu64 "ns", seq, egress);
    ctx->sync_seq++;
}

/* Answer a received Delay_Req with a Delay_Resp echoing the requester's
 * port identity and sequenceId, and our receive timestamp. */
static void ptp_send_delay_resp(struct ap2_ptp_ctx *ctx, const uint8_t *req, uint64_t rx_ns,
                                const struct sockaddr_in *requester)
{
    uint16_t seq = (req[30] << 8) | req[31];
    uint16_t len = PTP_HDR_LEN + 10 + 10;
    uint8_t b[PTP_HDR_LEN + 10 + 10];
    ptp_write_hdr(b, PTP_MSG_DELAY_RESP, len,
                  PTP_FLAG_UNICAST | PTP_FLAG_PTP_TIMESCALE | PTP_FLAG_TWO_STEP,
                  ctx->clock_id, seq, 0x00, PTP_LOG_SYNC_INTERVAL);
    ptp_write_ts(b + PTP_HDR_LEN, rx_ns);              /* receiveTimestamp */
    memcpy(b + PTP_HDR_LEN + 10, req + 20, 10);        /* requestingPortIdentity */
    /* Unicast to the requester ONLY: with several receivers on one clock
     * (multi-room daemon) a broadcast reply delivers every receiver the
     * others' responses as well. */
    struct sockaddr_in dst = *requester;
    dst.sin_port = htons(PTP_GENERAL_PORT);
    sendto(ctx->general_sock, b, len, 0, (struct sockaddr *)&dst, sizeof(dst));
    LOG_DEBUG("[PTP] TX Delay_Resp seq=%u rx=%" PRIu64 "ns", seq, rx_ns);
}

/* Answer a received Pdelay_Req (gPTP peer-delay probe) with the two-step
 * Pdelay_Resp + Pdelay_Resp_Follow_Up pair, mirroring owntone's libairptp.
 * 802.1AS receivers can mark a neighbour that leaves the probe unanswered
 * not-asCapable and then distrust its timeline, so the reply goes out in any
 * role (peer-delay measures the link, not the timeline). Both messages echo
 * the requester's sequenceId and port identity and are sent unicast to the
 * requester only (same reasoning as ptp_send_delay_resp). */
static void ptp_send_pdelay_resp(struct ap2_ptp_ctx *ctx, const uint8_t *req, uint64_t rx_ns,
                                 const struct sockaddr_in *requester)
{
    uint16_t seq = (req[30] << 8) | req[31];
    uint16_t len = PTP_HDR_LEN + 10 + 10;
    struct sockaddr_in dst = *requester;

    /* Pdelay_Resp (event port): requestReceiptTimestamp = our rx time. */
    uint8_t b[PTP_HDR_LEN + 10 + 10];
    ptp_write_hdr(b, PTP_MSG_PDELAY_RESP, len,
                  PTP_FLAG_UNICAST | PTP_FLAG_PTP_TIMESCALE | PTP_FLAG_TWO_STEP,
                  ctx->clock_id, seq, 0x00, PTP_LOG_SYNC_INTERVAL);
    ptp_write_ts(b + PTP_HDR_LEN, rx_ns);              /* requestReceiptTimestamp */
    memcpy(b + PTP_HDR_LEN + 10, req + 20, 10);        /* requestingPortIdentity */
    dst.sin_port = htons(PTP_EVENT_PORT);
    sendto(ctx->event_sock, b, len, 0, (struct sockaddr *)&dst, sizeof(dst));

    /* Pdelay_Resp_Follow_Up (general port): responseOriginTimestamp = the
     * Resp's software egress time, read from the same local clock as rx_ns
     * so the requester's turnaround term (t3 - t2) is coherent. */
    uint8_t f[PTP_HDR_LEN + 10 + 10];
    ptp_write_hdr(f, PTP_MSG_PDELAY_RESP_FUP, len,
                  PTP_FLAG_UNICAST | PTP_FLAG_PTP_TIMESCALE,
                  ctx->clock_id, seq, 0x00, PTP_LOG_SYNC_INTERVAL);
    ptp_write_ts(f + PTP_HDR_LEN, ap2_ptp_now_ns(ctx)); /* responseOriginTimestamp */
    memcpy(f + PTP_HDR_LEN + 10, req + 20, 10);
    dst.sin_port = htons(PTP_GENERAL_PORT);
    sendto(ctx->general_sock, f, len, 0, (struct sockaddr *)&dst, sizeof(dst));
    LOG_DEBUG("[PTP] TX Pdelay_Resp+Follow_Up seq=%u rx=%" PRIu64 "ns", seq, rx_ns);
}

/*
 * Handle a Signaling message: grant REQUEST_UNICAST_TRANSMISSION TLVs.
 *
 * Apple receivers negotiate unicast PTP — they ask the sender's clock for
 * unicast Announce/Sync/Delay_Resp instead of relying on multicast. We reply
 * with one GRANT TLV per request (echoing message type, rate and duration,
 * renewal invited) and serve the peer through the unicast mirror.
 */
static void ptp_handle_signaling(struct ap2_ptp_ctx *ctx, const uint8_t *buf, int n,
                                 const struct sockaddr_in *src, const char *srcip)
{
    /* header (34) + targetPortIdentity (10), then TLVs */
    int off = PTP_HDR_LEN + 10;
    if (n < off + 4) return;

    uint8_t reply[PTP_HDR_LEN + 10 + 8 * 12];
    uint8_t *tlv_out = reply + PTP_HDR_LEN + 10;
    int granted = 0;
    char kinds[64] = "";

    while (off + 4 <= n && granted < 8) {
        uint16_t tlv_type = (buf[off] << 8) | buf[off + 1];
        uint16_t tlv_len = (buf[off + 2] << 8) | buf[off + 3];
        const uint8_t *val = buf + off + 4;
        if (off + 4 + tlv_len > n) break;

        if (tlv_type == PTP_TLV_REQUEST_UNICAST && tlv_len >= 6) {
            uint8_t req_msg_type = val[0] >> 4;
            int8_t log_period = (int8_t)val[1];
            uint32_t duration = ((uint32_t)val[2] << 24) | ((uint32_t)val[3] << 16) |
                                ((uint32_t)val[4] << 8) | val[5];
            if (duration == 0) duration = 300;

            tlv_out[0] = (PTP_TLV_GRANT_UNICAST >> 8) & 0xFF;
            tlv_out[1] = PTP_TLV_GRANT_UNICAST & 0xFF;
            tlv_out[2] = 0; tlv_out[3] = 8;
            tlv_out[4] = (uint8_t)(req_msg_type << 4);
            tlv_out[5] = (uint8_t)log_period;
            tlv_out[6] = (duration >> 24) & 0xFF; tlv_out[7] = (duration >> 16) & 0xFF;
            tlv_out[8] = (duration >> 8) & 0xFF;  tlv_out[9] = duration & 0xFF;
            tlv_out[10] = 0;
            tlv_out[11] = 1;                       /* renewal invited */
            tlv_out += 12;
            granted++;

            size_t kl = strlen(kinds);
            snprintf(kinds + kl, sizeof(kinds) - kl, "%s0x%x", kl ? "," : "", req_msg_type);
        }
        off += 4 + tlv_len;
    }
    if (!granted) return;

    uint16_t seq = (buf[30] << 8) | buf[31];
    uint16_t len = (uint16_t)(PTP_HDR_LEN + 10 + granted * 12);
    ptp_write_hdr(reply, PTP_MSG_SIGNALING, len, PTP_FLAG_UNICAST, ctx->clock_id,
                  seq, 0x05, 0x7F);
    memcpy(reply + PTP_HDR_LEN, buf + 20, 10);     /* target = requester's port identity */

    struct sockaddr_in dst = *src;
    dst.sin_port = htons(PTP_GENERAL_PORT);
    sendto(ctx->general_sock, reply, len, 0, (struct sockaddr *)&dst, sizeof(dst));

    pthread_mutex_lock(&ctx->lock);
    bool first = !ctx->unicast_granted;
    ctx->unicast_granted = true;
    pthread_mutex_unlock(&ctx->lock);
    if (first) {
        LOG_INFO("[PTP] Granted unicast transmission to %s (msgTypes %s) — serving "
                 "Announce/Sync unicast", srcip, kinds);
    } else {
        LOG_DEBUG("[PTP] Renewed unicast grant for %s (msgTypes %s)", srcip, kinds);
    }
}

static int ptp_open_socket(struct ap2_ptp_ctx *ctx, uint16_t port)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;

    /* SO_REUSEADDR is the usual requirement for binding a multicast port; we do
     * NOT set SO_REUSEPORT, so a second cliairplay that also tries PTP fails to
     * bind here and falls back to NTP rather than silently co-binding as a
     * competing grandmaster (only one process owns 319/320 for now). */
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    /* Bind INADDR_ANY:port. Binding a specific unicast address would stop the
     * kernel from delivering datagrams sent to the multicast group on BSD and
     * Linux; the interface is selected by the group join. */
    struct sockaddr_in a = {
        .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = INADDR_ANY,
    };
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(s);
        return -1;
    }

    struct ip_mreq mreq;
    mreq.imr_multiaddr = ctx->mcast_addr;
    mreq.imr_interface = ctx->bind_addr;     /* INADDR_ANY -> kernel default */
    if (setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0)
        LOG_WARN("[PTP] IP_ADD_MEMBERSHIP failed on %u: %s", port, strerror(errno));
    return s;
}

/* ---- BMCA + slave (peer-driven timeline) ---- */

/* Decode a big-endian 64-bit value (clock identity / port identity). */
static uint64_t ptp_read_u64(const uint8_t *b)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | b[i];
    return v;
}

/* Decode a 10-byte PTP timestamp (48-bit seconds BE + 32-bit nanoseconds BE). */
static uint64_t ptp_read_ts(const uint8_t *b)
{
    uint64_t sec = ((uint64_t)b[0] << 40) | ((uint64_t)b[1] << 32) |
                   ((uint64_t)b[2] << 24) | ((uint64_t)b[3] << 16) |
                   ((uint64_t)b[4] << 8)  |  (uint64_t)b[5];
    uint32_t nsec = ((uint32_t)b[6] << 24) | ((uint32_t)b[7] << 16) |
                    ((uint32_t)b[8] << 8)  |  (uint32_t)b[9];
    return sec * 1000000000ULL + (uint64_t)nsec;
}

/* Decode the header correctionField (bytes 8..15): a signed value in units of
 * 2^-16 ns. Return whole nanoseconds (sub-ns residue dropped). */
static int64_t ptp_read_correction_ns(const uint8_t *hdr)
{
    uint64_t raw = ptp_read_u64(hdr + 8);
    return (int64_t)raw / 65536;   /* /2^16, symmetric truncation, keeps sign */
}

/* Parse an Announce body into a best-master dataset. */
static bool ptp_parse_announce(const uint8_t *buf, int n, struct ptp_dataset *ds)
{
    if (n < PTP_HDR_LEN + 30) return false;
    const uint8_t *body = buf + PTP_HDR_LEN;
    ds->priority1 = body[13];
    ds->clock_class = body[14];
    ds->clock_accuracy = body[15];
    ds->offset_scaled_log_variance = ((uint16_t)body[16] << 8) | body[17];
    ds->priority2 = body[18];
    ds->grandmaster_identity = ptp_read_u64(body + 19);
    ds->steps_removed = ((uint16_t)body[27] << 8) | body[28];
    ds->source_port_identity = ptp_read_u64(buf + 20);
    return true;
}

/* Our own advertised dataset (mirrors what ptp_send_announce emits). */
static void ptp_own_dataset(const struct ap2_ptp_ctx *ctx, struct ptp_dataset *ds)
{
    ds->priority1 = PTP_PRIORITY1;
    ds->clock_class = PTP_CLOCK_CLASS;
    ds->clock_accuracy = PTP_CLOCK_ACCURACY;
    ds->offset_scaled_log_variance = PTP_LOG_VARIANCE;
    ds->priority2 = PTP_PRIORITY2;
    ds->grandmaster_identity = ctx->clock_id;
    ds->steps_removed = 0;
    ds->source_port_identity = ctx->clock_id;
}

/*
 * IEEE 1588-2008 dataset comparison (§9.3.2.5). Returns <0 if A is the better
 * master, >0 if B is the better master, 0 if equivalent. When the two name
 * different grandmasters (our case: our clock vs a receiver's) the
 * priority/quality vector decides, identity breaking a final tie. The
 * same-grandmaster branch is a reduced topology tiebreak (fewer stepsRemoved,
 * then lower announcing identity) — sufficient for a two-node sender/receiver
 * group and never reached while our and the peer's identities differ.
 */
static int ptp_dataset_compare(const struct ptp_dataset *a, const struct ptp_dataset *b)
{
    if (a->grandmaster_identity != b->grandmaster_identity) {
        if (a->priority1 != b->priority1)
            return a->priority1 < b->priority1 ? -1 : 1;
        if (a->clock_class != b->clock_class)
            return a->clock_class < b->clock_class ? -1 : 1;
        if (a->clock_accuracy != b->clock_accuracy)
            return a->clock_accuracy < b->clock_accuracy ? -1 : 1;
        if (a->offset_scaled_log_variance != b->offset_scaled_log_variance)
            return a->offset_scaled_log_variance < b->offset_scaled_log_variance ? -1 : 1;
        if (a->priority2 != b->priority2)
            return a->priority2 < b->priority2 ? -1 : 1;
        return a->grandmaster_identity < b->grandmaster_identity ? -1 : 1;
    }
    if (a->steps_removed != b->steps_removed)
        return a->steps_removed < b->steps_removed ? -1 : 1;
    if (a->source_port_identity != b->source_port_identity)
        return a->source_port_identity < b->source_port_identity ? -1 : 1;
    return 0;
}

/* ---- followed receivers ---- */

/* Lock held. Return the follow slot for `addr`, creating one when the address
 * is a registered followed receiver and `create` is set; NULL when not followed. */
static struct ptp_follow *ptp_follow_slot(struct ap2_ptp_ctx *ctx, struct in_addr addr,
                                          bool create)
{
    if (addr.s_addr == 0) return NULL;
    struct ptp_follow *free_slot = NULL;
    for (int i = 0; i < PTP_MAX_FOLLOW; i++) {
        if (ctx->follow[i].addr.s_addr == addr.s_addr) return &ctx->follow[i];
        if (ctx->follow[i].addr.s_addr == 0 && !free_slot) free_slot = &ctx->follow[i];
    }
    if (!create) return NULL;
    bool configured = false;
    for (int i = 0; !configured && i < ctx->nfollow_cfg; i++)
        configured = ctx->follow_cfg[i].s_addr == addr.s_addr;
    if (!configured || !free_slot) return NULL;
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->addr = addr;
    return free_slot;
}

/* Announce from a followed receiver: record its grandmaster identity and
 * keep BMCA out of it (we stay grandmaster for everyone else). Returns true
 * when the sender is followed. */
static bool ptp_follow_announce(struct ap2_ptp_ctx *ctx, const uint8_t *buf, int n,
                                uint64_t rx_ns, struct in_addr src, const char *srcip)
{
    struct ptp_dataset peer;
    pthread_mutex_lock(&ctx->lock);
    struct ptp_follow *f = ptp_follow_slot(ctx, src, true);
    if (!f) { pthread_mutex_unlock(&ctx->lock); return false; }
    bool first = !f->have_clock;
    if (ptp_parse_announce(buf, n, &peer)) {
        if (f->have_clock && f->clock_id != peer.grandmaster_identity) {
            f->offset.valid = false;      /* new timeline: re-acquire */
            f->pending_sync_valid = false;
        }
        f->clock_id = peer.grandmaster_identity;
        f->have_clock = true;
        f->last_ns = rx_ns;
    }
    uint64_t cid = f->clock_id;
    pthread_mutex_unlock(&ctx->lock);
    if (first)
        LOG_INFO("[PTP] Following receiver %s clock gm=%016" PRIx64 " (its Announce)",
                 srcip, cid);
    return true;
}

/* Lock held. Fold one Sync into a followed clock: origin_ns is the clock's time in
 * it, corr_ns its correction, rx_ns our time when it arrived, own_clock whether the
 * peer is its own grandmaster. Returns true when this gave the clock its first offset. */
static bool ptp_follow_sample(struct ptp_follow *f, uint16_t seq, uint64_t origin_ns,
                              int64_t corr_ns, uint64_t rx_ns, bool own_clock)
{
    bool same_time = origin_ns == f->sync_origin_ns;
    if (same_time && seq == f->sync_seq) return false;   /* a duplicate */
    f->sync_origin_ns = origin_ns;
    f->sync_seq = seq;

    /* A paused iPhone stops its clock, not its Syncs. The filter would take the
     * time lost that way for late Syncs, so it starts over when the clock runs
     * again. A peer that relays another grandmaster may repeat a time. */
    bool had = f->offset.valid;
    bool was_stopped = f->stopped;
    f->stopped = same_time && own_clock;
    if (f->stopped || was_stopped) f->offset.valid = false;
    ap2_ptp_offset_fold(&f->offset, (int64_t)origin_ns + corr_ns - (int64_t)rx_ns, rx_ns);

    /* Not renewed on a new grandmaster, as in nqptp: shairport-sync plays
     * nothing for the first 400 ms of a clock. */
    if (!f->lock_ns) f->lock_ns = rx_ns;
    return !had;
}

/* Sync / Follow_Up from a followed receiver: its clock is the master for the
 * stream serving it, so track the local->peer offset from its two-step (or
 * one-step) Sync exactly as the slave path does. Returns true when handled. */
static bool ptp_follow_sync(struct ap2_ptp_ctx *ctx, const uint8_t *buf, int n,
                            uint64_t rx_ns, struct in_addr src, bool follow_up)
{
    if (n < PTP_HDR_LEN + 10) return false;
    uint16_t flags = ((uint16_t)buf[6] << 8) | buf[7];
    uint16_t seq = ((uint16_t)buf[30] << 8) | buf[31];
    int64_t corr = ptp_read_correction_ns(buf);
    uint64_t t1 = ptp_read_ts(buf + PTP_HDR_LEN);

    pthread_mutex_lock(&ctx->lock);
    struct ptp_follow *f = ptp_follow_slot(ctx, src, false);
    if (!f) { pthread_mutex_unlock(&ctx->lock); return false; }
    bool locked_now = false;
    uint64_t src_clock = 0;
    for (int i = 0; i < 8; i++) src_clock = (src_clock << 8) | buf[20 + i];
    bool own_clock = src_clock == f->clock_id;
    f->last_ns = rx_ns;
    if (!follow_up) {
        if (flags & PTP_FLAG_TWO_STEP) {
            f->pending_sync_valid = true;
            f->pending_sync_seq = seq;
            f->pending_sync_rx_ns = rx_ns;
            f->pending_sync_corr_ns = corr;
        } else {
            locked_now = ptp_follow_sample(f, seq, t1, corr, rx_ns, own_clock);
        }
    } else if (f->pending_sync_valid && f->pending_sync_seq == seq) {
        f->pending_sync_valid = false;
        locked_now = ptp_follow_sample(f, seq, t1, f->pending_sync_corr_ns + corr,
                                       f->pending_sync_rx_ns, own_clock);
    }
    int64_t off = f->offset.ns;
    uint64_t cid = f->clock_id;
    pthread_mutex_unlock(&ctx->lock);
    if (locked_now)
        LOG_INFO("[PTP] Followed clock gm=%016" PRIx64 " locked: local->peer offset=%" PRId64
                 "ns", cid, off);
    return true;
}

/* Lock held. Followed clock for `addr` (a stream's own receiver, or an NQPTP
 * client's sender), if locked. */
static bool ptp_follow_lookup(struct ap2_ptp_ctx *ctx, struct in_addr addr,
                              uint64_t *clock_id, int64_t *offset_ns, uint64_t *lock_ns)
{
    for (int i = 0; i < PTP_MAX_FOLLOW; i++) {
        struct ptp_follow *f = &ctx->follow[i];
        if (f->addr.s_addr != addr.s_addr || !f->have_clock || !f->offset.valid) continue;
        if (clock_id) *clock_id = f->clock_id;
        if (offset_ns) *offset_ns = f->offset.ns;
        if (lock_ns) *lock_ns = f->lock_ns;
        return true;
    }
    return false;
}

bool ap2_ptp_follow_clock(struct ap2_ptp_ctx *ctx, struct in_addr addr, uint64_t *clock_id,
                          int64_t *offset_ns, uint64_t *lock_ns)
{
    if (!ctx) return false;
    pthread_mutex_lock(&ctx->lock);
    struct ptp_follow *f = ptp_follow_slot(ctx, addr, false);
    if (f && (!ptp_follow_lookup(ctx, addr, clock_id, offset_ns, lock_ns) || f->stopped))
        *clock_id = 0;
    pthread_mutex_unlock(&ctx->lock);
    return f != NULL;
}

/* Lock held. Is `addr` a followed receiver? */
static bool ptp_follow_is_configured(struct ap2_ptp_ctx *ctx, struct in_addr addr)
{
    for (int i = 0; i < ctx->nfollow_cfg; i++)
        if (ctx->follow_cfg[i].s_addr == addr.s_addr) return true;
    return false;
}

bool ap2_ptp_follow_receiver(struct ap2_ptp_ctx *ctx, const char *ip)
{
    struct in_addr addr;
    if (!ctx || !ip || inet_pton(AF_INET, ip, &addr) != 1) return false;
    /* The daemon owns the engine: update our registration there, without
     * waiting for the ack so a caller on the audio path never blocks. */
    if (ctx->shm_active) return ptp_shared_send_register(ip, true, 0, NULL, 0);
    pthread_mutex_lock(&ctx->lock);
    bool ok = ptp_follow_is_configured(ctx, addr);
    if (!ok && ctx->nfollow_cfg < PTP_MAX_FOLLOW) {
        ctx->follow_cfg[ctx->nfollow_cfg++] = addr;
        ok = true;
    }
    pthread_mutex_unlock(&ctx->lock);
    if (ok) {
        LOG_INFO("[PTP] Will follow the clock of receiver %s", ip);
    } else {
        LOG_WARN("[PTP] Cannot follow %s: %d followed receivers already", ip, PTP_MAX_FOLLOW);
    }
    return ok;
}

void ap2_ptp_unfollow_receiver(struct ap2_ptp_ctx *ctx, const char *ip)
{
    struct in_addr addr;
    if (!ctx || !ip || inet_pton(AF_INET, ip, &addr) != 1) return;
    pthread_mutex_lock(&ctx->lock);
    for (int i = 0; i < ctx->nfollow_cfg; i++) {
        if (ctx->follow_cfg[i].s_addr != addr.s_addr) continue;
        ctx->follow_cfg[i] = ctx->follow_cfg[--ctx->nfollow_cfg];
        break;
    }
    for (int i = 0; i < PTP_MAX_FOLLOW; i++)
        if (ctx->follow[i].addr.s_addr == addr.s_addr)
            memset(&ctx->follow[i], 0, sizeof(ctx->follow[i]));
    pthread_mutex_unlock(&ctx->lock);
}

/* Run BMCA against a freshly received peer Announce and (re)assign our role. */
static void ptp_handle_announce(struct ap2_ptp_ctx *ctx, const uint8_t *buf, int n,
                                uint64_t rx_ns, const char *srcip)
{
    struct ptp_dataset peer;
    if (!ptp_parse_announce(buf, n, &peer)) return;

    struct ptp_dataset own;
    pthread_mutex_lock(&ctx->lock);
    ptp_own_dataset(ctx, &own);
    bool first_peer = !ctx->have_peer;
    ctx->best_peer = peer;
    ctx->have_peer = true;
    ctx->last_peer_announce_ns = rx_ns;
    bool was_gm = ctx->is_grandmaster;
    /* We keep the timeline unless the peer is strictly better (cmp > 0). */
    bool now_gm = ptp_dataset_compare(&own, &peer) <= 0;
    if (ctx->hold_master && !now_gm) {
        /* Sender stays the timing authority: note the competing GM once, keep
         * announcing our own timeline. */
        if (!ctx->hold_notice_logged) {
            ctx->hold_notice_logged = true;
            pthread_mutex_unlock(&ctx->lock);
            LOG_INFO("[PTP] Peer %s announces a better dataset (gm=%016" PRIx64
                     "); holding grandmaster — the sender owns the session timeline",
                     srcip, peer.grandmaster_identity);
            pthread_mutex_lock(&ctx->lock);
        }
        now_gm = true;
    }
    ctx->is_grandmaster = now_gm;
    ctx->master_clock_id = now_gm ? ctx->clock_id : peer.grandmaster_identity;
    if (!now_gm && was_gm) {
        /* Just started slaving: drop any stale lock so the offset re-acquires
         * against the new master rather than smoothing from zero. */
        ctx->master_offset.valid = false;
        ctx->pending_sync_valid = false;
    }
    pthread_mutex_unlock(&ctx->lock);

    if (first_peer) {
        LOG_INFO("[PTP] Peer %s clock dataset: gm=%016" PRIx64 " prio1=%u class=%u "
                 "accuracy=0x%02x variance=0x%04x prio2=%u steps=%u (ours: prio1=%u)",
                 srcip, peer.grandmaster_identity, peer.priority1, peer.clock_class,
                 peer.clock_accuracy, peer.offset_scaled_log_variance, peer.priority2,
                 peer.steps_removed, own.priority1);
    }
    if (was_gm != now_gm) {
        LOG_INFO("[PTP] BMCA role -> %s (peer %s gm=%016" PRIx64 " prio1=%u/class=%u; "
                 "ours prio1=%u/class=%u)", now_gm ? "GRANDMASTER" : "SLAVE", srcip,
                 peer.grandmaster_identity, peer.priority1, peer.clock_class,
                 own.priority1, own.clock_class);
    } else {
        LOG_DEBUG("[PTP] RX Announce from %s gm=%016" PRIx64 " prio1=%u (role unchanged: %s)",
                  srcip, peer.grandmaster_identity, peer.priority1,
                  now_gm ? "GM" : "slave");
    }
}

/*
 * Slave path, Sync. Two-step: stash reception time (t2) + correctionField keyed
 * by sequenceId to pair with the Follow_Up. One-step: originTimestamp is in the
 * Sync itself, so compute the offset immediately.
 */
static void ptp_handle_sync(struct ap2_ptp_ctx *ctx, const uint8_t *buf, int n, uint64_t rx_ns)
{
    uint16_t flags = ((uint16_t)buf[6] << 8) | buf[7];
    uint16_t seq = ((uint16_t)buf[30] << 8) | buf[31];
    int64_t corr_ns = ptp_read_correction_ns(buf);

    if (flags & PTP_FLAG_TWO_STEP) {
        pthread_mutex_lock(&ctx->lock);
        ctx->pending_sync_valid = true;
        ctx->pending_sync_seq = seq;
        ctx->pending_sync_rx_ns = rx_ns;
        ctx->pending_sync_corr_ns = corr_ns;
        pthread_mutex_unlock(&ctx->lock);
        return;
    }
    if (n < PTP_HDR_LEN + 10) return;
    uint64_t t1 = ptp_read_ts(buf + PTP_HDR_LEN);
    pthread_mutex_lock(&ctx->lock);
    ap2_ptp_offset_fold(&ctx->master_offset, (int64_t)t1 + corr_ns - (int64_t)rx_ns, rx_ns);
    pthread_mutex_unlock(&ctx->lock);
    LOG_DEBUG("[PTP] slave offset (one-step) seq=%u t1=%" PRIu64 " t2=%" PRIu64,
              seq, t1, rx_ns);
}

/*
 * Slave path, Follow_Up. Pair with the stashed two-step Sync and compute
 * local->master offset = (preciseOriginTimestamp + corr_sync + corr_fup) - t2,
 * where t2 is the Sync reception time. This is nqptp's minimal one-way math:
 * propagation delay is ignored (sub-ms and equal across receivers).
 */
static void ptp_handle_follow_up(struct ap2_ptp_ctx *ctx, const uint8_t *buf, int n)
{
    if (n < PTP_HDR_LEN + 10) return;
    uint16_t seq = ((uint16_t)buf[30] << 8) | buf[31];
    uint64_t t1 = ptp_read_ts(buf + PTP_HDR_LEN);
    int64_t corr_fup = ptp_read_correction_ns(buf);

    pthread_mutex_lock(&ctx->lock);
    bool matched = ctx->pending_sync_valid && ctx->pending_sync_seq == seq;
    uint64_t t2 = ctx->pending_sync_rx_ns;
    int64_t corr_sync = ctx->pending_sync_corr_ns;
    if (matched) ctx->pending_sync_valid = false;
    pthread_mutex_unlock(&ctx->lock);
    if (!matched) return;

    int64_t offset = (int64_t)t1 + corr_sync + corr_fup - (int64_t)t2;
    pthread_mutex_lock(&ctx->lock);
    ap2_ptp_offset_fold(&ctx->master_offset, offset, t2);
    pthread_mutex_unlock(&ctx->lock);
    LOG_DEBUG("[PTP] slave offset seq=%u t1=%" PRIu64 " t2=%" PRIu64 " corr=%" PRId64
              " -> off=%" PRId64 "ns", seq, t1, t2, corr_sync + corr_fup, offset);
}

/* Record one Delay_Req/Pdelay_Req probe from `addr` into its exchange-streak
 * slot: extends the streak if the gap since the last probe is within
 * PTP_EXCHANGE_GAP_NS, otherwise starts a fresh one. Tracked in any BMCA role,
 * independent of whether we currently answer as grandmaster. */
static void ptp_track_exchange(struct ap2_ptp_ctx *ctx, struct in_addr addr, uint64_t rx)
{
    pthread_mutex_lock(&ctx->lock);

    int slot = -1, free_slot = -1, oldest = -1;
    for (int i = 0; i < PTP_EXCHANGE_SLOTS; i++) {
        if (ctx->exchange[i].addr.s_addr == addr.s_addr) { slot = i; break; }
        if (ctx->exchange[i].addr.s_addr == 0 && free_slot < 0) free_slot = i;
        if (oldest < 0 || ctx->exchange[i].last_ns < ctx->exchange[oldest].last_ns) oldest = i;
    }

    bool fresh_slot = (slot < 0);
    if (fresh_slot) {
        slot = (free_slot >= 0) ? free_slot : oldest;
        ctx->exchange[slot].addr = addr;
    }

    /* The unsigned delta wraps huge if the host clock ever steps backwards
     * past last_ns, deliberately landing in the reset branch: receivers
     * slave to this clock, so any timebase step makes their servos
     * re-converge and the streak must restart from it. */
    if (fresh_slot || (rx - ctx->exchange[slot].last_ns) > PTP_EXCHANGE_GAP_NS) {
        ctx->exchange[slot].first_ns = rx;
        ctx->exchange[slot].third_ns = 0;
        ctx->exchange[slot].count = 1;
        ctx->exchange[slot].own_gm_ns = 0;
        ctx->exchange[slot].own_gm_noted = false;
    } else if (ctx->exchange[slot].count < UINT32_MAX) {
        ctx->exchange[slot].count++;
        if (ctx->exchange[slot].count == 3) ctx->exchange[slot].third_ns = rx;
    }
    ctx->exchange[slot].last_ns = rx;

    pthread_mutex_unlock(&ctx->lock);
}

/* Note a served receiver that probes our clock but keeps announcing a
 * grandmaster of its own (see PTP_OWN_GM_SPAN_NS): it plays on its own clock
 * or stays silent. Logged once per probe streak; nothing acts on it. */
static void ptp_note_own_grandmaster(struct ap2_ptp_ctx *ctx, const uint8_t *buf, int n,
                                     uint64_t rx_ns, struct in_addr src, const char *srcip)
{
    struct ptp_dataset peer;
    if (!ptp_parse_announce(buf, n, &peer)) return;
    uint64_t streak_ns = 0;
    pthread_mutex_lock(&ctx->lock);
    bool own = peer.grandmaster_identity != ctx->clock_id;
    for (int i = 0; own && i < PTP_EXCHANGE_SLOTS; i++) {
        if (ctx->exchange[i].addr.s_addr != src.s_addr) continue;
        /* Only within a live streak: an Announce outside one says nothing
         * about a receiver that is measuring our clock. */
        if (!ctx->exchange[i].count || ctx->exchange[i].own_gm_noted ||
            rx_ns - ctx->exchange[i].last_ns > PTP_EXCHANGE_GAP_NS)
            break;
        if (!ctx->exchange[i].own_gm_ns) {
            ctx->exchange[i].own_gm_ns = rx_ns;
        } else if (rx_ns - ctx->exchange[i].own_gm_ns >= PTP_OWN_GM_SPAN_NS) {
            ctx->exchange[i].own_gm_noted = true;
            streak_ns = rx_ns - ctx->exchange[i].first_ns;
        }
        break;
    }
    pthread_mutex_unlock(&ctx->lock);
    if (streak_ns)
        LOG_INFO("[PTP] Receiver %s probes our clock (streak %" PRIu64 " ms) but keeps "
                 "announcing its own grandmaster gm=%016" PRIx64 ": it has not taken "
                 "our clock", srcip, streak_ns / 1000000ULL, peer.grandmaster_identity);
}

static void *ptp_thread_func(void *arg)
{
    struct ap2_ptp_ctx *ctx = (struct ap2_ptp_ctx *)arg;
    uint64_t last_announce = 0, last_sync = 0, reannounce_at = 0;

    while (ctx->ptp_running) {
        uint64_t now = ap2_ptp_now_ns(ctx);

        /* Read our current role once per iteration and revert to grandmaster if
         * the elected peer has gone silent (dropped off the network). */
        bool reclaimed = false;
        pthread_mutex_lock(&ctx->lock);
        if (!ctx->is_grandmaster && ctx->have_peer &&
            now - ctx->last_peer_announce_ns > PTP_PEER_SILENCE_NS) {
            ctx->is_grandmaster = true;
            ctx->master_clock_id = ctx->clock_id;
            ctx->have_peer = false;
            ctx->master_offset.valid = false;
            ctx->pending_sync_valid = false;
            reclaimed = true;
        }
        bool gm = ctx->is_grandmaster;
        bool peer_kick = ctx->peer_kick;
        ctx->peer_kick = false;
        /* Drop a followed clock that stopped syncing (session gone): streams
         * to it fall back to our own timeline instead of a stale offset. */
        for (int i = 0; i < PTP_MAX_FOLLOW; i++) {
            struct ptp_follow *f = &ctx->follow[i];
            if (f->addr.s_addr && f->have_clock && now - f->last_ns > PTP_FOLLOW_STALE_NS) {
                LOG_INFO("[PTP] Followed clock of %s silent > %llu ms; dropping it",
                         inet_ntoa(f->addr),
                         (unsigned long long)(PTP_FOLLOW_STALE_NS / 1000000ULL));
                memset(f, 0, sizeof(*f));
            }
        }
        pthread_mutex_unlock(&ctx->lock);
        if (reclaimed)
            LOG_INFO("[PTP] peer silent > %llu ms; reclaiming GRANDMASTER",
                     (unsigned long long)(PTP_PEER_SILENCE_NS / 1000000ULL));

        /* Emit Announce/Sync/Follow_Up only while we hold the timeline. A slaved
         * clock stays quiet so it does not compete with the elected master.
         * A peer kick bypasses the intervals once so a freshly registered
         * receiver measures the clock immediately instead of waiting out the
         * announce/sync cadence, and is followed by one extra Announce
         * (PTP_KICK_REANNOUNCE_NS); a kick before that re-arms it. */
        if (gm) {
            if (peer_kick || now - last_announce >= PTP_ANNOUNCE_INTERVAL_NS) {
                ptp_send_announce(ctx);
                ptp_send_signaling(ctx);      /* iOS pairs these at 1/s */
                last_announce = now;
                if (peer_kick) reannounce_at = now + PTP_KICK_REANNOUNCE_NS;
            } else if (reannounce_at && now >= reannounce_at) {
                ptp_send_announce(ctx);
                ptp_send_signaling(ctx);
                reannounce_at = 0;
            }
            if (peer_kick || now - last_sync >= PTP_SYNC_INTERVAL_NS) {
                ptp_send_sync(ctx);
                last_sync = now;
            }
        }

        struct pollfd pfds[2] = {
            {.fd = ctx->event_sock, .events = POLLIN},
            {.fd = ctx->general_sock, .events = POLLIN},
        };
        int pr = poll(pfds, 2, 20);
        if (pr <= 0) continue;

        for (int i = 0; i < 2; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            uint8_t buf[256];
            struct sockaddr_in src;
            socklen_t sl = sizeof(src);
            int n = recvfrom(pfds[i].fd, buf, sizeof(buf), 0, (struct sockaddr *)&src, &sl);
            uint64_t rx = ap2_ptp_now_ns(ctx);
            if (n < PTP_HDR_LEN) continue;

            int msg_type = buf[0] & 0x0F;
            char srcip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &src.sin_addr, srcip, sizeof(srcip));

            /* Drop our own messages (multicast loopback / unicast mirror). */
            uint64_t src_clock = 0;
            for (int k = 0; k < 8; k++) src_clock = (src_clock << 8) | buf[20 + k];
            if (src_clock == ctx->clock_id) continue;

            switch (msg_type) {
            case PTP_MSG_DELAY_REQ:
                ptp_track_exchange(ctx, src.sin_addr, rx);
                /* Only the grandmaster answers Delay_Req. */
                if (gm && n >= PTP_HDR_LEN + 10) {
                    LOG_DEBUG("[PTP] RX Delay_Req from %s", srcip);
                    ptp_send_delay_resp(ctx, buf, rx, &src);
                }
                break;
            case PTP_MSG_PDELAY_REQ:
                ptp_track_exchange(ctx, src.sin_addr, rx);
                /* Peer-delay is answered in ANY role (grandmaster, slave or
                 * holding): it is a link-local measurement, not master-scoped,
                 * and an ignored probe can cost us asCapable status. */
                LOG_DEBUG("[PTP] RX Pdelay_Req from %s", srcip);
                ptp_send_pdelay_resp(ctx, buf, rx, &src);
                break;
            case PTP_MSG_ANNOUNCE:
                if (!ptp_follow_announce(ctx, buf, n, rx, src.sin_addr, srcip)) {
                    ptp_handle_announce(ctx, buf, n, rx, srcip);
                    ptp_note_own_grandmaster(ctx, buf, n, rx, src.sin_addr, srcip);
                }
                break;
            case PTP_MSG_SYNC:
                /* A followed receiver's Sync is its clock probe (counts toward
                 * its readiness streak); any other peer's Sync only matters
                 * when we are slaving to it. */
                if (ptp_follow_sync(ctx, buf, n, rx, src.sin_addr, false))
                    ptp_track_exchange(ctx, src.sin_addr, rx);
                else if (!gm)
                    ptp_handle_sync(ctx, buf, n, rx);
                break;
            case PTP_MSG_FOLLOW_UP:
                if (!ptp_follow_sync(ctx, buf, n, rx, src.sin_addr, true) && !gm)
                    ptp_handle_follow_up(ctx, buf, n);
                break;
            case PTP_MSG_SIGNALING:
                ptp_handle_signaling(ctx, buf, n, &src, srcip);
                break;
            default:
                LOG_DEBUG("[PTP] RX msgType=0x%x from %s", msg_type, srcip);
                break;
            }
        }
    }
    return NULL;
}

/* ---- Public API ---- */

struct ap2_ptp_ctx *ap2_ptp_create(void)
{
    struct ap2_ptp_ctx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->timing_sock = -1;
    ctx->event_sock = -1;
    ctx->general_sock = -1;
    pthread_mutex_init(&ctx->lock, NULL);
    /* Default to grandmaster and hold it: the sender owns the session timeline
     * (see the hold_master field note), and the getters return a sane timeline
     * before the engine ever runs. */
    ctx->is_grandmaster = true;
    ctx->hold_master = true;
    return ctx;
}

void ap2_ptp_destroy(struct ap2_ptp_ctx *ctx)
{
    if (!ctx) return;
    ap2_ptp_stop(ctx);
    if (ctx->shm_active) {
        if (ctx->shared_ip) ap2_ptp_shared_unregister(ctx, ctx->shared_ip);
        ap2_ptp_shm_reader_close(&ctx->shm_reader);
        ctx->shm_active = false;
    }
    free(ctx->shared_ip);
    for (int i = 0; i < ctx->npeers; i++) free(ctx->peers[i]);
    free(ctx->device_ip);
    pthread_mutex_destroy(&ctx->lock);
    free(ctx);
}

bool ap2_ptp_start(struct ap2_ptp_ctx *ctx, const char *device_ip)
{
    if (!ctx) return false;
    if (device_ip) ctx->device_ip = strdup(device_ip);

    /* Open UDP socket for NTP timing responses */
    ctx->timing_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (ctx->timing_sock < 0) {
        LOG_ERROR("[PTP] Cannot create timing socket");
        return false;
    }

    struct sockaddr_in bind_addr = {
        .sin_family = AF_INET,
        .sin_port = 0,  /* OS assigns port */
        .sin_addr.s_addr = INADDR_ANY,
    };
    if (bind(ctx->timing_sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        LOG_ERROR("[PTP] Cannot bind timing socket");
        close(ctx->timing_sock);
        ctx->timing_sock = -1;
        return false;
    }

    ctx->running = true;
    pthread_create(&ctx->timing_thread, NULL, timing_thread_func, ctx);

    struct sockaddr_in local;
    socklen_t len = sizeof(local);
    getsockname(ctx->timing_sock, (struct sockaddr *)&local, &len);
    LOG_INFO("[PTP] Timing responder on port %d", ntohs(local.sin_port));

    return true;
}

void ap2_ptp_stop(struct ap2_ptp_ctx *ctx)
{
    if (!ctx) return;

    /* NTP responder */
    if (ctx->running) {
        ctx->running = false;
        if (ctx->timing_sock >= 0) {
            close(ctx->timing_sock);
            ctx->timing_sock = -1;
        }
        pthread_join(ctx->timing_thread, NULL);
    }

    /* PTP grandmaster engine */
    if (ctx->ptp_running) {
        ctx->ptp_running = false;
        pthread_join(ctx->ptp_thread, NULL);
        if (ctx->event_sock >= 0) { close(ctx->event_sock); ctx->event_sock = -1; }
        if (ctx->general_sock >= 0) { close(ctx->general_sock); ctx->general_sock = -1; }
        ctx->engine_active = false;
    }
}

int ap2_ptp_get_timing_port(struct ap2_ptp_ctx *ctx)
{
    if (!ctx || ctx->timing_sock < 0) return 0;
    struct sockaddr_in local;
    socklen_t len = sizeof(local);
    getsockname(ctx->timing_sock, (struct sockaddr *)&local, &len);
    return ntohs(local.sin_port);
}

/* ---- PTP grandmaster engine: public API ---- */

void ap2_ptp_set_clock_id(struct ap2_ptp_ctx *ctx, uint64_t clock_id)
{
    if (!ctx) return;
    ctx->clock_id = clock_id;
    ctx->clock_id_set = true;
}

uint64_t ap2_ptp_now_ns(struct ap2_ptp_ctx *ctx)
{
    (void)ctx;
    return host_clock_now_ns();
}

void ap2_ptp_set_peers(struct ap2_ptp_ctx *ctx, const char *const *ips, int count)
{
    if (!ctx) return;
    pthread_mutex_lock(&ctx->lock);
    for (int i = 0; i < ctx->npeers; i++) { free(ctx->peers[i]); ctx->peers[i] = NULL; }
    ctx->npeers = 0;
    for (int i = 0; i < count && ctx->npeers < PTP_MAX_PEERS; i++) {
        if (ips[i]) ctx->peers[ctx->npeers++] = strdup(ips[i]);
    }
    for (int i = 0; i < ctx->npeers; i++)
        LOG_DEBUG("[PTP] peer[%d] = %s", i, ctx->peers[i]);
    ctx->peer_kick = ctx->npeers > 0;
    pthread_mutex_unlock(&ctx->lock);
}

bool ap2_ptp_engine_start(struct ap2_ptp_ctx *ctx, struct in_addr bind_addr,
                          const char *device_ip)
{
    if (!ctx) return false;
    if (device_ip && !ctx->device_ip) ctx->device_ip = strdup(device_ip);
    if (device_ip) inet_pton(AF_INET, device_ip, &ctx->own_receiver);
    ctx->bind_addr = bind_addr;
    ctx->mcast_addr.s_addr = inet_addr(PTP_MCAST_ADDR);

    /* Derive a stable EUI-64 clock identity from the host MAC unless the caller
     * pinned one (so it matches the ClockID advertised in the session SETUP). */
    if (!ctx->clock_id_set) {
        uint8_t mac[6];
        get_mac(mac);
        ctx->clock_id = ((uint64_t)mac[0] << 56) | ((uint64_t)mac[1] << 48) |
                        ((uint64_t)mac[2] << 40) | ((uint64_t)0xFF << 32) |
                        ((uint64_t)0xFE << 24) | ((uint64_t)mac[3] << 16) |
                        ((uint64_t)mac[4] << 8) | (uint64_t)mac[5];
        ctx->clock_id_set = true;
    }

    /* Start as grandmaster of our own clock. With hold_master (default) we
     * keep it for the whole session; only with holding disabled can BMCA hand
     * the timeline to a peer announcing a strictly better dataset. */
    pthread_mutex_lock(&ctx->lock);
    /* Serve the receiver until SETPEERS replaces the list with the session's
     * timing peers. */
    if (device_ip && ctx->npeers == 0) ctx->peers[ctx->npeers++] = strdup(device_ip);
    ctx->is_grandmaster = true;
    ctx->master_clock_id = ctx->clock_id;
    ctx->master_offset = (struct ap2_ptp_offset){0};
    ctx->have_peer = false;
    ctx->pending_sync_valid = false;
    pthread_mutex_unlock(&ctx->lock);

    ctx->event_sock = ptp_open_socket(ctx, PTP_EVENT_PORT);
    if (ctx->event_sock < 0) {
        LOG_ERROR("[PTP] Cannot bind UDP %d: %s (privileged port; run as root for PTP). "
                  "Falling back to NTP timing.", PTP_EVENT_PORT, strerror(errno));
        return false;
    }
    ctx->general_sock = ptp_open_socket(ctx, PTP_GENERAL_PORT);
    if (ctx->general_sock < 0) {
        LOG_ERROR("[PTP] Cannot bind UDP %d: %s (privileged port; run as root for PTP). "
                  "Falling back to NTP timing.", PTP_GENERAL_PORT, strerror(errno));
        close(ctx->event_sock);
        ctx->event_sock = -1;
        return false;
    }

    ctx->ptp_running = true;
    ctx->engine_active = true;
    if (pthread_create(&ctx->ptp_thread, NULL, ptp_thread_func, ctx) != 0) {
        LOG_ERROR("[PTP] Cannot start PTP thread");
        close(ctx->event_sock);
        close(ctx->general_sock);
        ctx->event_sock = ctx->general_sock = -1;
        ctx->ptp_running = false;
        ctx->engine_active = false;
        return false;
    }

    LOG_INFO("[PTP] Engine started on UDP 319/320, clockID=%016" PRIx64
             ", mcast=%s, iface=%s", ctx->clock_id, PTP_MCAST_ADDR,
             ctx->bind_addr.s_addr == INADDR_ANY ? "default" : inet_ntoa(ctx->bind_addr));
    return true;
}

void ap2_ptp_engine_settle(struct ap2_ptp_ctx *ctx, int timeout_ms)
{
    if (!ctx || timeout_ms <= 0) return;

    if (ctx->shm_active) {
        /* Shared mode: wait for the daemon to advance its publish counter so we
         * build the SETUP against a fresh, live clock rather than a stale one. */
        uint64_t deadline = ap2_ptp_now_ns(ctx) + (uint64_t)timeout_ms * 1000000ULL;
        struct ap2_ptp_shm_sample first;
        bool have_first = ap2_ptp_shm_read(&ctx->shm_reader, &first);
        while (ap2_ptp_now_ns(ctx) < deadline) {
            struct ap2_ptp_shm_sample s;
            if (ap2_ptp_shm_read(&ctx->shm_reader, &s) &&
                (!have_first || s.update_count != first.update_count) &&
                ((s.flags & AP2_PTP_SHM_F_GRANDMASTER) ||
                 (s.flags & AP2_PTP_SHM_F_OFFSET_LOCKED)))
                break;
            usleep(10000);
        }
        struct ap2_ptp_shm_sample s;
        if (ap2_ptp_shm_read(&ctx->shm_reader, &s))
            LOG_INFO("[PTP] shared clock settled: timeline=%016" PRIx64 " offset=%" PRId64
                     "ns role=%s", s.master_clock_id, s.local_to_master_offset,
                     (s.flags & AP2_PTP_SHM_F_GRANDMASTER) ? "daemon-GM" : "daemon-slave");
        return;
    }

    if (!ctx->engine_active) return;

    uint64_t deadline = ap2_ptp_now_ns(ctx) + (uint64_t)timeout_ms * 1000000ULL;
    while (ap2_ptp_now_ns(ctx) < deadline) {
        pthread_mutex_lock(&ctx->lock);
        /* A coherent decision: either a peer appeared and we out-ranked it, or
         * we are slaving to it and have locked at least one offset sample. */
        bool decided = ctx->have_peer && (ctx->is_grandmaster || ctx->master_offset.valid);
        pthread_mutex_unlock(&ctx->lock);
        if (decided) break;
        usleep(10000);   /* 10 ms poll */
    }

    pthread_mutex_lock(&ctx->lock);
    LOG_INFO("[PTP] BMCA settled: %s, timeline=%016" PRIx64 "%s",
             ctx->is_grandmaster ? "GRANDMASTER" : "SLAVE", ctx->master_clock_id,
             (!ctx->is_grandmaster && ctx->master_offset.valid) ? " (offset locked)" :
             (ctx->have_peer ? "" : " (no peer seen)"));
    pthread_mutex_unlock(&ctx->lock);
}

/* The followed clock of this context's own receiver, when the daemon (shared
 * mode) or the in-process engine has locked one. */
static bool ptp_own_followed_clock(struct ap2_ptp_ctx *ctx, uint64_t *clock_id,
                                   int64_t *offset_ns)
{
    if (ctx->own_receiver.s_addr == 0) return false;
    if (ctx->shm_active) {
        struct ap2_ptp_shm_sample s;
        if (!ap2_ptp_shm_read(&ctx->shm_reader, &s)) return false;
        for (int i = 0; i < AP2_PTP_SHM_MAX_FOLLOW; i++) {
            if (s.follow[i].ip != ctx->own_receiver.s_addr ||
                !(s.follow[i].flags & AP2_PTP_SHM_F_FOLLOW_LOCKED))
                continue;
            if (clock_id) *clock_id = s.follow[i].clock_id;
            if (offset_ns) *offset_ns = s.follow[i].offset;
            return true;
        }
        return false;
    }
    pthread_mutex_lock(&ctx->lock);
    bool ok = ptp_follow_lookup(ctx, ctx->own_receiver, clock_id, offset_ns, NULL);
    pthread_mutex_unlock(&ctx->lock);
    return ok;
}

uint64_t ap2_ptp_master_clock_id(struct ap2_ptp_ctx *ctx)
{
    if (!ctx) return 0;
    uint64_t followed;
    if (ptp_own_followed_clock(ctx, &followed, NULL)) return followed;
    if (ctx->shm_active) {
        struct ap2_ptp_shm_sample s;
        if (ap2_ptp_shm_read(&ctx->shm_reader, &s)) return s.master_clock_id;
        return ctx->clock_id;   /* daemon clock briefly unreadable: our own id */
    }
    pthread_mutex_lock(&ctx->lock);
    uint64_t id = ctx->is_grandmaster ? ctx->clock_id : ctx->master_clock_id;
    pthread_mutex_unlock(&ctx->lock);
    return id;
}

uint64_t ap2_ptp_master_now_ns(struct ap2_ptp_ctx *ctx)
{
    uint64_t local = ap2_ptp_now_ns(ctx);
    if (!ctx) return local;
    int64_t followed_off;
    if (ptp_own_followed_clock(ctx, NULL, &followed_off))
        return (uint64_t)((int64_t)local + followed_off);
    if (ctx->shm_active) {
        /* The daemon publishes a local->master offset; the daemon and this
         * process share the host clock, so master-now is our own now + offset. */
        struct ap2_ptp_shm_sample s;
        int64_t off = ap2_ptp_shm_read(&ctx->shm_reader, &s) ? s.local_to_master_offset : 0;
        return (uint64_t)((int64_t)local + off);
    }
    pthread_mutex_lock(&ctx->lock);
    int64_t off = ctx->is_grandmaster ? 0 : ctx->master_offset.ns;
    pthread_mutex_unlock(&ctx->lock);
    return (uint64_t)((int64_t)local + off);
}

bool ap2_ptp_peer_exchange(struct ap2_ptp_ctx *ctx, const char *ip, struct ap2_ptp_exchange *out)
{
    if (out) memset(out, 0, sizeof(*out));
    if (!ctx || !ip || !*ip || !out) return false;

    if (ctx->shm_active) {
        /* Query the daemon over the control channel; it holds the tracking
         * table since streaming processes never see the Delay_Req/Pdelay_Req
         * traffic themselves in shared mode. */
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "Q %s", ip);
        char ack[256] = {0};
        if (!ap2_ptp_ctrl_send(cmd, 250, ack, sizeof(ack))) return false;

        unsigned int count = 0;
        unsigned long long first_ms = 0, last_ms = 0, third_ms = 0;
        int got = sscanf(ack, "OK ip=%*s count=%u first_ms=%llu last_ms=%llu third_ms=%llu",
                         &count, &first_ms, &last_ms, &third_ms);
        if (got != 4 || count == 0) return false;

        out->count = count;
        out->first_ms = first_ms;
        out->last_ms = last_ms;
        out->third_ms = third_ms;
        return true;
    }

    struct in_addr addr;
    if (inet_pton(AF_INET, ip, &addr) != 1) return false;

    pthread_mutex_lock(&ctx->lock);
    uint64_t now = ap2_ptp_now_ns(ctx);
    int slot = -1;
    for (int i = 0; i < PTP_EXCHANGE_SLOTS; i++) {
        if (ctx->exchange[i].addr.s_addr == addr.s_addr) { slot = i; break; }
    }
    bool ok = false;
    if (slot >= 0 && ctx->exchange[slot].count > 0) {
        /* A streak older than the gap is a cold clock, not a live one — it
         * will start fresh on the next probe anyway. */
        uint64_t last_ns = ctx->exchange[slot].last_ns;
        uint64_t age_ns = (now > last_ns) ? now - last_ns : 0;
        if (age_ns <= PTP_EXCHANGE_GAP_NS) {
            uint64_t first_ns = ctx->exchange[slot].first_ns;
            uint64_t third_ns = ctx->exchange[slot].third_ns;
            out->count = ctx->exchange[slot].count;
            out->first_ms = ((now > first_ns) ? now - first_ns : 0) / 1000000ULL;
            out->last_ms = age_ns / 1000000ULL;
            out->third_ms = (out->count >= 3 && now > third_ns) ? (now - third_ns) / 1000000ULL : 0;
            ok = true;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
    return ok;
}

/* ---- shared daemon clock: streaming-side attach + peer registration ---- */

bool ap2_ptp_shared_active(struct ap2_ptp_ctx *ctx)
{
    return ctx && ctx->shm_active;
}

bool ap2_ptp_attach_shared(struct ap2_ptp_ctx *ctx)
{
    if (!ctx) return false;

    /* Prove a LIVE daemon first (control ping), so a stale shm left by a crashed
     * daemon cannot fool us into shared mode. */
    char ack[256] = {0};
    if (!ap2_ptp_ctrl_send("?", 250, ack, sizeof(ack))) {
        LOG_INFO("[PTP] No PTP daemon on the control channel; using in-process engine");
        return false;
    }
    if (!ap2_ptp_shm_reader_open(&ctx->shm_reader)) {
        LOG_WARN("[PTP] Daemon answered but its shared clock is unreadable; "
                 "using in-process engine");
        return false;
    }
    struct ap2_ptp_shm_sample s;
    if (!ap2_ptp_shm_read(&ctx->shm_reader, &s)) {
        LOG_WARN("[PTP] Daemon shared clock present but no sample yet; "
                 "using in-process engine");
        ap2_ptp_shm_reader_close(&ctx->shm_reader);
        return false;
    }
    ctx->shm_active = true;
    LOG_INFO("[PTP] Attached shared daemon clock (%s); timeline=%016" PRIx64
             ", not binding 319/320", ack, s.master_clock_id);
    return true;
}

/* Register (or re-register) `ip` with the daemon for this process. */
static bool ptp_shared_send_register(const char *ip, bool follow, int timeout_ms,
                                     char *ack, int ack_len)
{
    char cmd[64];
    snprintf(cmd, sizeof(cmd), follow ? "R %s F pid=%d" : "R %s pid=%d", ip, (int)getpid());
    return ap2_ptp_ctrl_send(cmd, timeout_ms, ack, ack_len);
}

void ap2_ptp_shared_register(struct ap2_ptp_ctx *ctx, const char *ip, bool follow)
{
    if (!ctx || !ctx->shm_active || !ip || !*ip) return;
    char ack[128] = {0};
    bool ok = ptp_shared_send_register(ip, follow, 250, ack, sizeof(ack));
    if (!ctx->shared_ip) {
        ctx->shared_ip = strdup(ip);
        inet_pton(AF_INET, ip, &ctx->own_receiver);
    }
    LOG_INFO("[PTP] Registered receiver %s with daemon -> %s", ip, ok ? ack : "(no ack)");
}

void ap2_ptp_shared_unregister(struct ap2_ptp_ctx *ctx, const char *ip)
{
    if (!ctx || !ip || !*ip) return;
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "U %s pid=%d", ip, (int)getpid());
    ap2_ptp_ctrl_send(cmd, 100, NULL, 0);
    LOG_DEBUG("[PTP] Unregistered receiver %s from daemon", ip);
}

void ap2_ptp_shared_kick(struct ap2_ptp_ctx *ctx)
{
    if (!ctx || !ctx->shm_active) return;
    ap2_ptp_ctrl_send("K", 100, NULL, 0);
}

/* ---- PTP daemon ---- */

static int daemon_ctrl_args(char **save, char **args, int max, pid_t *owner);
static uint64_t daemon_monotonic_ns(void);
static bool daemon_pid_alive(pid_t pid);
static void daemon_log_reap(const struct ap2_ptp_peer_reg *reg);

/* How often the daemon drops registrations whose owning process is gone. */
#define PTP_DAEMON_REAP_NS  1000000000ULL     /* 1 s */

/* Receivers whose own clock the daemon follows, as last applied to the engine. */
struct ptp_followed {
    struct in_addr addr[PTP_MAX_FOLLOW];
    int n;
};

static bool followed_has(const struct ptp_followed *fl, struct in_addr addr);

/* Push the registered receivers into the engine: its peer list, and which of
 * them it follows. The single place the daemon changes either. */
static void peerset_apply(const struct ap2_ptp_peers *ps, struct ptp_followed *fl,
                          struct ap2_ptp_ctx *ctx)
{
    const char *ips[PTP_MAX_PEERS];
    bool follow[PTP_MAX_PEERS];
    int n = ap2_ptp_peers_snapshot(ps, ips, follow, PTP_MAX_PEERS);
    struct ptp_followed now = {0};
    for (int i = 0; i < n && now.n < PTP_MAX_FOLLOW; i++)
        if (follow[i]) inet_pton(AF_INET, ips[i], &now.addr[now.n++]);

    for (int i = 0; i < fl->n; i++) {
        if (followed_has(&now, fl->addr[i])) continue;
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &fl->addr[i], ip, sizeof(ip));
        ap2_ptp_unfollow_receiver(ctx, ip);
    }
    for (int i = 0; i < n; i++) {
        struct in_addr addr;
        inet_pton(AF_INET, ips[i], &addr);
        if (follow[i] && !followed_has(fl, addr)) ap2_ptp_follow_receiver(ctx, ips[i]);
    }
    *fl = now;
    ap2_ptp_set_peers(ctx, ips, n);
}

static int peerset_count(const struct ap2_ptp_peers *ps)
{
    const char *ips[PTP_MAX_PEERS];
    bool follow[PTP_MAX_PEERS];
    return ap2_ptp_peers_snapshot(ps, ips, follow, PTP_MAX_PEERS);
}

/* Snapshot the engine's elected clock into a shm sample, atomically. */
static void daemon_fill_sample(struct ap2_ptp_ctx *ctx, uint64_t start_ns,
                               struct ap2_ptp_shm_sample *out)
{
    uint64_t local = ap2_ptp_now_ns(ctx);
    pthread_mutex_lock(&ctx->lock);
    bool gm = ctx->is_grandmaster;
    uint64_t cid = gm ? ctx->clock_id : ctx->master_clock_id;
    int64_t off = gm ? 0 : ctx->master_offset.ns;
    bool locked = gm ? true : ctx->master_offset.valid;
    pthread_mutex_unlock(&ctx->lock);

    memset(out, 0, sizeof(*out));
    out->master_clock_id = cid;
    out->local_time = local;
    out->local_to_master_offset = off;
    out->master_clock_start_time = start_ns;
    out->flags = (gm ? AP2_PTP_SHM_F_GRANDMASTER : 0u) |
                 (locked ? AP2_PTP_SHM_F_OFFSET_LOCKED : 0u);
    pthread_mutex_lock(&ctx->lock);
    for (int i = 0; i < PTP_MAX_FOLLOW && i < AP2_PTP_SHM_MAX_FOLLOW; i++) {
        const struct ptp_follow *f = &ctx->follow[i];
        if (!f->addr.s_addr || !f->have_clock) continue;
        out->follow[i].ip = f->addr.s_addr;
        out->follow[i].clock_id = f->clock_id;
        out->follow[i].offset = f->offset.ns;
        out->follow[i].flags = f->offset.valid ? AP2_PTP_SHM_F_FOLLOW_LOCKED : 0u;
    }
    pthread_mutex_unlock(&ctx->lock);
}

/* Read and act on one control datagram; reply with a status ack. */
static void daemon_handle_ctrl(int sock, struct ap2_ptp_peers *ps, struct ptp_followed *fl,
                               struct ap2_ptp_ctx *ctx)
{
    char buf[512];
    struct sockaddr_in src;
    socklen_t sl = sizeof(src);
    int n = recvfrom(sock, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&src, &sl);
    if (n <= 0) return;
    buf[n] = '\0';

    char *save = NULL;
    char *tok = strtok_r(buf, " \t\r\n", &save);
    if (!tok) return;
    char cmd = tok[0];
    bool changed = false;
    char *args[sizeof(buf) / 2];
    pid_t owner;

    switch (cmd) {
    case 'R':   /* register (add); "F" after an ip: follow that receiver's clock */
    case 'T': { /* nqptp-compatible alias: ADD (see header note) */
        int na = daemon_ctrl_args(&save, args, (int)(sizeof(args) / sizeof(args[0])), &owner);
        for (int i = 0; i < na; i++) {
            char *ip = args[i];
            struct in_addr tmp;
            if (inet_pton(AF_INET, ip, &tmp) != 1) continue;
            bool follow = i + 1 < na && strcmp(args[i + 1], "F") == 0;
            if (ap2_ptp_peers_add(ps, ip, owner, follow)) { changed = true; continue; }
            /* A full table may still hold receivers of streams that just died. */
            if (ap2_ptp_peers_reap(ps, daemon_pid_alive, daemon_log_reap)) changed = true;
            if (ap2_ptp_peers_add(ps, ip, owner, follow)) changed = true;
            else LOG_WARN("[PTP] peer set full (%d); ignoring %s", PTP_MAX_PEERS, ip);
        }
        break;
    }
    case 'U': { /* unregister (remove) */
        int na = daemon_ctrl_args(&save, args, (int)(sizeof(args) / sizeof(args[0])), &owner);
        for (int i = 0; i < na; i++)
            if (ap2_ptp_peers_remove(ps, args[i], owner)) changed = true;
        break;
    }
    case 'Q': {  /* query a receiver's exchange streak */
        char *ip = strtok_r(NULL, " \t\r\n", &save);
        struct in_addr tmp;
        if (!ip || inet_pton(AF_INET, ip, &tmp) != 1) {
            const char *err = "ERR usage: Q <ip>";
            sendto(sock, err, strlen(err), 0, (struct sockaddr *)&src, sl);
            return;
        }
        /* ctx is the daemon's own engine context (shm_active is always false
         * here), so this takes ap2_ptp_peer_exchange()'s in-process branch. */
        struct ap2_ptp_exchange ex;
        ap2_ptp_peer_exchange(ctx, ip, &ex);
        char qack[160];
        int qn = snprintf(qack, sizeof(qack),
                          "OK ip=%s count=%u first_ms=%" PRIu64 " last_ms=%" PRIu64
                          " third_ms=%" PRIu64, ip, ex.count, ex.first_ms, ex.last_ms,
                          ex.third_ms);
        sendto(sock, qack, qn, 0, (struct sockaddr *)&src, sl);
        return;
    }
    case 'K': /* session is active: send timing to current peers immediately */
        pthread_mutex_lock(&ctx->lock);
        ctx->peer_kick = true;
        pthread_mutex_unlock(&ctx->lock);
        break;
    case 'B': case 'E': case 'P':   /* begin/end/pause: no-ops for a sender GM */
    case '?':                        /* liveness probe */
        break;
    default:
        break;
    }

    if (changed) peerset_apply(ps, fl, ctx);

    /* Ack with the current group state so a client can confirm the daemon is
     * live and see the elected grandmaster. */
    pthread_mutex_lock(&ctx->lock);
    bool gm = ctx->is_grandmaster;
    uint64_t cid = gm ? ctx->clock_id : ctx->master_clock_id;
    pthread_mutex_unlock(&ctx->lock);
    char ack[128];
    int an = snprintf(ack, sizeof(ack), "OK peers=%d gm=%016" PRIx64 " role=%s",
                      peerset_count(ps), cid, gm ? "grandmaster" : "slave");
    sendto(sock, ack, an, 0, (struct sockaddr *)&src, sl);
}

struct daemon_peers {
    struct ap2_ptp_peers *ps;
    struct ptp_followed *fl;
    struct ap2_ptp_ctx *ctx;
};

/* An NQPTP client's sender is an ownerless followed registration. */
static bool daemon_nqptp_follow(void *ud, struct in_addr ip, bool on)
{
    struct daemon_peers *d = ud;
    char s[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &ip, s, sizeof(s));
    bool ok = on ? ap2_ptp_peers_add(d->ps, s, 0, true) : ap2_ptp_peers_release(d->ps, s);
    if (ok) peerset_apply(d->ps, d->fl, d->ctx);
    return ok;
}

static bool daemon_nqptp_clock(void *ud, struct in_addr ip, struct ap2_nqptp_clock *out)
{
    struct daemon_peers *d = ud;
    return ap2_ptp_follow_clock(d->ctx, ip, &out->clock_id, &out->offset_ns, &out->lock_ns);
}

int ap2_ptp_run_daemon(struct in_addr bind_addr, uint64_t clock_id, bool nqptp_compat,
                       volatile bool *stop)
{
    int64_t clock_offset_ns = 0;
    if (nqptp_compat && !host_clock_offset_ns(&clock_offset_ns)) {
        /* clients read the raw clock */
        LOG_ERROR("[PTP] daemon: NQPTP compatibility needs --clock-offset-ns");
        return AP2_PTP_DAEMON_EXIT_ERROR;
    }

    struct ap2_ptp_ctx *ctx = ap2_ptp_create();
    if (!ctx) {
        LOG_ERROR("[PTP] daemon: cannot create context");
        return AP2_PTP_DAEMON_EXIT_ERROR;
    }
    if (clock_id) ap2_ptp_set_clock_id(ctx, clock_id);

    struct ap2_ptp_peers ps = {0};
    struct ptp_followed followed = {0};
    struct daemon_peers dp = {.ps = &ps, .fl = &followed, .ctx = ctx};
    struct ap2_nqptp nq = {.sock4 = -1, .sock6 = -1};
    if (nqptp_compat) {
        const struct ap2_nqptp_ops ops = {
            .ud = &dp, .follow = daemon_nqptp_follow, .clock = daemon_nqptp_clock,
        };
        int err = ap2_nqptp_open(&nq, &ops, clock_offset_ns, host_clock_rate_ppb());
        if (err == EADDRINUSE) {
            LOG_ERROR("[PTP] daemon: UDP %d is taken, probably by nqptp; stop it or "
                      "run without --nqptp-compat", AP2_NQPTP_CTRL_PORT);
            ap2_ptp_destroy(ctx);
            return AP2_PTP_DAEMON_EXIT_NQPTP;
        }
        if (err) {
            LOG_ERROR("[PTP] daemon: cannot open the NQPTP control port: %s", strerror(err));
            ap2_ptp_destroy(ctx);
            return AP2_PTP_DAEMON_EXIT_ERROR;
        }
    }

    struct ap2_ptp_shm_writer w;
    if (!ap2_ptp_shm_writer_open(&w)) {
        ap2_nqptp_close(&nq);
        ap2_ptp_destroy(ctx);
        return AP2_PTP_DAEMON_EXIT_ERROR;
    }

    int ctrl = ap2_ptp_ctrl_server_open();
    if (ctrl < 0) {
        LOG_ERROR("[PTP] daemon: control channel unavailable (another daemon running?)");
        ap2_nqptp_close(&nq);
        ap2_ptp_shm_writer_close(&w);
        ap2_ptp_destroy(ctx);
        return AP2_PTP_DAEMON_EXIT_ERROR;
    }

    if (!ap2_ptp_engine_start(ctx, bind_addr, NULL)) {
        LOG_ERROR("[PTP] daemon: cannot bind UDP 319/320 (run as root / grant "
                  "CAP_NET_BIND_SERVICE). Multi-room PTP sync is unavailable.");
        close(ctrl);
        ap2_nqptp_close(&nq);
        ap2_ptp_shm_writer_close(&w);
        ap2_ptp_destroy(ctx);
        return AP2_PTP_DAEMON_EXIT_PTP;
    }

    uint64_t start_ns = ap2_ptp_now_ns(ctx);
    uint64_t next_reap_ns = daemon_monotonic_ns() + PTP_DAEMON_REAP_NS;
    LOG_INFO("[PTP] daemon up: engine on 319/320, clock in %s, control on %s:%d, nqptp=%s",
             AP2_PTP_SHM_NAME, AP2_PTP_CTRL_ADDR, AP2_PTP_CTRL_PORT,
             nqptp_compat ? "on" : "off");

    /* Publish immediately so an early-attaching stream sees a live sample. */
    struct ap2_ptp_shm_sample sample;
    daemon_fill_sample(ctx, start_ns, &sample);
    ap2_ptp_shm_publish(&w, sample);

    while (!*stop) {
        struct pollfd pfd[3] = {
            {.fd = ctrl, .events = POLLIN},
            {.fd = nq.sock4, .events = POLLIN},   /* poll() skips fd -1 */
            {.fd = nq.sock6, .events = POLLIN},
        };
        int pr = poll(pfd, 3, 100);   /* ~10 Hz publish cadence */
        if (pr > 0 && (pfd[0].revents & POLLIN))
            daemon_handle_ctrl(ctrl, &ps, &followed, ctx);
        for (int i = 1; pr > 0 && i < 3; i++)
            if (pfd[i].revents & POLLIN) ap2_nqptp_receive(&nq, pfd[i].fd, ap2_ptp_now_ns(ctx));
        uint64_t now = daemon_monotonic_ns();
        if (now >= next_reap_ns) {
            next_reap_ns = now + PTP_DAEMON_REAP_NS;
            if (ap2_ptp_peers_reap(&ps, daemon_pid_alive, daemon_log_reap))
                peerset_apply(&ps, &followed, ctx);
        }
        daemon_fill_sample(ctx, start_ns, &sample);
        ap2_ptp_shm_publish(&w, sample);
        if (nqptp_compat) ap2_nqptp_tick(&nq, ap2_ptp_now_ns(ctx));
    }

    LOG_INFO("[PTP] daemon shutting down");
    ap2_nqptp_close(&nq);
    close(ctrl);
    ap2_ptp_shm_writer_close(&w);
    ap2_ptp_destroy(ctx);
    return 0;
}

/* Collect the arguments of an R/T/U line, taking its pid=<n> token as the owner. */
static int daemon_ctrl_args(char **save, char **args, int max, pid_t *owner)
{
    int n = 0;
    char *t;
    *owner = 0;
    while ((t = strtok_r(NULL, " \t\r\n", save)) != NULL) {
        if (strncmp(t, "pid=", 4) == 0) {
            long v = strtol(t + 4, NULL, 10);
            *owner = v > 0 ? (pid_t)v : 0;
        } else if (n < max) {
            args[n++] = t;
        }
    }
    return n;
}

/* The reap cadence must not move with the host clock the engine serves. */
static uint64_t daemon_monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* EPERM means the process exists but belongs to another user. */
static bool daemon_pid_alive(pid_t pid)
{
    return kill(pid, 0) == 0 || errno != ESRCH;
}

static void daemon_log_reap(const struct ap2_ptp_peer_reg *reg)
{
    LOG_INFO("[PTP] receiver %s unregistered: owner pid %d is gone", reg->ip, (int)reg->owner);
}

static bool followed_has(const struct ptp_followed *fl, struct in_addr addr)
{
    for (int i = 0; i < fl->n; i++)
        if (fl->addr[i].s_addr == addr.s_addr) return true;
    return false;
}
