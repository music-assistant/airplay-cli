/*
 * AirPlay 2 PTP - Header
 *
 * Copyright (C) 2024-2026 Music Assistant Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __AP2_PTP_H_
#define __AP2_PTP_H_

#include <stdbool.h>
#include <stdint.h>
#include <netinet/in.h>

struct ap2_ptp_ctx;

/* Create PTP/timing context. */
struct ap2_ptp_ctx *ap2_ptp_create(void);

/* Destroy PTP context. */
void ap2_ptp_destroy(struct ap2_ptp_ctx *ctx);

/*
 * Start NTP timing responder on a UDP socket.
 * Responds to NTP timing requests from the AirPlay device, on the NTP clock
 * libraop's raopcl_get_ntp() reads.
 *
 * :param device_ip: IP address of the AirPlay device (for logging).
 * :returns: true on success.
 */
bool ap2_ptp_start(struct ap2_ptp_ctx *ctx, const char *device_ip);

/* Stop timing responder. */
void ap2_ptp_stop(struct ap2_ptp_ctx *ctx);

/* Get the UDP port the timing responder is listening on. */
int ap2_ptp_get_timing_port(struct ap2_ptp_ctx *ctx);

/* ---- PTP grandmaster engine (IEEE 1588 two-step master) ---- */

/*
 * Set the 64-bit PTP clock identity this engine advertises. Must be called
 * before ap2_ptp_engine_start() so the identity in the emitted PTP messages
 * matches the ClockID advertised in the session SETUP timingPeerInfo. When
 * unset, the engine derives an EUI-64 identity from the host MAC address.
 */
void ap2_ptp_set_clock_id(struct ap2_ptp_ctx *ctx, uint64_t clock_id);

/*
 * Set the timing peer IP list (typically [receiver_ip, our_ip]) learned from
 * SETPEERS / timingPeerInfo. These are the unicast destinations of the
 * engine's timing messages. Strings are copied.
 */
void ap2_ptp_set_peers(struct ap2_ptp_ctx *ctx, const char *const *ips, int count);

/*
 * Start the PTP grandmaster engine: bind UDP 319 (event) and 320 (general) and
 * spawn a thread that unicasts Announce/Sync/Follow_Up to the timing peers and
 * answers Delay_Req with Delay_Resp. Without timing peers it sends nothing.
 *
 * :param bind_addr: local interface to join the PTP multicast group on (INADDR_ANY for default).
 * :param device_ip: receiver IP; the timing peer until ap2_ptp_set_peers() is
 *                   called. NULL starts with no timing peers.
 * :returns: true on success; false if 319/320 cannot be bound (e.g. lacking
 *           privilege) — the caller should then fall back to NTP timing.
 */
bool ap2_ptp_engine_start(struct ap2_ptp_ctx *ctx, struct in_addr bind_addr,
                          const char *device_ip);

/*
 * Block for up to timeout_ms while the engine listens for peer Announce
 * messages and runs BMCA, so the elected grandmaster is resolved before the
 * caller builds the PTP session SETUP. Returns early once a peer has been seen
 * and a coherent decision reached (we won, or we are slaving with an offset);
 * otherwise it waits out the timeout and leaves us as grandmaster (the default
 * when no peer competes). No-op if the engine is not active.
 */
void ap2_ptp_engine_settle(struct ap2_ptp_ctx *ctx, int timeout_ms);

/*
 * Local host time in nanoseconds (host_clock_now_ns). When we are the elected
 * grandmaster this IS the master timebase; the GM Announce/Sync/Follow_Up are
 * stamped from here.
 */
uint64_t ap2_ptp_now_ns(struct ap2_ptp_ctx *ctx);

/*
 * The clock identity of the currently elected grandmaster: our own clockID
 * when we win BMCA, otherwise the winning peer's grandmasterIdentity. This is
 * the timeline the media anchor (SETRATEANCHORTIME networkTimeTimelineID and
 * the realtime sync-packet clock id) must be expressed against.
 */
uint64_t ap2_ptp_master_clock_id(struct ap2_ptp_ctx *ctx);

/*
 * Current time in the elected grandmaster's clock domain, in nanoseconds:
 * local now plus the smoothed local->master offset. Equal to ap2_ptp_now_ns()
 * when we are the grandmaster (offset 0); maps local time into the peer's clock
 * when slaving. Wall-clock timestamps on the wire (sync packets, anchor) must
 * come from here so the receiver schedules against the clock it actually drives.
 *
 * When the context is attached to a shared daemon clock (ap2_ptp_attach_shared),
 * both master getters read the elected clock from shared memory instead of the
 * in-process engine, so ap2_client.c is oblivious to where the clock lives.
 */
uint64_t ap2_ptp_master_now_ns(struct ap2_ptp_ctx *ctx);

/*
 * Snapshot of a receiver's clock-exchange streak: the uninterrupted run of
 * Delay_Req/Pdelay_Req timing probes received from that IP by this engine
 * (or by the shared daemon). Ages are milliseconds before now. count==0
 * means the clock is cold: no probe ever seen, or the most recent one is
 * older than the streak gap.
 */
/* Probe silence that ends a streak: a receiver mid-session probes at least
 * ~1 Hz, so this much silence means its PTP client stopped. */
#define AP2_PTP_EXCHANGE_GAP_MS 3000

struct ap2_ptp_exchange {
    uint32_t count;      /* probes in the current uninterrupted streak */
    uint64_t first_ms;   /* age of the streak's first probe */
    uint64_t last_ms;    /* age of the most recent probe */
    uint64_t third_ms;   /* age of the streak's third probe (0 while count < 3) */
};

/*
 * Report the live clock-exchange streak for receiver `ip`: read from this
 * engine directly, or queried from the shared daemon over the control channel
 * (Q verb) when this context is attached to one — the caller does not need to
 * know which.
 *
 * :param ip: receiver IP to look up.
 * :param out: receives the streak snapshot; zeroed when this returns false.
 * :returns: false if the peer has no live streak (cold clock) or the shared
 *           daemon is unreachable.
 */
bool ap2_ptp_peer_exchange(struct ap2_ptp_ctx *ctx, const char *ip, struct ap2_ptp_exchange *out);

/* ---- shared daemon clock (multi-room: one engine, many streams) ---- */

/*
 * Attach this context to the clock published by `cliairplay --ptp-daemon` on
 * this host. Confirms a LIVE daemon (control-channel ping) before mapping the
 * shm read-only, so a stale shm from a crashed daemon does not fool us. When it
 * returns true the caller MUST NOT start the in-process engine or the NTP
 * responder: the master getters now read the daemon's elected clock, and the
 * streaming process never binds UDP 319/320.
 *
 * :returns: true if a live daemon clock was attached; false otherwise (the
 *           caller falls back to the in-process engine — single-device path).
 */
bool ap2_ptp_attach_shared(struct ap2_ptp_ctx *ctx);

/* True if this context is reading the shared daemon clock (vs an in-process engine). */
bool ap2_ptp_shared_active(struct ap2_ptp_ctx *ctx);

/*
 * Register/unregister a receiver IP with the local daemon over the control
 * channel, so the daemon aggregates it into the PTP timing peer set and runs
 * BMCA across all streams' receivers. No-op unless shared mode is active. The
 * registered IP is remembered and auto-unregistered on ap2_ptp_destroy().
 */
void ap2_ptp_shared_register(struct ap2_ptp_ctx *ctx, const char *ip, bool follow);

/*
 * Follow a receiver's OWN clock instead of serving it ours, from connect or on
 * a session that is already up (see ap2_follow_policy in ap2_client.h). Its
 * Announce names the timeline and its unicast Sync/Follow_Up give the
 * local->receiver offset; it is excluded from our Announce/Sync while the
 * engine stays grandmaster for every other peer. Once its clock has locked,
 * ap2_ptp_master_clock_id()/ap2_ptp_master_now_ns() answer in that receiver's
 * timeline for the context serving it; until then they keep answering in ours.
 * On a context attached to the shared daemon this re-registers the receiver
 * as followed (daemon command "R <ip> F") without waiting for the ack, so it
 * never blocks. Returns false when the follow table is full or the daemon
 * could not be told.
 */
bool ap2_ptp_follow_receiver(struct ap2_ptp_ctx *ctx, const char *ip);
void ap2_ptp_unfollow_receiver(struct ap2_ptp_ctx *ctx, const char *ip);
void ap2_ptp_shared_unregister(struct ap2_ptp_ctx *ctx, const char *ip);

/*
 * The followed clock of addr (a receiver, or an NQPTP client's sender).
 *
 * :param clock_id: its grandmaster, or 0 while it has no offset: nothing synced yet, or
 *                  the clock stands still (a paused sender).
 * :param lock_ns: host ns of its first offset sample; kept on a grandmaster change.
 * :returns: false when addr is not followed or was not heard from in the last minute.
 */
bool ap2_ptp_follow_clock(struct ap2_ptp_ctx *ctx, struct in_addr addr, uint64_t *clock_id,
                          int64_t *offset_ns, uint64_t *lock_ns);

/*
 * Ask the daemon to send timing to the current peer set immediately, instead
 * of waiting out the announce/sync intervals. Called right after SETPEERS so
 * a freshly registered receiver starts measuring the clock without delay.
 * No-op unless shared mode is active.
 */
void ap2_ptp_shared_kick(struct ap2_ptp_ctx *ctx);

/* ap2_ptp_run_daemon() exit codes */
#define AP2_PTP_DAEMON_EXIT_ERROR   1
#define AP2_PTP_DAEMON_EXIT_PTP     2   /* UDP 319/320 unavailable */
#define AP2_PTP_DAEMON_EXIT_NQPTP   3   /* UDP 9000 taken, e.g. by nqptp */

/*
 * Run the PTP daemon: own UDP 319/320, run the grandmaster+BMCA+slave engine,
 * publish the elected-master clock to shared memory, and serve the control
 * channel (streams register their receiver IPs). Blocks until *stop becomes
 * true (set from a signal handler). This is the body of `--ptp-daemon`.
 *
 * :param bind_addr: multicast join interface (INADDR_ANY for default).
 * :param clock_id: grandmaster identity to advertise; 0 keeps the default.
 * :param nqptp_compat: also serve nqptp's client interface (ap2_nqptp.h);
 *                      needs the raw host clock (host_clock_set_offset_ns()).
 * :param stop: pointer to a flag polled for shutdown.
 * :returns: 0 on clean shutdown; AP2_PTP_DAEMON_EXIT_* otherwise.
 */
int ap2_ptp_run_daemon(struct in_addr bind_addr, uint64_t clock_id, bool nqptp_compat,
                       volatile bool *stop);

#endif /* __AP2_PTP_H_ */
