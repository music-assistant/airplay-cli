# cliairplay — protocol & architecture reference

How the unified AirPlay binary works: route selection, the streaming flows,
the PTP engine, the timing/anchor model, the wire formats, and the MediaRemote
now-playing path. The code is the source of truth; this document explains it.
Open work lives in `TODO.md`.

---

## 1. Overview

One binary, three streaming paths plus utility modes:

| Path | Transport | Timing | Pairing | Typical devices |
|---|---|---|---|---|
| **RAOP** (AirPlay 1) | RTP/UDP, ALAC, optional RSA-AES | NTP | none / legacy `--pair` secret | AirPort Express, ATV3, RAOP-only speakers |
| **AP2 RAOP-compat** | RAOP flow + `auth-setup` | NTP | none | AirPlay 2 receivers, as fallback |
| **AP2 native** | encrypted RTSP + realtime RTP/UDP (type 96), ChaCha20-Poly1305 | **PTP** (or NTP) | transient (`HKP:4`) or pair-verify (`HKP:3`, stored creds) | Sonos, Apple TV, HomePod, JBL, WiiM |

Native AP2 with PTP timing is the primary path: it carries 16- and 24-bit
ALAC, sample-aligned multi-room, and scheduled group starts. Two stream types
ride it: realtime (type 96, RTP/UDP) and buffered (type 103, RTP over TCP,
anchored by `SETRATEANCHORTIME`) — the buffered stream auto-selects on
receivers that advertise it (§9).

Utility modes: `--pair` (legacy RAOP secret), `--pair-setup` (HomeKit PIN
pairing producing `--auth` credentials), `--ptp-daemon` (shared clock,
multi-room), `--check` (binary validation).

## 2. Route auto-selection

`--protocol auto` resolves the full route in the binary from the mDNS TXT
records passed via `--txt` (`ap2_resolve_route()` in `ap2_client.c`). MA's
role is to pass the discovery TXT and any stored credentials; a forced
`--protocol raop|airplay2` remains as an escape hatch for misadvertising
firmware.

The `features` bitmask (`features=0xLOW,0xHIGH` → `(HIGH<<32)|LOW`, also
accepted as `ft=`) and the status flags (`flags=`/`sf=`) drive the decision:

| Bit / flag | Meaning |
|---|---|
| features 38 | SupportsUnifiedMediaControl → AirPlay 2 |
| features 48 | SupportsCoreUtilsPairingAndEncryption → AirPlay 2, pairing-capable |
| features 46 | SupportsHKPairingAndAccessControl → pairing-capable |
| features 41 | SupportsPTP |
| features 40 | SupportsBufferedAudio (type 103) |
| flags 0x8 | PIN required |
| flags 0x200 | legacy pairing |
| `pw=true` | password required |

Decision order:

1. **Protocol** — bit 38 or 48 set ⇒ AirPlay 2, else legacy RAOP.
   `--ap2-native` forces AirPlay 2 regardless, and `--protocol
   airplay2-compat` forces the auth-setup + RAOP flow for receivers whose
   native flow misbehaves.
2. **Native vs RAOP-compat** — stored credentials (`--auth`) ⇒ native with
   pair-verify. `--ap2-native` ⇒ native with transient pairing.
   Otherwise a device that advertises pairing (bit 46 or 48) with no PIN and
   no legacy flag ⇒ native with transient pairing, provided it either does not
   require a password or one was supplied with `--password` (§3a).
   `--protocol airplay2` takes that route on the same terms, and also when the
   TXT advertises no features at all — an AirPlay-2-only receiver, with no
   `_raop` service behind it. Everything else ⇒ the RAOP-compat flow.
3. **Timing** — `--timing ptp|ntp` (or the legacy `--ptp`) forces it;
   otherwise the SupportsPTP feature bit selects PTP vs the NTP responder.
   Forced NTP is the escape for receivers that advertise the bit but never
   answer a clock probe (AirPlay-2 video-class TVs). If PTP is selected but
   UDP 319/320 cannot be bound (no privilege, no daemon), the session falls
   back to NTP.
4. **Stream type** — on a native PTP route, buffered (103) when the receiver
   advertises SupportsBufferedAudio (bit 40) and is neither an Apple
   receiver nor on the in-code buffered deny-list; realtime (96) otherwise.
   `--buffered` forces the buffered stream on any native PTP route, and
   `CLIAIRPLAY_BUFFERED` (0 = never, else = always) outranks both — the fleet
   A/B lever and kill switch. 16- and 24-bit ride either stream type (§9).

## 3. The two AirPlay 2 flows

### RAOP-compat

libraop's RAOP flow with `rtspcl_auth_setup()` performed when the device's
`et` field contains `4`. NTP timing, 16-bit ALAC. This is untouched, mature
raopcl code; the binary only adds metadata delivery and the shared start
contract.

On both RAOP paths the RTSP user agent follows the receiver's model (`--am`):
libraop sends `AirPlay/999.0.0` to an Apple TV or HomePod and
`iTunes/7.6.2` to every other receiver.

### Native AP2

Connect sequence (`ap2_native_connect()`):

1. **TCP connect** to the RTSP port (bound to `--if` on multi-homed hosts).
2. **GET /info** (plaintext RTSP).
3. **HAP pairing** — with `--auth`: pair-verify (`X-Apple-HKP: 3`) using the
   stored Ed25519/X25519 credentials, client identity = uppercased DACP ID
   (must match the one used at `--pair-setup` time). Without: transient
   pair-setup (`X-Apple-HKP: 4`) — SRP-6a (SHA-512, 3072-bit group, secret =
   the fixed PIN `3939` or the device password, §3a), M1–M4 only, nothing
   stored, shared secret = SRP session key.
   From here the RTSP channel is encrypted with HAP framing:
   `[2-byte LE length][ChaCha20-Poly1305 ciphertext + 16-byte tag]`, max 1024
   plaintext bytes per frame, nonce = 4 zero bytes + 8-byte LE per-direction
   counter.
4. **Timing setup** — PTP: start (or attach, §5) the PTP engine and let BMCA
   settle briefly so the SETUP advertises the elected clock. NTP: start the
   timing responder and advertise its port.
5. **Session SETUP** (encrypted, binary plist) — PTP sessions carry
   `timingProtocol=PTP`, `deviceID`/`macAddress` (derived from the DACP ID),
   session/group UUIDs, and `timingPeerInfo`/`timingPeerList` naming **our**
   clock ID and advertised address. NTP sessions carry
   `timingProtocol=NTP` + `timingPort`. The response's `eventPort` is opened
   as a keep-open reverse TCP connection.
6. **RECORD, then Stream SETUP** — RECORD is sent first, on the session URL
   with an empty body, before the stream SETUP; this matches the order used
   by Apple senders and owntone, and some third-party receivers render
   silence without it (§11). The stream SETUP is a `streams` array entry:
   `type` 96, `audioFormat` (§7), `ct=2` (ALAC; 4 is AAC), `spf=352` (1024
   for AAC), `shk` (the 32-byte audio key), our `controlPort` and `dataPort`,
   `latencyMin`/`latencyMax`. The response is parsed **by key** with a real
   binary-plist reader (`ap2_bplist`) — receivers typically serialize
   `controlPort` before `dataPort`, so positional parsing would send audio to
   the control port and mute the device. The receiver's reported
   `latencyMin`/`latencyMax` (when present) clamp our lead and size the
   pacing window (§6).
7. For PTP sessions, **SETPEERS** (a bare plist array `[receiver, us]`) and
   the same peer list handed to the PTP engine. An Apple receiver, and any
   followed receiver (§5), gets **SETPEERSX** instead: the same two members
   as timing-peer dicts (`ID`, `DeviceType`, `ClockID` for us,
   `SupportsClockPortMatchingOverride`, `Addresses`), the form current Apple
   senders use. On a bare SETPEERS the HomePod mini 2 (`AudioAccessory11,1`)
   stays silent: when we are grandmaster it never takes our clock, and when
   followed it stops sending us its Sync. On SETPEERSX it takes our clock, or
   keeps its own running, and plays.

The audio key (`shk`) is the first 32 bytes of the pairing shared secret —
the raw X25519 secret for pair-verify, `SHA512(S)[:32]` for transient.

**Identity**: the 16-hex-char DACP ID is the single source of the AirPlay
identity — the colon-form `deviceID`/`macAddress` in SETUP and the 64-bit PTP
clock identity, so the PTP grandmasterIdentity always matches the session's
advertised ClockID.

**Multi-homed hosts**: `--if` selects the bind address for every socket
(RTSP, RTP data/control, PTP); `--publish-ip` overrides the address we
advertise in `timingPeerInfo`/SETPEERS when the reachable address differs
from the bound one (Docker bridge, NAT). Default advertised address: the
bind address, else the RTSP socket's local address.

## 3a. Device passwords and the error contract

A receiver with "Require Password" enabled advertises `pw=true` in its mDNS
TXT. What that password means depends on the protocol:

- **RAOP** — classic RTSP Digest (RFC 2069 shape, realm `raop`, username
  `iTunes`; `AirPlay` for any other realm). libraop discovers the challenge on
  a probe ANNOUNCE and then signs every request. The password is handed to
  `raopcl_create()` whenever `--password` is non-empty: the `pw` flag only says
  the device advertises one, and the digest is only used if the device actually
  challenges.
- **AirPlay 2** — there is no agreed mechanism. Reference receivers substitute
  the password for the fixed `3939` transient SRP secret, and others disable
  transient pairing entirely once a password is set, expecting full HomeKit
  pairing (`--auth` credentials) instead. Real HomePods additionally answer
  `401` on the session SETUP after a handshake that itself succeeded.

Because the receiver decides, the native flow is self-selecting
(`ap2_native_pair()`). Without `--password` it is exactly one leg and unchanged:
credentials ⇒ pair-verify, otherwise transient pairing with the fixed PIN. With
`--password`:

1. transient pair-setup using the password as the SRP secret;
2. if that is *rejected* (non-200 on a pair POST, or a TLV error), retry on a
   fresh connection — with `--auth` credentials that is pair-verify, without
   them it is transient pairing with the fixed PIN, which recovers the case of
   a password configured on a device that does not require one.

Each leg needs its own connection: a receiver that rejected a pairing attempt
keeps its state machine wedged on that socket. A leg that dies on the wire
(rather than being rejected) ends the attempt — there is nothing to retry.
A leg refused with TLV error 3 (backoff) or 7 (busy) judged no secret: the
attempt ends right there as `pairing_refused`, not `auth_failed`. The fixed-PIN
fallback is the exception: the password leg before it was already rejected, so
a refusal there still ends as `auth_failed`.

**Diagnostics.** Every non-200 on the native path (`/info`, pair-setup,
pair-verify, session SETUP, stream SETUP) is logged at error level as the
status line, all headers and a bounded hex dump of the body
(`ap2_io_format_response_dump()`), which is what tells whether a receiver's
`401` carries a `WWW-Authenticate` challenge and what its TLV/plist body says.

**Error contract.** Before the human-readable `[ERROR]` line, a connect/auth
failure or a rejected transport command emits exactly one machine-readable line
on stderr that Music Assistant parses:

```
[STATUS] error code=<slug> http=<int> detail="<single line>"
```

| slug | meaning |
|---|---|
| `auth_required` | a password is needed and none was supplied: reported before connecting when the TXT says so (and no credentials are stored), and on a `401`/`403` from a device we presented no password to |
| `auth_failed` | the password we did present was rejected, on any exchange |
| `pairing_refused` | the receiver turned HAP pairing away for now (TLV error 3 backoff or 7 busy), so no secret was judged |
| `connect_failed` | every other connect-path failure, including the local session-engine and command-pipe setup that runs before `[STATUS] connected` |
| `start_failed` | `ACTION=START` scheduled no instant, so no `[STATUS] started` follows and no content may be mapped onto one |
| `flush_failed` | `ACTION=FLUSH` was rejected, so no `[STATUS] flushed` follows |
| `standby_failed` | `ACTION=STANDBY` was rejected, or there was no live session to park |
| `play_failed` | `ACTION=PLAY` was rejected by the transport, or the resolved protocol had no client to resume; the status stays where it was either way |
| `pause_failed` | `ACTION=PAUSE` was rejected by the transport; `[STATUS] paused` still follows, because sends stop regardless |
| `stop_failed` | `ACTION=STOP` found no client to stop; `[STATUS] stopped` still follows, because the caller treats STOP as terminal |
| `announce_failed` | `ACTION=ANNOUNCE` armed nothing (no playing session, or an unusable clip file), so no announce status lines follow (§6a) |
| `replace_failed` | `ACTION=REPLACE` changed nothing, so no `[STATUS] replaced` follows and the audio written after it plays behind the audio it was meant to replace (§6b) |

The connect/auth slugs are terminal — the process exits. The command slugs are
not: the connection survives and the caller decides whether to retry or fall
back. `start_failed` and `flush_failed` exist so a caller can abort the pending
ack wait immediately instead of waiting out a timeout that also means "a binary
too old to ack at all"; a withheld join ack makes that wait seconds long. The
rest answer commands that have no ack of their own to withhold, so without them
a command that reached nothing is indistinguishable from one that worked.

`http` is the most informative HTTP status seen, `0` when none applies (a
TLV-level rejection is an HTTP 200). The detail is squeezed onto one line and
its double quotes replaced, so the shape holds for device-supplied text.

## 4. PTP engine

AirPlay receivers run a gPTP dialect, and the sender is the session's timing
authority. The engine (`ap2_ptp.c`) implements:

- **gPTP framing** — `majorSdoId=1` in the first byte. Receivers discard
  plain IEEE-1588 (`majorSdoId=0`) messages outright; this single bit is the
  difference between being a clock and being invisible.
- **The iOS grandmaster dataset** — priority1 128, clockClass 6 (GPS-locked),
  accuracy 0x21 (100 ns), variance 0x436A, timeSource GPS (matching captured
  iOS senders). It must out-rank the receivers' own datasets (Sonos announces
  248/248/0xFE) or the session anchor is not honored.
- **Two-step Sync/Follow_Up** every 125 ms and Announce every 1 s, **unicast**
  on UDP 319/320 to every timing peer — Apple receivers consume the session
  clock as unicast PTP and never join an open multicast election. The engine
  joins the multicast group (224.0.1.129) for receiving only and never transmits
  to it, so it stays silent while it has no timing peers (an idle
  `--ptp-daemon`). The in-process engine starts with the receiver as its only
  peer until SETPEERS fills in the list.
- **Peer kick** — a change of the peer list (SETPEERS, the daemon's
  registrations) or a daemon `K` sends Announce and Sync at once, plus one
  extra Announce 150 ms later. Receivers such as Sonos, Samsung and WiiM
  qualify our clock only after two Announces that arrive once they have the
  peer list; without the extra one they wait ~1 s for the next periodic
  Announce before they start probing.
- **Unicast negotiation** — REQUEST_UNICAST_TRANSMISSION Signaling TLVs from
  receivers are answered with GRANT TLVs (Apple receivers request unicast
  Announce/Sync/Delay_Resp this way).
- **Delay_Resp** (E2E, used by Sonos) and **Pdelay_Resp + Follow_Up** (peer
  delay) responders, unicast to the requester.
- **Hold-grandmaster** — full BMCA and slave machinery exist (announce
  parsing, dataset comparison, offset tracking (`ap2_ptp_offset.c`, shared
  with followed receivers: it follows the least delayed Syncs, since over
  Wi-Fi a Sync is often tens of ms late), 3 s peer-silence reversion), but by
  default the engine records a competing
  Announce without surrendering the timeline. Receivers only follow masters
  from the SETPEERS timing-peer list — i.e. us — so giving up the timeline
  mutes them. The BMCA/slave path remains for diagnostics and the synthetic
  harness.

## 5. Shared clock daemon (multi-room)

Only one process per host can bind UDP 319/320, and one sync group needs one
grandmaster — but MA spawns one cliairplay per device. The split
(`ap2_ptp_shm.c`, mirroring nqptp's shape but sender-side):

- **`cliairplay --ptp-daemon`** — runs *only* the PTP engine: binds 319/320
  once (privileged: root or `CAP_NET_BIND_SERVICE`; exits with code 2 when it
  cannot bind), publishes the elected clock to POSIX shm `/cliairplay-ptp`
  and serves the control channel until SIGINT/SIGTERM. The shm sample carries
  the master clock ID and the local→master offset on the shared host clock
  (`host_clock.h`: the raw monotonic clock plus `--clock-offset-ns`, or
  CLOCK_REALTIME without it), in a version-stamped, lock-free double buffer
  (writer fills `main`, barrier, copies to `secondary`; readers accept a
  snapshot only when both halves match byte-for-byte).
- **Control channel** — localhost UDP `127.0.0.1:9010` (deliberately not
  nqptp's 9000, so a real nqptp serving receivers on the same host cannot
  collide): `R <ip>` register receiver, `U <ip>` unregister, `?` liveness
  probe, `Q <ip>` query the receiver's clock-exchange streak (§6, clock
  readiness); nqptp's `T`/`B`/`E`/`P` are accepted, with `T` treated as an
  additive register (each stream registers its own receiver; the daemon
  aggregates). This is not nqptp's interface: shairport-sync's messages
  start with its interface name and are served on 9000 instead (§5a).
  Registrations carry the stream's pid (`pid=<n>`) and the daemon drops them
  once that pid is gone, so a stream the server kills without a clean
  teardown does not keep its receiver in the peer set; freed slots are
  reused.
- **Streams with `--ptp-shared`** — probe the daemon, attach the shm
  read-only, register their receiver IP, and use the published clock for the
  SETUP `timingPeerInfo.ClockID` and the realtime sync packets — without
  binding 319/320 or running an engine. With no live daemon the stream runs
  the in-process engine, byte-for-byte the single-device path.
- **Followed receivers** — the exception to "the sender owns the timeline".
  Every receiver is served our clock, so a sync group plays on one timeline.
  A followed receiver plays at the rate of its own clock instead (a HomePod
  measured 3–7 ppm slow, wandering) and drifts out of its group, so following
  is only the way out for a HomePod or HomeView that would otherwise stay
  silent. `ap2_follow_policy()` gives a HomePod on HomePod OS 27 or newer
  (`model=`/`am=AudioAccessory*`, `osvers`>=27, the only firmware following
  was measured on) and a HomeView on OS 27 or newer (`HomeAccessory*`) the
  **fallback**: when it leaves our clock unanswered for the stall window
  (§6), the session switches to following it and logs its model and OS
  version. `CLIAIRPLAY_PTP_FOLLOW=0|1` overrides for every
  receiver: `0` never follows, the fallback included, and `1` follows from
  connect. The stream registers the receiver as followed with
  `ap2_ptp_follow_receiver()`: directly on the in-process engine, and on the
  daemon by registering again as `R <ip> F`, without waiting for the ack so
  the audio loop never blocks. For a followed receiver the engine records the
  grandmasterIdentity from its Announce, folds the local->peer offset from
  the unicast two-step Sync/Follow_Up it sends once we stop offering our
  clock (~8 Hz), counts those Syncs toward its exchange streak (clock
  readiness), and never sends it our Announce/Sync; it stays grandmaster for
  every other peer. The daemon publishes up to sixty-four followed clocks in
  the shm sample (layout v4, one per timing peer); a stream picks the entry
  for its own registered receiver, so
  `ap2_ptp_master_clock_id()`/`ap2_ptp_master_now_ns()` and with them the
  realtime sync packets and the START anchor (shifted from the
  host clock into the followed timeline) are per receiver. They answer
  in our clock until the followed clock has locked, so on a switch
  mid-session the timeline's clock changes under a running stream: the next
  sync packet freezes the anchor line (§6) afresh in the new clock. The
  session SETUP and SETPEERSX still name our clock (the receiver has not
  announced yet); measured not to matter. A followed clock silent for 60 s is
  dropped.
- **Receivers that keep their own grandmaster** — a receiver that takes our
  clock announces a grandmaster of its own only in the first moments of a
  session (three Announces within ~0.4 s). One that still does 5 s later
  within one probe streak measures our clock without taking it, and plays on
  its own clock or stays silent. The engine logs that once per streak
  (`Receiver <ip> probes our clock ... but keeps announcing its own
  grandmaster`); nothing acts on it.

## 5a. NQPTP compatibility (`--nqptp-compat`)

shairport-sync follows its sender's clock through nqptp, which needs 319/320
too. With `--nqptp-compat` the daemon serves nqptp's client interface itself
(`ap2_nqptp.c`, SMI version 11). Off by default.

- **Interface**: `"<smi> T [<ip> ...]"` / `B` / `E` / `P` datagrams to
  `localhost:9000` (v4 and v6); the clock is the shm object `<smi>`
  (`struct ap2_nqptp_smi`), created on first use.
- **Following**: `T <ip>` adds an ownerless followed registration for the
  first ip, so the engine follows it like a §5 followed receiver and never
  serves it our grandmaster. It is released `AP2_NQPTP_STOP_GRACE_NS` after a
  stop (`E`, or `T` without `B`), since a Mac may also be one of our speakers;
  `B` re-follows. A client that dies while playing says neither, so its sender
  is also released `AP2_NQPTP_LOST_NS` after it was last heard.
  IPv6 senders read "no clock".
- **Clock domain**: clients read the raw clock, the engine runs on the host
  clock, so `--clock-offset-ns` is required. `ap2_nqptp_to_client_clock()`
  converts back, undoing the offset and any `--clock-rate-ppb`.
  `master_clock_start_time` is the first offset sample of the sender, kept
  when its grandmaster changes: shairport-sync plays nothing for the first
  400 ms of a clock. `clock_change_offset` is old − new offset, per client.
  A sender whose clock stands still (an iPhone, some 30 s into a pause: its
  Syncs go on with one and the same time) reads "no clock".
- **Lifecycle**: clients map their object once, so an existing object is
  reused, never replaced, and is left in place ("no clock") on exit. New
  objects are renamed into place, never visible before full size.
- **Exit code 3**: UDP 9000 is taken (a real nqptp).

## 6. Timing and the start contract

**Contract: cmdpipe `START_UNIX_MS=T` means the first sample is AUDIBLE at
exactly T on every streaming protocol.** Legacy RAOP, RAOP-compatible AirPlay 2,
and native AirPlay 2 members are handed the same T, then align by construction.
The first `ACTION=START` begins the session; a `START` after an `ACTION=FLUSH`
re-anchors the same live stream (§10) with no reconnect and no crypto/sequence
reset. On the splice timeline — the default for every native session — the
frozen anchor line below is not re-based at all: it stays exactly where the
first START put it, and the commanded instant is expressed as a pad of encoded
silence up to it (§10). A lapsed line, a deny-listed receiver and the RAOP
paths re-base instead, and their first packet carries a fresh restart marker
and sync announcement for the new timeline. On the RAOP paths that timeline
starts at or above the previous FLUSH's RTP line: the build patches libraop
(`patches/`) to move its RTP timestamps up when the commanded start would land
below it, so a receiver that drops everything below the line (shairport-sync)
keeps the start of the new audio. The caller can gate
the command on the one-shot `[STATUS] audio buffered_ms=` line — emitted once a
complete transport packet is buffered (or the final short packet reaches EOF),
and re-armed by each FLUSH — so it commits a start only after the feed is ready.
The contract is VERIFIED: a feasible T is scheduled exactly; a T of 0 or one
the transport cannot honor is corrected FORWARD to the earliest feasible
instant plus one lead of retry slack (the feasibility floor moves with the
wall clock), and the `[STATUS] started requested_unix_ms= at_unix_ms=` ack
always reports the true scheduled instant — the caller compares the two, logs
corrections, and re-aligns a group by re-STARTing every member at the largest
reported instant. The minimum lead (250 ms; 200 ms on RAOP) covers only the
commit round-trips since the connection and the feed are already up. One start
acks late by design: a `START_JOIN=1` first START onto a cold receiver clock
WITHHOLDS its ack until the clock verification below resolves, so the instant
it reports is one the receiver can actually seat. Exactly one ack still leaves
per START — every way the verification can end emits it, including the
outcomes that leave the anchor exactly where it was committed.

**Receiver clock readiness (clock-verified anchors).** A commanded start is
only audible on time if the receiver's PTP servo can seat it: a third-party
receiver seats its render position once, with whatever clock state it has at
the anchor instant, and keeps that seat for the whole session (measured on a
rejoining Sonos pair as a permanent echo), while Apple receivers converge a
still-settling servo onto the line. The timing engine (in-process or daemon)
tracks each receiver's **probe streak** — the uninterrupted run of
Delay_Req/Pdelay_Req received from that IP, reset by a 3 s gap — and the
daemon answers `Q <ip>` with the streak ages. Readiness = streak start
+ 1.25 s, with Apple models also granted the observed fast bound (third
exchange + 250 ms). A Sonos Port and a SYMFONISK Bookshelf seat right from
about 1.5 s after their first probe and about 1 ms late at 1.25 s, so the
caller plans its anchor with a lead past readiness (Music Assistant: 0.5 s).

**Probing starts at CONNECT, not at the anchor announce.** A receiver begins
sending Delay_Req shortly after the session connects, on its own schedule,
with no anchor ever announced and no START ever sent: once it has the peer list
it waits for the two Announces of the peer kick (section 4) — measured on a
Samsung Music Frame (HW-LS60D), a WiiM Pro, a Sonos Port and a SYMFONISK
Bookshelf: SETPEERS at T+0.00, first Delay_Req at T+0.27-0.31, then probes
through pure idle. An anchor announce or a START does not accelerate it. That
makes readiness measurable BEFORE the first start, which is what
`[STATUS] clock_ready` reports (below) — a caller that waits for it never has to
guess a join headroom. Readiness is a property of the device (~0.3 s to the
first probe plus the 1.25 s lock window ≈ 1.55 s after connect), so any fixed
headroom is either too short to catch a probe or needlessly slow. Enforcement,
for callers that start before readiness anyway:

- **At commit**, a live streak folds readiness into the feasibility floor,
  so an anchor before readiness is corrected forward through the normal
  started-ack contract (which group starts re-converge from as usual).
- **After a cold commit** (no live streak yet — a start committed within about
  a second of connecting has nothing to measure, so commit-time enforcement is
  impossible), the audio loop keeps verifying while the pacing gate still
  holds every frame. Once the streak appears, an anchor at or beyond
  readiness logs `[STATUS] clock_verified margin_ms=`. One short of it is
  handled by START intent: a `START_JOIN=1` start (a late joiner that must
  land on the group's already-live timeline — the permanent-echo case) is
  moved forward pre-send onto the readiness instant exactly — this correction
  commits nothing back to the caller, so it carries none of the round-trip
  slack the commit-path corrections do, and every millisecond of lead is
  content the join would otherwise have to give up — as a fresh announce over
  an idle pipeline, the clean session-start shape. Every frame is still held
  by the pacing gate, so the move costs nothing already on the wire.

  **Who absorbs the move depends on whether the ack has gone out**, and the
  two are mutually exclusive by construction:

  - **Ack withheld** (a join committed through the FIRST START, the cold-clock
    case). No ack was sent, so nothing downstream is mapped yet: the
    verification emits `[STATUS] started` itself, carrying the corrected
    instant, and the caller maps its content straight onto it. **No content is
    cut** — cutting on top of a mapping made against the same correction would
    advance the content twice and put the joiner EARLY by exactly the cut.
  - **Ack already out** (a join re-anchored through a warm `START` after a
    `FLUSH`). The caller mapped its content to the acked instant, so the
    correction is absorbed here instead: the report `[STATUS] anchor_corrected
    requested_unix_ms= from_unix_ms= at_unix_ms= content_cut_ms=` rides it and
    the caller only re-bases its reported position by the cut — no re-join, no
    other action. **The queued content is advanced by the same amount**, so
    the first retained sample lands exactly where the group timeline schedules
    it and the member joins in sync immediately.

  The cut is taken off the queued input **above** the pacing
  gate — discarded bytes never reach the wire, so the whole quiet stretch the
  correction opens drains them instead of only the last window before the
  anchor — and nothing is sent until the debt is settled. What was ACTUALLY
  taken is then reported on its own line, `[STATUS] content_cut requested_ms=
  cut_ms= cut_bytes= drain_ms=`: the `anchor_corrected` figure is arithmetic
  on two instants, computed before a byte is examined, so only this one can
  confirm it. `cut_ms` falls short of `requested_ms` when the input ran out
  inside the cut, or when a commit superseded the corrected timeline with the
  debt still outstanding — which is logged loudly wherever it happens.
  A group/solo ORIGIN start only logs the shortfall — its receivers
  self-seat a fresh session within ~20 ms, and moving one member of a group
  origin desyncs the group (ear-confirmed). Anchors without runway to act
  (solo starts at the minimum lead) are never armed — and never withhold an
  ack, since nothing would be left to emit it — and a window that
  closes without a probe leaves the anchor standing, logged unverified —
  the legacy behavior. Those terminal outcomes still emit a withheld ack, at
  the instant that stands: the window is bounded by the anchor itself (the
  verification goes terminal once it can no longer act before it), so the
  caller never waits on a timeout of its own. A commit, flush or park that
  disarms the verification mid-flight releases the ack the same way.

**Readiness pushed from connect.** Because probing starts at connect, the
binary reports what it measures instead of leaving the caller to guess:

```
[STATUS] clock_ready mode=<ptp|ntp> state=<cold|probing|ready|stalled> streak_ms=<u64> exchanges=<u32> ready_in_ms=<u64> ready_at_unix_ms=<u64>
```

- `mode` is the **effective** timing, not the route intent: a PTP session that
  fell back to the NTP responder because 319/320 could not be bound reports
  `ntp`, which tells the caller readiness is not measurable here and it must
  not wait for it. Legacy RAOP reports `ntp` too.
- `state=cold` — no probe recorded yet. `ready_in_ms`/`ready_at_unix_ms` are 0
  and mean nothing; ignore them. A receiver past the engine's peer limit
  (`PTP_MAX_PEERS`, 64) gets no unicast timing and stays cold forever, so a
  caller waiting on readiness needs its own timeout for that case.
- `state=probing` — a live streak; `ready_at_unix_ms` is the projected
  readiness instant to plan the anchor against.
- `state=ready` — the projection has passed.
- `state=stalled` — 5 s with nothing to measure (`AP2_CLOCK_STALL_MS`, over four
  times the 1.078 s first-probe latency measured above, so a merely slow
  receiver cannot trip it), counted from the last streak actually seen and only
  from connect while none ever has been. The receiver is not slaved to our
  clock: it can seat no render position and renders **silence** however cleanly
  the audio paces and however healthy the session looks — measured on a HomePod
  pair that established, paced and answered every keepalive with a 200 without
  one Delay_Req ever arriving. Measuring from the last streak rather than from
  connect alone is what keeps a single lost `Q` round-trip — which empties the
  snapshot exactly as a departed receiver does — from reading as a stall on a
  healthy session. What it does not do is make a mid-session clock loss
  reportable as it happens: nothing samples readiness between the first
  `state=ready` and the next `FLUSH` or `START`, and that re-arm restarts the
  window, so a receiver that went quiet mid-stream surfaces as stalled only once
  the new cycle has run its own 5 s without a streak. That mark is stamped by
  the snapshot poller, on the same round it refreshes the snapshot, precisely
  because the reporting stops there: for most of a session nothing else is
  watching, and a mark left to age with the reporting would make the first
  reading after a re-arm read stale. Only a PTP session can stall; `mode=ntp`
  stays cold. A receiver with the follow fallback (§5) is not reported stalled
  at that point: the session switches to the receiver's own clock and reads
  `cold` while that clock gets a window of its own, so `stalled` there means
  the receiver answered neither clock for two windows. Shairport Sync
  (`model=`/`am=ShairportSync`) cannot stall either:
  its nqptp follows Sync/Follow_Up but never sends a Delay_Req (it sends only
  two Announce messages per new clock), so it has no streak to lose. Its streak
  is counted from connect instead, when our clock reaches it. Its stream SETUP
  resets nqptp's record of our clock, which then needs a fresh Announce;
  mastership starts at the next Follow_Up, and Shairport Sync renders once it
  is 400 ms old (shairport-sync `rtp.c`, nqptp `handle_follow_up`). Our
  SETPEERS kick sends both just before connect, so readiness is projected
  0.8 s after connect (400 ms plus room for the kick's engine cycle and the
  receiver's own start-up), which keeps the commit floor and verification
  consistent.
  `ready_in_ms`/`ready_at_unix_ms` are 0 and mean nothing, as while cold.
- `streak_ms`/`exchanges` are the streak's first-probe age and probe count,
  the same two numbers the commit-time floor logs, so field reports compare
  directly.

The first line is emitted immediately after `[STATUS] connected`,
unconditionally and whatever the state, so a caller can always distinguish
"not ready yet" from "this binary will never tell me". After that only a
material change is reported — the state, or the projected instant a caller
would plan against moving more than 50 ms from the one last reported; the
exchange count rides along as telemetry but never triggers a line by itself —
sampled at most every 250 ms, ending at the first `state=ready`. The 50 ms is
the projection's own jitter: it is arithmetic on two live readings, so it
wobbles by a millisecond or two (two clocks each truncated to milliseconds),
and comparing exactly would report that wobble as news every sample. Measuring
against the last line sent rather than the last sample keeps a slow drift from
hiding under the tolerance forever. `state=stalled` does NOT end the reporting
(a receiver that begins probing late still reports `probing` and then `ready`)
but does log the diagnosis once, on the way in. `FLUSH` and `START` re-arm it
for the next cycle, comparison baseline included, so the first line of a cycle
is judged against nothing the previous one left behind. The projection is
recomputed per emission and never cached. In shared-daemon mode the snapshot
comes from the poller thread, started at connect, because the daemon's `Q`
round-trip blocks and the audio loop must never make it inline. Its ages are
carried forward to the moment it is read, so a snapshot up to a poll round old
projects the same instant as a fresh query. The in-process engine is queried
directly under its own lock.

**Downstream render-latency is informational, not applied.** A receiver whose
audible output sits behind an external pipeline reports that delay in its
stream-SETUP reply as `arrivalToRenderLatencyMs` (Apple TV: ~100 ms for its
decode + HDMI + TV chain; Sonos omits the key). The value is parsed for
information only and surfaced to the caller on the `[STATUS]` line
(`device_render_ms=`); it is **not** added to the schedule. Receivers already
self-compensate their own render latency, so applying the reported value
over-compensates and makes those devices play early. Real downstream latency
(a TV, AV receiver, or amplifier behind the device) is per-household and
belongs in the caller's manual per-player latency adjustment, not in the
anchor.

Per path:

- **RAOP / RAOP-compat** — raopcl renders a frame one latency after its
  frame-clock position, so the timeline is started one lead early:
  `raopcl_start_at(T_ntp − latency)`.
- **Native AP2, PTP realtime** — a **frozen anchor line**: at `start_at` the
  rtp↔wall mapping is fixed once — `wall0 = T_ns − latency_ms` (audible =
  frame-clock position, so the line starts one lead early) and
  `pos0 = samples(T) + rtp_offset` — and every subsequent time announce
  extrapolates along that line. Re-deriving the anchor from the send head
  per packet makes consecutive anchors disagree (the head races ahead during
  buffer fill), and each inconsistent re-anchor makes the receiver re-seat
  its timeline and drop its buffer. The line holds in the clock it was frozen
  in: when the timeline moves to another clock (a followed receiver's clock
  locking mid-session, §5), the same schedule is frozen afresh in that clock
  and announced the way a stream start is (first-sync header, RTP marker). A
  time announce is sent **immediately**
  at `start_at` (a receiver that sees no announce shortly after RECORD can
  abandon the stream), then coupled to the audio send.
- **Native AP2, NTP realtime** — owntone-style 20-byte sync packets
  (`0x90d4` first / `0x80d4`) on the clock the timing responder answers with
  (libraop's `raopcl_get_ntp`). Each announces the frame the line makes
  audible 11025 frames after the packet's NTP time — `samples(t) +
  rtp_offset + 11025`, the offset the `0x0007` flag makes receivers add — so
  it holds the same line as the PTP anchor at any queue depth; bytes 16–19
  carry the send head. Receivers read 16–19 less 4–7 as their latency, so
  the announced frame never passes the head: while the head trails it
  (catching up after a stall) a periodic packet waits, and a first packet
  announces the head itself at its own, earlier instant on the line.
  Receivers map those NTP times onto their own clock through the offset they
  measure against the timing responder, so the start is only as accurate as
  that offset. Measured on a HomePod: the start lands where PTP's does on
  average and scatters a few ms per session. The first exchange sets the
  offset, so a first reply that Wi-Fi delays by D leaves the start about D/2
  late until the offset settles, over tens of seconds (90 ms → ~45 ms).

PTP sync packets are the 28-byte form (`0x90d7`/`0x80d7`): current RTP
timestamp, master-timebase nanoseconds, rendering position, and our PTP clock
identity — receivers slaved to that clock place the anchor precisely.

**Pacing** (realtime): frames are released against the **anchor deadline**,
capped to the receiver's buffer. Frame f is audible at its frame-clock
position, so its deadline is f itself; a frame delivered more than the
receiver's `latencyMax` early overflows the buffer and is dropped. Release
therefore runs up to `window` ahead of the deadline — the device-reported
window less a 250 ms margin when known, else 1.75 s (inside every AirPlay
receiver's standard 2 s, the same assumption our own stream SETUP proposes as
`latencyMax` 88200 frames) — which fills the receiver's buffer before a
scheduled start no matter how far ahead T lies. That 1.75 s is only a
stand-in for a window the receiver never reported, so it bounds the compiled
default but not an explicit `--latency`: a renderer that starves below its
real buffer needs a depth the assumption cannot express (an Edifier MS50A
stays silent until 2500 ms, matching the 2250 ms it declares as its RAOP
latency). A reported window still clamps, and with none reported the flag is
bounded at 3000 ms so an unreviewed value cannot outrun the EOF drain budget
(§10).

**Per-process timeline offsets**: streams in one group share T, and with
identical RTP positions two sessions from one host are wire-identical twins
(same clock ID, anchor tuple, SSRC). Sonos household stream tracking then
cross-wires them and the stricter device goes silent. Each process therefore
offsets its on-wire RTP timeline (and sequence numbers) by a pid-derived
constant; the anchor line carries the same offset, so the audible schedule is
untouched. The offset is set when the client is created, so the metadata and
progress sent before the first `START` already carry the stream's timeline.

**Lead**: the anchor→render lead is a fixed 2000 ms request (the
AirPlay-standard 2 s) with no external knob, clamped into the device-reported
`latencyMin..latencyMax` from stream SETUP. `--latency` sets the queue depth
instead (above), bounded at 3000 ms — an unreported window leaves nothing to
clamp an override, and a depth past the EOF drain budget (§10) would have
`[STATUS] eof` arrive while the receiver is still playing what it holds. The
effective lead, the depth and the raw window are surfaced on stdout
(`[STATUS] latency lead_ms=... device_min_frames=... device_max_frames=... device_render_ms=... warm_lead_ms=...`)
so the caller plans group starts from device reality. The SETUP echo of the
window is receiver-optional (Sonos omits it — then the 1.75 s default
applies); parsing `audioLatencies` from GET /info is an open item.

## 6a. Announcements (ANNOUNCE)

A short clip (doorbell, TTS) is mixed **inside the binary** over the music at
the frame-pull point, with the music ducked under it, so the group timeline is
untouched — announcement frames are ordinary content frames on the existing
anchor, the duck is gapless, and elapsed reporting never notices. The caller
pre-renders the clip to **exactly the session's stdin PCM format** (raw,
headerless) into a local file and commands:

```
ANNOUNCE_FILE=/tmp/<player>-announce.pcm
ANNOUNCE_AT_UNIX_MS=<T>       # unix epoch ms; 0 = earliest feasible
ANNOUNCE_DUCK_DB=-12          # music gain during the clip (dB, <= 0; <= -60 mutes)
ACTION=ANNOUNCE
```

**Mapping contract.** T maps onto the flow's audible timeline the same way a
START does: when the chunk being assembled covers T, mixing begins at the
exact frame offset within it; a T of 0 or one already behind the earliest
unsent frame starts at that frame instead. The clip is never entered mid-way —
it always plays from its first byte at the (possibly corrected) instant, and
`[STATUS] announce_started at_unix_ms= duration_ms=` reports the true audible
instant of its first sample once that sample is committed into an outgoing
chunk. The music gain ramps 1.0 → duck over 200 ms from the clip's first
sample, holds for the clip, and ramps back over 200 ms after its last sample;
`[STATUS] announce_done` follows once that tail is mixed out. Mixing happens
on the finalized PCM chunk right before encoding, so splice pad silence under
a starving feed is simply part of the bed, and on the splice timeline a clip
outlives its input: the post-EOF silence keepalive keeps carrying it.

**Cancellation.** Anything that invalidates the timeline the clip was mapped
onto cancels it with `[STATUS] announce_done cancelled=1`: FLUSH, a new START,
PAUSE, STANDBY, STOP and teardown, plus end-of-input on the paths that have no
silence keepalive to carry the clip (legacy RAOP, deny-listed receivers). A
new ANNOUNCE while one is active replaces it the same way — the recovery path
for a clip left armed by a caller restart. Arming requires an anchored,
playing session and a readable, non-empty clip file; anything else is one
non-terminal `announce_failed` error (§3a) and the caller falls back to its
generic interrupt-and-restore flow.

## 6b. Replacing audio that was written ahead (REPLACE)

A caller that writes its audio seconds ahead of the audible position can take
back the part of it that was not sent to the receiver yet and write other
audio in its place: an announcement mixed into the music, or other tracks
coming up. Music Assistant's Sendspin bridge does, because a Sendspin group
replaces audio it already sent from a timestamp on and every member has to
take that.

```
REPLACE_TAIL_BYTES=<n>      # audio to take back, counted back from the end of what was written
REPLACE_WRITTEN_BYTES=<n>   # all bytes written to stdin since the process started, that tail included
ACTION=REPLACE
```

**Contract.** Both counts are whole frames. The first byte written to stdin
after the command is the first byte of the replaced span, and plays where the
first byte of the tail would have played. Only the input queue is touched:
nothing is sent to the receiver, the timeline is not re-anchored, and every
route (legacy RAOP, RAOP-compatible AirPlay 2, native realtime and buffered)
behaves the same.

**Ordering.** The command pipe and stdin are separate, so the binary can see
the command before or after the audio around it. The total settles it: the
session engine counts every byte it takes off stdin, also the ones a `FLUSH`
drains, so `REPLACE_WRITTEN_BYTES` tells which bytes were written before the
command. Bytes of the tail that are still on their way in (in the pipe, in the
caller's write buffer) are discarded as they arrive. Audio written after the
command that was read already stays, and the tail is cut out in front of it.
The caller therefore neither holds its writes back nor waits for the answer.
The command does have to be handled before any audio written after it is
taken off the queue for sending: seconds for a caller that writes seconds
ahead, about one packet when the queue is nearly empty.
A replacement keeps one of four slots until everything it discards has
arrived. A later one that starts at or before it takes its place; one that
starts behind it needs a slot of its own.

**A cut that comes late.** Audio that was read from the queue for sending
cannot be taken back. How far ahead of the audible position that is depends on
the route:

| Route | Sent ahead of the audible position |
|---|---|
| Legacy RAOP, RAOP-compatible AirPlay 2 | the lead plus the 250 ms libraop adds to it: 2250 ms by default |
| Native realtime | the pacing depth: 600 ms, or `--latency`, capped by a reported window (§6) |
| Native buffered | the pacing window: the reported window less 250 ms, 1750 ms when none is reported, or a deeper `--latency` (§9) |

A tail that reaches into it is replaced from the first frame that was not sent
yet. The late part plays as it was written, and the binary discards the same
amount from the head of the audio that follows, so that audio keeps its place
on the timeline.

**Answer.** Exactly one per `ACTION=REPLACE`:

```
[STATUS] replaced requested_bytes=<n> late_bytes=<n> [head_unix_ms=<ms>]
```

`late_bytes` is how far behind the start of the tail the replacement starts
(0 when all of the tail was replaced), which is how much is discarded from the
head of the audio written next. It is the part of the tail that had been sent
already, plus what an earlier late replacement still had to discard when the
caller replaces again before it wrote that much.

`head_unix_ms` is optional: it is left out while the stream is not playing and
on RAOP until a chunk went out after a re-anchor. It is the audible instant of
the first frame that was not sent yet, the earliest point a replacement can
start at. It is read after the cut was made, so it can be up to one chunk later
than the point the replacement really starts at: an upper bound, the safe side
for a caller that aims its next cut by it.

A corrected join (§6) that still has content to cut, in the first second of a
native join on a cold clock, takes it off the start of a replacement aimed
before the head as well. `late_bytes` leaves that out; `head_unix_ms` is the
corrected head already.

The command is refused with one non-terminal `replace_failed` error (§3a) and
changes nothing when there is no live session, the input is closed, the counts
are not a tail of whole frames, more is said to be on its way in than the
input queue holds, audio written after the command was taken off the queue
before the command was handled, or all slots are taken.

**What it leaves alone.** An announcement clip (§6a) is mixed at the send
point on the audible timeline, so it plays on over whatever audio comes out of
the queue. A paused or parked stream, and one that has not started yet, can
have its queue replaced; nothing moves. A `FLUSH` empties the queue and drops
a replacement that was still pending. Silence the caller wrote is cut like any
other audio; the silence the binary sends by itself (§10) never comes from the
queue. After the input closed nothing can follow the tail, so the command is
refused.

**What the caller does.**

1. Count the bytes it hands to stdin, from the start of the process and never
   reset, and keep its own write position on its timeline.
2. To replace its audio from a point before that write position: drop what it
   has not written yet from that point on, send the command with the distance
   from the point to the write position as the tail and the byte count, and
   move its write position back to the point, all before it writes again.
3. Keep writing. It does not wait for the answer.
4. Treat `replace_failed`, or no answer within a couple of seconds (a binary
   without the command ignores it silently), as audio that now plays late by
   the tail, and re-anchor the stream with a `FLUSH` and a `START`.
5. Aim replacements beyond the delivery head: the audible position plus the
   depth of the route in the table above (`warm_lead_ms` on the
   `[STATUS] latency` line for native realtime) and a margin for the command's
   own travel. The head on the answer lets a caller check its aim.
6. Give every process its own command, with its own two counts, when one
   speaker set is fed by several.

## 7. Audio wire formats

AirPlay 2 audio is ALAC, 352 frames per packet, unless the caller asks for
AAC-LC (below), 1024 frames per packet. `audioFormat` codes:

| Code | Format |
|---|---|
| 0x40000 | ALAC 44100/16/2 |
| 0x100000 | ALAC 48000/16/2 |
| 0x80000 | ALAC 44100/24/2 |
| 0x200000 | ALAC 48000/24/2 |
| 0x400000 | AAC-LC 44100/2 |
| 0x800000 | AAC-LC 48000/2 |

24-bit input arrives as s32le and is truncated to packed s24 for the encoder
(`alac_ext.cpp` replaces libcodecs' encoder, whose 24-bit path is broken).
Hi-res rides the realtime stream.

**AAC-LC** (`--codec aac`, 256 kbit/s, raw access units without ADTS headers)
exists on the buffered stream (§9) only. A receiver is sent it when all of this
holds, and gets its ALAC stream otherwise:

- the session is stereo and native, with PTP timing;
- the `bufferStream` table in its `/info` lists AAC-LC at the session's rate;
- it qualifies for the buffered stream (§9), or is a HomePod
  (`AudioAccessory*`): those play AAC on it while their ALAC goes realtime. An
  Apple TV lists AAC there as well, but accepts the stream and stays silent.

`aac_enc.c` wraps FFmpeg's native encoder. It sits behind the mixing, so the
audio loop, announcements and pacing keep working in 352-frame chunks of PCM
and only the packets are 1024 frames long. The encoder's delay is one packet
(1024 frames), taken off in the RTP timestamp: a packet is stamped with the
audio it decodes to, so AAC and ALAC members of a group sound together. The
first packet of a stream is therefore stamped one packet before the anchor;
it primes the decoder. The encoder overlaps neighbouring packets, so it starts
afresh at every jump of the RTP head (every re-anchor makes one): nothing from
before a cut is left to come out after it. A held pause makes no jump and
continues the stream. At the end of the input the audio loop adds 70 ms of
silence, which brings the last of the audio out of the encoder.

It is for a link that is too slow for ALAC: measured on a HomePod and a Sonos
Port, ALAC of about 1 Mbit/s breaks up from 900 kbit/s down while AAC still
plays at 320. Random packet loss alone is no reason to pick it on a HomePod,
whose realtime ALAC stream recovers lost packets better than TCP does. AAC
packets are so few that TCP repairs repeated loss by timeout, so on Linux the
data connection sets `TCP_THIN_LINEAR_TIMEOUTS` to keep those from doubling.

**Realtime (type 96) packet**:
`[12B RTP header][ALAC ciphertext][16B Poly1305 tag][8B trailing nonce]` over
UDP. ChaCha20-Poly1305 with key = `shk`; nonce = 12 bytes, zero except the
2-byte RTP sequence number at offset 4 (native byte order, owntone-matching);
AAD = RTP header bytes 4..11 (timestamp + SSRC); the trailing 8 bytes are the
low nonce bytes so the receiver reconstructs it. SSRC is 0 for PTP sessions
(the stream is keyed by the PTP clock identity) and the `streamConnectionID`
for NTP sessions. Buffered (type 103) PTP streams instead carry the
`audioFormat` bit index in the SSRC's top byte (ALAC 48k/24-bit = `0x15000000`,
AAC-LC 44.1k = `0x16000000`).

**RAOP**: compressed ALAC by default; uncompressed when the device's `cn`
field lacks ALAC or `--raw` is given. Optional RSA-AES payload encryption
(`--encrypt`, when `et` contains 1).

**Volume** (all paths): `--volume 0-100` maps linear-in-dB onto -30..0 dB via
libraop's `raopcl_float_volume` — the AirPlay ecosystem convention (iOS,
shairport-sync, libraop all use this range), so a given slider position is
equally loud on every protocol path and matches other senders. 0 mutes
(-144 dB). The native flow sends it as `SET_PARAMETER volume:`; loudness
alignment against non-AirPlay ecosystems belongs in the caller's per-player
normalization, not in the protocol curve. `VOLUME_DB=<dB>` sets the dB value as
given instead (at or below -144 mutes, above 0 is 0): it hands a receiver back
the exact level it reported over DACP (`dmcp.device-volume`), which a whole
percent can miss by a step on the receiver's own scale.

## 8. MediaRemote (Apple TV now-playing)

tvOS draws its on-screen now-playing UI only from **MediaRemote** state, not
from the DMAP metadata that speakers consume over RTSP `SET_PARAMETER` (the
Apple TV 200-accepts that metadata but never renders it; the DMAP path stays,
because Sonos-class speakers require and consume it). Native Apple sessions
therefore additionally push MediaRemote now-playing, so an Apple TV
renders our stream the way it renders an iPhone sender. Maintaining that
session also keeps tvOS awake mid-stream: tvOS treats the MediaRemote
now-playing session, not raw RTP flow, as playback activity. The path is gated
to encrypted native sessions that are either pair-verified (Apple devices in
practice) or transient-paired with an Apple `model=`/`am=` (a HomePod whose
access is "Everyone on the same network" pairs transiently — measured on
HomePod OS 27 — and delivers its Siri / touch-surface commands only on the
reverse event channel this path services). Transient third-party receivers
neither need nor render it. `CLIAIRPLAY_MRP=0` disables the whole path
(diagnostic opt-out).

**HomePod iOS control discovery.** Native PTP session SETUP includes
`senderSupportsRelay=true` and `isMultiSelectAirPlay=true` for HomePod
(`AudioAccessory`) models when MediaRemote is enabled. This lets iOS discover
the native playback controls without a proxy or Companion service.
`CLIAIRPLAY_CONTROL_RELAY=0` disables the declaration. An Apple TV gets it with
a shared group UUID only (below); NTP sessions and other receiver models are
unchanged. Metadata, artwork, and pause/resume in Home
and Control Center were verified on a HomePod mini running OS 27.2, along with
multiroom playback combining a stereo pair and a single HomePod. The Home app
volume slider is not enabled by this declaration. Other OS releases and
long-run reliability remain unverified.

**One iOS entry per group.** SETUP names a `groupUUID`, repeated as
`airPlayGroupID` in DEVICE_INFO field 42. iOS lists receivers whose sessions
name different ones as separate now-playing entries, so a caller that plays to
several passes all of them the same `--group-uuid`. Measured with two HomePods
on OS 27.2.1 (2026-12-23): with a random UUID each, iOS listed them separately;
with a shared one, the lock screen and player showed a single entry named after
both ("Flur + Küche"). `sessionUUID` stayed random per connect and
`groupContainsGroupLeader` false in both cases.

iOS lists the HomePods of an Apple TV's home theater set through the Apple TV:
playing to those HomePods only, it left them out of the entry although they
advertised the shared UUID. The Apple TV took the UUID over only when its SETUP
also declared the relay above. Measured with an Apple TV (AppleTV11,1) and its
two HomePods (AudioAccessory6,1) next to two other HomePods (AudioAccessory1,1),
all on OS 27.2.1 (2026-12-23):

| SETUP to the Apple TV | Advertised `gid` | iOS entry | Its remote |
|---|---|---|---|
| neither key | its own | without the set | not tested |
| `isMultiSelectAirPlay` only | its own | without the set | pause and resume |
| `senderSupportsRelay` only | not recorded | not recorded | pause only |
| both keys | the shared one | with the set | pause only |
| both keys, paused state withheld | the shared one | with the set | pause and resume |

With both keys the Apple TV sent `paus` for the first press and nothing for the
next one once it had been told of the pause. Setting `groupContainsGroupLeader`,
leaving out `airPlayGroupID` or repeating the registration after the pause did
not change that. Without `updateMRPlaybackState` paused it sends `paus` for the
second press as well. So a grouped Apple TV gets the rate-0 timeline of a pause
but not the state, and a `paus` that arrives a second or more into the pause is
reported as `play` (`AP2_PAUSE_REPEAT_MS`; an earlier one may be MediaRemote
repeating the first). A pause meant as one, asked of an Apple TV that is paused
already, therefore resumes. An Apple TV without `--group-uuid` gets neither the
keys nor this handling.

**Channel keys.** The event (`Events-Salt`) and DataStream channel keys are
HKDF-SHA512 over the pairing's full secret: the 32-byte X25519 shared secret
after pair-verify, but the **full 64-byte SRP session key** after transient
pair-setup (owntone `pair_homekit` does the same). Only the audio key (`shk`)
is the 32-byte prefix. Keying the event channel from that prefix makes the
first receiver command fail to authenticate and the HomePod resets the
session.

**Transport — `POST /command`** on the main encrypted RTSP channel (same
channel and HAP framing as `/feedback`), `Content-Type:
application/x-apple-binary-plist`. This is the transport real Apple senders use
for now-playing; the type-130 data channel below is *not* used for it. On
connect the sender emits the initial sequence from AirPlaySender's
`metadataSender_sendInitialMetadataInternal`:

1. **DEVICE_INFO** — `type=None`, body `{params:{data:<protobuf>}}` carrying an
   MRP DEVICE_INFO protobuf that registers the now-playing origin
   (`lastSupportedMessageType=139`; an iPhone identity as a real iPhone sends
   it, with `applicationBundleIdentifier` `com.apple.mediaremoted` and
   `systemMediaApplication` `com.apple.Music`; the active audio SETUP's
   session and group UUIDs in fields 41/42). Posted first.
2. **`updateMRNowPlayingInfo`** — the now-playing metadata (envelope below).
3. **`updateMRSupportedCommands`** — the transport controls advertised.
4. **`updateMRPlaybackState`** — explicit Playing / Paused / Stopped.
5. **`updateMRNowPlayingClient`** — the serialized `NowPlayingClient` external
   representation the receiver expects. Its bundle identifier is the caller's
   `--client-app-id`, left out without one: the app an iPhone opens when its
   Control Center widget for the receiver is tapped. Measured with an Apple TV
   and an iPhone (2026-12-12): the ID of an installed app opens that app (so
   `com.apple.Music` opens Apple Music, whose controls don't reach this
   sender), and one that isn't installed opens nothing. Without an ID, the
   iPhone opened the app the session just before had named. The Apple TV's
   own player screen looks the same in every case.

Playback state is re-sent on every start/pause/resume/stop and now-playing on
every metadata/progress/artwork change — all caller-driven; nothing on this
path is pushed on a timer. Progress itself is never streamed — the receiver
extrapolates position from `ElapsedTime` + `Timestamp` + `PlaybackRate`, so a
steady state needs no push. That same extrapolation is why pause and resume
each push a timeline update (the `mergePolicy: "update"` shape below) before
their `updateMRPlaybackState`, matching the Apple sender's info-then-state
order: a bare state flip leaves the receiver showing the last literal
`ElapsedTime` it was sent (usually the track start) on pause, and
extrapolating across the paused wall-time span on resume. The frozen/resumed
elapsed with a fresh `Timestamp` pins both transitions; teardown (stop) stays
state-only. A receiver demoted to full replace pushes (update-policy
rejection, below) gets the artwork-bearing replace shape at pause/resume too:
the correct frozen elapsed is judged worth the re-render on such receivers,
none of which have been observed in practice. The ~15 s defensive state
re-push belongs to the type-130 channel below, which is off by default.

**`updateMRNowPlayingInfo` envelope.** The `npi-text` / `mergePolicy` wrapper
is mandatory; a bare or fabricated outer type string is rejected with HTTP 400:

```
{ type: "updateMRNowPlayingInfo",
  params: { type: "npi-text", mergePolicy: "replace",
            params: { <kMRMediaRemoteNowPlayingInfo* keys> } } }
```

Inner keys: `Title`, `Artist`, `Album`, `Duration`, `ElapsedTime`,
`PlaybackRate`, `DefaultPlaybackRate` (reals, seconds), `Timestamp` (a
**CFDate** — bplist date marker `0x33`), `MediaType`
(`MRMediaRemoteMediaTypeMusic`), `UniqueIdentifier` (uint64, stable across a
track's progress pushes), `ArtworkData` (JPEG bytes), `ArtworkMIMEType`,
`ArtworkIdentifier`. An item without a duration (radio, a live input) carries
`IsAlwaysLive` true instead of `Duration`, the key an app's public live-stream
flag (`MPNowPlayingInfoPropertyIsLiveStream`) becomes: an Apple TV then shows
LIVE in place of the time bar, and a stop button (below).

**Artwork evidence, probing, and per-push bytes.** AirPlaySender requests
600x600 artwork from MediaRemote, and the captured iPhone command used a
600x600, three-component baseline JPEG of about 43 KB. These establish a known
sender shape, not a receiver maximum. No Apple source or hardware measurement
currently establishes a 64 KiB byte cutoff, a 600px rejection threshold, or a
baseline/color-only rule.

The local-file handler signature-detects JPEG/PNG/GIF/WebP and preserves the
original bytes and correct MIME type for DMAP/Sonos. MRP applies only a bounded
metadata probe before retaining data: canonical `image/jpeg`, SOI, and terminal
EOI. It walks length-delimited headers memory-safely to extract SOF dimensions,
precision, component count, and profile when available, but those fields and
all JPEG internals are telemetry rather than acceptance criteria. The receiver
remains the decoder. Generated and arbitrary-cache test cases are separately
decoded with Pillow or `djpeg` before the harness sends them. Decoder-valid
SOF1/12-bit/16-bit-DQT fixtures cover profiles outside typical Pillow output. A
1 MiB internal
staging-allocation guard leaves room for the hardware matrix below and is
explicitly not a receiver limit. Rejection clears previous MRP artwork,
preventing stale cover art. No image codec is embedded in production code.

Staged JPEG bytes ride **every** `replace` now-playing push while artwork is
retained, except the item push at a track change (below). The `npi-text` / `mergePolicy: "replace"` bridge replaces the
receiver's whole now-playing info per push: hardware measurement (Apple TV 4K,
tvOS 26/27, via the receiver's own MRP `SET_STATE` re-broadcasts) shows that a
replace push without `ArtworkData` flips `artworkAvailable` to false — with
the identifier keys present or omitted entirely, both measured — i.e. the
receiver neither caches by identifier nor preserves absent keys. An earlier
send-once model (bytes on the first push, identifier-only afterwards)
therefore lost cover art on every elapsed-only correction. Replace pushes are
rare by design (track/artwork change, play/pause), so per-push bytes cost a
few tens of KB on the control channel at human-action frequency, and a
receiver that dropped its art self-heals on the next push.

Pure timeline corrections — seek, and the pause/resume pushes above — use
`mergePolicy: "update"` instead, carrying only the timeline fields and no
artwork keys: a bytes-carrying replace push makes tvOS visibly re-decode and
re-set the cover on every seek. Measured on the same hardware, the update push
returns 200, the new elapsed lands as an in-place content-item update (no
`SET_STATE` re-render), and `artworkAvailable` stays true. A receiver that
rejects the policy with an HTTP error automatically gets full replace pushes
for the rest of the session (`ap2cl_mrp_push_progress`).

Identity churn is equally destructive and equally guarded: `set_track` mints
a fresh `UniqueIdentifier` only when the item identity (item id, else the
title/artist/album tuple) actually changes — a redundant re-send under a
fresh uid reads as a new item and orphans delivered artwork — and a track
change without new artwork drops the previous track's staged art so it cannot
ride the new item. Byte-identical artwork for the same item is a reported
no-op (`unchanged`) that keeps the current `ArtworkIdentifier`: an identifier
flip alone makes the receiver invalidate and re-resolve what it is already
showing, which re-renders its Now Playing UI. A track change stages its
artwork afresh under a new identifier, also when the bytes are identical (one
album's cover); the new `UniqueIdentifier` re-renders the view at a track
change anyway.

The `ARTWORKFILE` pipe key stages an artwork path and `ACTION=SENDMETA`
consumes it one-shot, applying metadata and artwork to MRP state in a single
change (`ap2_mrp_set_track`). At a track change the item and its artwork then
go out as two replace pushes, directly after each other: first the item
(title, duration, elapsed, rate) without any artwork key, then the artwork
for that same item. The Apple TV's own screen ignores artwork that arrives in
the same push as a new item and shows artwork pushed for the item it already
holds. Measured on an Apple TV 4K (tvOS 27.2): with item and artwork in one
push the TV showed the cover for the first track (sometimes the second) and
not after, also when the bytes differed but the picture looked the same,
while the receiver's now-playing state (an iPhone viewing the Apple TV)
held the cover throughout; with the artwork in its own push the TV showed it
on every track, with or without a delay after the item push, at the cost of a
short flicker on some track changes. The order applies to every receiver that
gets MediaRemote now-playing pushes. Without a track change (refined tags, a
new image for the current item) one replace push carries item and artwork
together, as on the `ARTWORK` key. The DMAP `SET_PARAMETER` copy of the
artwork is still re-sent on every identity change, byte-identical or not,
since Sonos-class receivers consume only that path; at a track change it goes
out between the two pushes. A fully byte-identical bundle — every metadata
field and the artwork bytes unchanged since a delivered bundle, its artwork
push included — is skipped end to end on both paths: the receiver already
holds exactly that state, and each redundant replace push re-renders its Now
Playing view.

The complete registration/now-playing/extended-state sequence is serialized;
its return value carries request-scoped overall and `updateMRNowPlayingInfo`
statuses, so concurrent pushes cannot overwrite the artwork response. The
artwork result reports the status of the push that carried the artwork.
Every artwork attempt emits a non-deduplicated result with the exact source
properties and command response:

```
[STATUS] mrp artwork=posted status=200 bytes=65536 width=600 height=600 \
precision=8 sof=0xc0 components=3 progressive=0 staging_max_bytes=1048576
```

**Controlled Apple TV matrix.** The test-only generator creates deterministic
600x600 JPEGs and pads them with legal COM segments, so the RGB-baseline size
cases have identical image/encoding bytes aside from padding:

| Variable | Cases |
|---|---|
| Byte size, RGB baseline | 44,032; 61,440; 65,535; 65,536; 66,560; 102,400; 153,600 |
| Encoding at 65,536 bytes | SOF0 baseline; SOF2 progressive |
| Components at 65,536 bytes | 3-component color; 1-component grayscale |

Generate, inspect, and send a case:

```bash
python3 -m venv /tmp/cliairplay-mrp-venv
/tmp/cliairplay-mrp-venv/bin/pip install Pillow
/tmp/cliairplay-mrp-venv/bin/python tests/mrp_artwork_matrix.py \
  generate --output /tmp/cliairplay-mrp-matrix
make test STATIC=1
/tmp/cliairplay-mrp-venv/bin/python tests/mrp_artwork_matrix.py inspect \
  /tmp/cliairplay-mrp-matrix/*.jpg
/tmp/cliairplay-mrp-venv/bin/python tests/mrp_artwork_matrix.py send \
  --cmdpipe /path/to/cliairplay.fifo \
  --record /tmp/rgb-baseline-65536.json \
  --artwork /tmp/cliairplay-mrp-matrix/rgb-baseline-65536.jpg
```

For each case, record the artwork-specific status/HTTP response and whether the
Apple TV Now Playing UI renders the image. Run byte cases in ascending order,
then compare the progressive and grayscale controls at 65,536 bytes. Do not
declare a receiver cap until a repeatable visible-artwork transition is
measured independently of profile.

COM padding isolates total `ArtworkData` length but not decoder complexity. Add
at least one real, high-entropy MA thumbnail in the observed 100-175 KiB range.
`inspect` and `send` accept arbitrary JPEG paths without copying them; with the
Pillow/`djpeg` setup above records both a full decode result and the same metadata
and SHA-256 fields as the generated manifest:

```bash
REAL_ARTWORK=/absolute/path/to/mass/cache/thumbnails/high-entropy.jpg
/tmp/cliairplay-mrp-venv/bin/python tests/mrp_artwork_matrix.py inspect \
  --json --output /tmp/ma-real-artwork.json "$REAL_ARTWORK"
/tmp/cliairplay-mrp-venv/bin/python tests/mrp_artwork_matrix.py send \
  --cmdpipe /path/to/cliairplay.fifo \
  --record /tmp/ma-real-artwork-send.json \
  --artwork "$REAL_ARTWORK"
```

Keep both JSON records with the corresponding
`[STATUS] mrp artwork=posted ...` line and visible/not-visible result.

**`updateMRSupportedCommands`** body:
`{params:{mrSupportedCommandsFromSender:[<command-info>, ...]}}`, each element a
serialized command-info bplist (`kCommandInfoCommandKey` / `EnabledKey` /
`OptionsKey`, with scrub, skip-interval and shuffle/repeat-mode options). **The
command identifiers use MRMediaRemoteCommand numbering, which is not pyatv's
`Command` enum** — the two enumerations disagree, so the wire values here
(0,1,2,3,4,5,8,9,10,11,17,18,24,25,26) are Apple's, not pyatv's.

The list is the one an iPhone sent while playing from the Spotify app, holding
only the caller's controls (`CONTROLS=`): shuffle (26), repeat (25), play (0),
pause with the play/pause toggle (1, 2), stop (3), next (4), previous (5), and
seek (24) with the skips (17, 18) and fast-forward/rewind (8-11), which move
within the item as well. Until the caller names its controls, all but stop,
shuffle and repeat are offered. Shuffle and repeat lead the list, enabled, as
captured, each with the mode in force as its option:
`kMRMediaRemoteCommandInfoShuffleMode` and
`kMRMediaRemoteCommandInfoRepeatMode` (1 for both in the capture). Apple's
mode numbers are pyatv's `Common.proto` ones: shuffle 0 unknown, 1 off, 2
albums, 3 songs; repeat 0 unknown, 1 off, 2 one, 3 all. Shuffle on is
advertised as songs (3). The caller sets the modes with `SHUFFLE=` and
`REPEAT=`, off until set. The first list goes out with the first now-playing
push; a later change of controls, or of a mode while its control is offered,
is posted on its own, as an iPhone also posts the list several times in one
session. One more change from the capture: seek (24) is advertised with
`kMRMediaRemoteCommandInfoCanBeControlledByScrubbingKey` true instead of false.
With false, the time bar on an iPhone's Control Center card for an Apple TV
(tvOS 27.2) can be dragged, but no command reaches the sender and the bar stops
counting. With true each drag arrives as one `spos`. A receiver's own controls
(a HomeView's screen, Siri on a HomePod, the Apple TV remote) sent `spos` with
false as well. `kMRMediaRemoteCommandInfoSupportsReferencePosition` stays false
as captured.

The iPhone moves its bar to the target by itself and counts on from there, also
when the caller does not follow the seek. An item without a `Duration` shows no
time bar there, so it cannot be scrubbed.

Skip forward and back (17, 18) are advertised as disabled, as captured, when
seek is offered. Siri on an Apple TV (tvOS 27.2) sends `skpf` and `skpb` all
the same, with 15 seconds when no number is asked; a HomePod (audioOS 27.2)
sent `skpf` as well. A hold of the right arrow on the Apple TV remote sends
begin and end fast-forward (`bffd`, `plrs`; 8, 9); those are not reported, as
the caller has no fast-forward.

What a receiver does with a shorter list (Apple TV, tvOS 27.2.1): its own Now
Playing panel shows only the commands of the session's first list and does not
follow a later change, while an iPhone's remote for it greys out what is left
out and follows a change both ways. On an Apple TV 4K (AppleTV18,1, tvOS
27.2.1) the panel kept that first list also when an empty list was posted
right before the change, after a new now-playing item, and with a new item
followed by the list. The Siri Remote's play/pause button sends `plps`
whatever is offered. A stop button only shows for a live item
(`IsAlwaysLive`): on the Apple TV's panel always, on the iPhone only when stop
is offered. Its tap arrives as `stop`, sent again about every 200 ms for as
long as playback goes on.

The shuffle and repeat buttons (Apple TV 4K AppleTV18,1, tvOS 27.2.1) show in
the TV's Music app fullscreen player and on an iPhone's card for the TV, never
on the TV's own Now Playing panel (top right). The Music player and the iPhone
follow a list posted mid-session: left out, the buttons disappear from the
player and grey out on the iPhone. A button only changes once the sender
advertises the new mode, and a tap does not change the advertised mode: the
caller answers it with `SHUFFLE=` or `REPEAT=`. A tap is a
`sendMediaRemoteCommand` without a `value`: the root names the command only by
its number, as a string under `modernMediaRemoteCommand` (`"26"` or `"25"`),
and `params` carry the mode asked for as an integer under
`kMRMediaRemoteOptionShuffleMode` or `kMRMediaRemoteOptionRepeatMode`. Turning
shuffle on asked for 3, off for 1; successive repeat presses asked for 3, 2, 1.
A tap is reported as
`[EVENT] remote command=shuffle enabled=<0|1>` (2 and 3 are both on) or
`[EVENT] remote command=repeat mode=<off|one|all>`; any other mode is dropped
with a warning carrying the payload in hex. One repeat press arrives as four
such commands about 105 ms apart, each with its own command ID and the same
mode; each is reported, and the caller absorbs the repeats. A shuffle press
arrives once. A repeat tap on the iPhone card reached the sender as nothing
(one try).

Play (0), pause (1), the play/pause toggle (2), stop (3), next (4) and
previous (5) sent in that valueless form are reported as the same events as
their `value` forms. A HomePod (AudioAccessory, audioOS 27.2.1) sent a Siri or
touch pause without a `value`.

An Apple TV that the session wakes from standby pauses it by itself as its TV
switches on: once or twice, up to 26 s after the start (AppleTV14,1 and
AppleTV18,1, tvOS 27.2.1); an iPhone sending to it pauses too. That pause is a
`paus` without `params`, so without the sender every real press carries; one in
the first 30 s after the event channel attached is logged and not reported
(`MRP_WAKE_PAUSE_WINDOW_MS`), while a later one, as when the TV is switched off
during playback, is.

**Type-130 remote-control channel — off by default.** A dedicated
length-prefixed protobuf data channel (ChaCha20-Poly1305 with HKDF-SHA512
DataStream keys derived from the pair-verify shared secret) exists for *inbound*
remote control (Siri-remote play/pause). It is off by default because the real
sender pushes now-playing over `/command`; `CLIAIRPLAY_MRP_TYPE130=1` enables
it. Its value is parsed the same way as `CLIAIRPLAY_MRP`, so `0`/`false`/`off`
keep it off. Its outbound `SET_STATE` does carry a full now-playing picture —
title/artist/album, duration, elapsed time, playback state and the artwork
bytes — and while the channel is up and playback is PLAYING the feedback worker
re-pushes it every 15 s (`MRP_STATE_REPUSH_S`) as a defensive refresh. That
push is skipped while the channel is down, which is why the default path has no
periodic state refresh. `src/ap2_mrp.c` hand-rolls the
proto2 emitters, the `/command` builders, the bplist `params.data` wrapper, the
DataStream key derivation and channel framing, and answers inbound `sync`
frames with `rply`.

## 9. Buffered audio (type 103)

The buffered stream pushes the encrypted RTP packets over a TCP connection
to the dataPort the receiver returns from the stream SETUP, framed with a
2-byte big-endian length prefix that counts itself:
`[len][12B RTP hdr, PT 103][ciphertext][16B tag][8B nonce]`. The nonce
carries an 8-byte per-packet counter (a 2-byte sequence would wrap and reuse
a nonce inside long sessions). There are no sync packets and no retransmit
path — TCP is the reliability layer — and playback is scheduled entirely by
`SETRATEANCHORTIME`: "sample rtpTime renders at PTP time networkTime, at
rate". Rate 1 plays, rate 0 pauses in place; `FLUSHBUFFERED`
(`flushUntilSeq`/`flushUntilTS`) discards the receiver's buffer, so a warm
seek is a rate-0 anchor, FLUSHBUFFERED and a fresh rate-1 anchor and needs
none of the splice timeline's machinery (the splice path is bypassed on
buffered sessions). The rate-0 anchor comes first because a receiver flushed
while it renders need not stop: a Sonos plays the old audio for about another
second, misses the start of the new and, in a group, can play ahead of the
others until it corrects itself seconds later. A
commanded START maps 1:1 onto the anchor — the anchor's networkTime IS the
commanded instant on the shared PTP timeline, which is also why a mixed
group (buffered and realtime members) can share one start instant: both
stream types express the same timeline, two ways.

Receivers read a buffered packet's sequence number from RTP header bytes 1-3
below the marker bit, so the payload type sits above our 16-bit counter
(`0x67xxxx`). `flushUntilSeq` names the cut point in that same numbering
(`ap2_buffered_wire_seq()`): a receiver drops packets until it reaches it,
so any other numbering silences the rest of the session (Shairport Sync 5.x).
The counter wraps every 65536 packets, so a flush whose dropped tail
straddles the wrap can end early.

The receiver **owns its buffer** and pulls the TCP stream on its own
schedule — bursts ahead of render, long read pauses in between (a warm
receiver has ingested 75 s ≈ 10 MB at line speed; a cold-clock one prefetches
a few seconds until its servo trusts the timeline). Two sender rules follow,
both learned the hard way:

- **No realtime latency fields in the type-103 SETUP.** `latencyMin`/`latencyMax`
  describe a live feed's buffering window and belong to the realtime stream
  only; a buffered receiver handed them applies `latencyMax` as an extra
  render delay on top of the anchor (Sonos: a constant 2 s lag against every
  realtime member of a mixed group, ear-measured — invisible in homogeneous
  buffered groups, where the shared constant cancels). Apple buffered
  senders omit them.
- **Read-throttling is not a fault.** The unwritten tail of a frame parks in
  a pending stash and the pacing gate holds new frames until it drains; a
  send deadline must never kill the session (the removed v0.2.0
  implementation did exactly that and could not survive a healthy receiver).
- **Pacing still applies.** Delivery runs at most one window ahead of the
  render line — `--latency` sizes that window (an explicit depth outranks
  the standard 1.75 s assumption, mirroring the realtime rule), which is how
  receivers with a deep render floor (LinkPlay masters starve below ~2.5 s)
  get theirs, while a FLUSHBUFFERED never discards more than one window.

Anchor acceptance differs by class: strict receivers (Sonos, WiiM) 400 the
anchor until they have measured our clock (~1.3–2.3 s of Delay_Req, retried
at 500 ms); lenient ones (Edifier MS50A) 200 it immediately. A retry places
the anchor at least 750 ms after itself: a Sonos that accepted an anchor
closer than that lost the start of the audio or seated late. Neither is
proof of a clock lock — buffered render is hard-gated on the receiver
actually slaving the advertised timeline, and unlike realtime there are no
per-second sync re-announces to heal a missed election, so `RECORD` before
the stream SETUP (§4) and a live grandmaster matter even more here.

History: the type-103 path was first implemented pre-v0.2.0, then removed
(PR #10) on three findings — Apple TV never measured our clock on buffered,
realtime carried everything, no startup win. The 2026-08-14 re-evaluation
(LinkPlay starvation and pause latency, server#5618) overturned the
generalization: the removed code had disqualifying sender bugs (the send
deadline above, and a drain that tore down with the receiver's buffer still
full), it predated the RECORD-before-SETUP discovery — which buffered needs
too: with the old order a Sonos ACKs everything and never reads the data
socket — and the Apple TV finding was measured with that wrong order and
without clock observability. Buffered ALAC 44.1/16 is hardware-verified
audible on Edifier MS50A, WiiM Pro and Sonos Era 100, with exact commanded
instants and an instant rate-0 pause. The Apple TV remains the open
question, pending a fresh pairing; if it misbehaves on type 103 it earns a
deny-list entry, not a policy retreat.

## 10. Session robustness

- **Keepalive** — native AP2 sessions have a dedicated worker that POSTs
  `/feedback` every ~2 s (real senders do; receivers idle-time-out long
  sessions without it), independent of command-pipe metadata, artwork loading,
  and progress updates. The worker services encrypted reverse events after
  each feedback POST. RAOP paths rely on libraop's own keepalive, an RTSP
  `OPTIONS` every ~25 s from its control thread. That thread shares the RTSP
  connection with the command-pipe thread, so the build patches libraop's
  rtsp_client.c (`patches/`) to run one request and its answer at a time.
- **Receiver stream list** — a `/feedback` response may carry the receiver's
  own list of the streams it still holds for us,
  `{"streams": [{"type": 96, "sr": 44100}]}`, logged at DEBUG on each tick that
  reports one. A receiver is free to omit the key (or answer with no body at
  all), and then nothing is logged.
  Diagnostic only — it carries no health verdict, because two independent
  measurements (2026-08-02) show it cannot support one. Whether a receiver
  fills the list in is vendor choice: a Sonos Era 100 and a Samsung HW-LS60D
  report a single entry every tick, while an Apple TV 4K (tvOS 27) reports an
  empty list throughout a perfectly healthy session (PTP clock ready over four
  exchanges, no remote pause, audio flowing), so "empty" cannot mean "faulted".
  And the list is what the receiver HOLDS, not what it renders: the
  silent-class Samsung answers identically to the Sonos, so a live entry
  cannot mean "audible" either. Channel health is judged by the keepalive
  miss/`rtsp_dead`/`media_healthy` signals instead.
- **RTSP serialization** — one mutex serializes the RTSP channel, so the
  keepalive thread and the streaming path can never interleave frames on the
  encrypted channel.
- **Socket deadlines** — established RTSP request/response cycles use cumulative
  absolute deadlines appropriate to the request: 2 seconds for feedback and
  control, 1 second for `TEARDOWN`, 5 seconds for metadata, and 15 seconds for
  artwork.
  The deadline also bounds waiting for the RTSP serialization lock, so a long
  artwork transaction cannot silently extend a feedback request's budget. A
  feedback tick that exhausts its budget before acquiring that lock is skipped:
  it consumes no CSeq/nonce and does not count as a receiver failure.
  Event/DataStream writes have a one-second deadline, while realtime RTP/control
  UDP sends are nonblocking with a short bounded retry. A dead encrypted channel
  is fail-closed and terminal so an advanced nonce is never reused.
- **Keepalive miss tolerance** — a timeout-shaped `/feedback` failure (the
  device riding out a short local network blackout with its buffered audio
  intact) does not kill the channel: up to three consecutive missed beats are
  tolerated (the third kills), while hard peer errors (reset/EOF/protocol)
  stay immediately fatal. Responses to abandoned beats arrive late once the
  device recovers, so the response reader skips complete stale responses by
  CSeq, and bytes of a response that was mid-flight at an abandoned deadline
  carry over into the next exchange to keep the byte stream and the HAP
  read-nonce sequence intact. A succeeded beat resets the miss count.
- **Farewell teardown** — giving up on the channel writes one last `TEARDOWN`
  before the socket is shut down, because the regular teardown at disconnect
  cannot pass the fail-closed send gate any more. Without it the receiver keeps
  the session armed and pops audibly on its starved queue, over and over, until
  another session displaces it. It is written only when the failed request went
  out in full and simply was not answered, so the goodbye appends at a frame
  boundary: a peer that reset or closed the connection is already gone, and a
  request that died mid-write left a partial frame no further write can follow.
  Its 250 ms budget, which includes the PTP quiet time below, keeps it inside
  the queue the sender paces to, so it lands while audio is still queued — the
  clean case. The response is never read;
  nothing depends on it, and only the write nonce advances, so none is reused.
  Best-effort by nature: a receiver wedged badly enough to miss three
  keepalives may never read it, and the socket shutdown follows immediately.
  An unanswered `TEARDOWN` gets no farewell: it was the goodbye already.
- **PTP quiet before the end** — a PTP session stops its PTP traffic to the
  receiver 150 ms before its end reaches it: before the `TEARDOWN` (stop, exit
  cleanup, farewell) and before any of its connections is closed. A stream on
  the shared daemon unregisters its receiver (the registration is per process,
  so other streams and receivers keep their timing); the in-process engine
  clears its peers and keeps answering `Delay_Req`. Sonos receivers (firmware
  98.1) need it: an end that arrives while the receiver still owes the
  `Delay_Req` for our last `Sync` — it sends it 1–10 ms after the `Sync` —
  can lock up its AirPlay service (port 7000 accepts, `GET /info` never
  answers) until a power cycle. Every PTP receiver gets the same order.
- **Stop** — `ACTION=STOP` sends the `TEARDOWN` at once, on every route, and
  only then reports `[STATUS] stopped`, because the caller ends the process
  when it reads that line; the exit cleanup reaches the receiver only after
  joining the client's threads (libraop's RTP threads alone take up to 2 s).
  libraop keeps a raopcl's RTSP client private, so the build routes
  raop_client.c's `rtspcl_create` through `raop_rtsp.c`, which records it
  (Makefile). The connection is closed right after the `TEARDOWN` (Shairport
  Sync ends a native session only with it), so the exit cleanup sends no
  second one. On RAOP the `TEARDOWN` waits its turn behind a request still in
  flight (libraop's keepalive) and shares its one second with that wait: a
  receiver that leaves the earlier request unanswered gets the closed
  connection as its goodbye.
- **Receiver close** — a receiver that closes the RTSP connection in an orderly
  way (EOF; Shairport Sync does when another sender takes over) ended the
  session itself: the audio loop reports `[STATUS] receiver_closed` and exits 0
  instead of reporting a failure. It peeks the socket for EOF on every
  iteration, and a native exchange that reads EOF marks it too. A reset,
  timeout or unreachable receiver stays an `[ERROR]`. On RAOP the exit cleanup
  sends nothing on such a connection: the build patches libraop's
  rtsp_client.c (`patches/`) to send no request once the receiver closed it,
  which also covers a receiver that hangs up right after the stop's
  `TEARDOWN` (macOS refuses to shut that connection down).
- **Reverse event channel** — MediaRemote-eligible sessions (§8) derive
  independent `Events-Salt` keys, decrypt receiver HTTP requests (including
  `sendMediaRemoteCommand` presses: `nitm`/`pitm`/`play`/`paus`/`plps`/`stop`,
  reported as `[EVENT] remote command=`, the `skpf`/`skpb` skip forward or
  back of Siri, reported as `[EVENT] remote command=skip interval_ms=<ms>`
  (negative for `skpb`) from its `kMRMediaRemoteOptionSkipInterval` seconds
  (seen from a HomePod and an Apple TV), the shuffle and repeat taps of an
  Apple TV, reported as `[EVENT] remote command=shuffle enabled=<0|1>` and
  `[EVENT] remote command=repeat mode=<off|one|all>` (§8), and the `spos`
  set-position of a scrub, reported as
  `[EVENT] remote command=seek position_ms=<ms>` when its
  target is under `kMRMediaRemoteOptionPlaybackPosition` (seen from an Apple
  HomeView, Apple TV and HomePod) and is a finite, non-negative number of
  seconds up to 10^7; otherwise a warning logs the payload in hex), and
  return encrypted
  `200 OK` responses with echoed `CSeq`. A `paus` without `params` in the
  first 30 s after attach is answered but only logged: an Apple TV woken from
  standby sends it by itself as its TV switches on (§8). Leaving this socket
  idle causes tvOS to tear down a MediaRemote-active stream after roughly 30
  seconds.
- **Single-stream flush-and-refill** — one reader thread drains the persistent
  stdin input into one bounded ring for the whole session, decoupled from
  network pacing. A warm seek/next is `ACTION=FLUSH`: it quiesces the audio
  sends, performs the transport's warm-boundary action (splice timeline: keep
  the receiver queue; deny-listed/stock path: RTSP FLUSH), parks the reader to
  take exclusive fd access, resets the ring, and drains stdin to `EAGAIN` —
  removing exactly the pre-flush audio the caller stopped writing — then acks
  `[STATUS] flushed` and releases the reader onto the empty ring. The stream
  is then idle-primed: it keeps buffering the next track and sends nothing
  until the next `START` (on the splice timeline it sends keepalive silence
  instead, so the immutable line cannot lapse across a slow next-track
  spin-up). The next `START` re-anchors it. The one-shot
  `[STATUS] audio` signal (§6) is re-armed by the flush and fires after one
  complete transport packet is buffered, or when a final short packet reaches
  EOF. Partial PCM remains in the ring until a full packet is available; only
  the final EOF packet is padded with silence. The sender waits in bounded
  intervals so control failures remain visible during producer starvation.
- **Splice timeline** — the default warm-boundary mechanism for every native
  session (deny-listed receivers, below, are the exception): the anchor line
  frozen at the first START is immutable for the whole session, no flush verb
  is ever sent on this path, and every warm boundary
  (seek/next FLUSH+START, standby park/resume, pause/un-pause, starvation
  recovery) keeps the wire bitstream-continuous — the gap up to the commanded
  instant is FILLED with encoded silence sent as ordinary chunks (sequence
  numbers and timestamps advance normally; the final partial pad shares a
  chunk with the first real samples, keeping the splice sample-exact). The
  mechanism is REQUIRED on Apple receivers (tvOS/audioOS/macOS): their
  realtime lane emits a ~100 ms noise burst at any buffer discard (classic
  FLUSH with any RTP-Info, and FLUSHBUFFERED alike), any anchor re-announce
  (forward stamp jumps included), and any late-frame delivery — measured A/B
  on an Apple TV 4K, tvOS 27, 2026-07-30: the only clean warm transitions
  were a natural drain and a bitstream-continuous splice (Apple senders never
  exercise this corner — realtime streams are live and music seeks ride the
  buffered lane). A further ear-measured trigger (Apple TV 4K, 2026-07-31):
  a queue UNDERRUN while the session stays armed pops as well — heard as a
  burst at the pause press — while a teardown with audio still queued is
  clean. An armed splice line is therefore never allowed to run dry: the
  idle-primed FLUSH→START gap, a content pause, a standby park (a group
  pause parks members through standby), and the post-EOF drain/idle window
  each keep the wire fed with encoded silence, and a delivery stall
  longer than the pacing depth splice-pads the timeline forward (reported as
  REANCHOR, §12) instead of bursting the queued content on past timestamps when
  sending resumes. The 2026-07-31 fleet A/B validated the same mechanism on
  the third-party park (Sonos Era 100 pair and solo, Sonos Bookshelf, WiiM
  Pro, Samsung HW-LS60D:
  cold/seek/next/pause/park/keepalive/late-join/group runs plus
  delivery-stall ladders), so it is the default for everyone; a code-level
  deny-list (`ap2_splice_denied`, empty) keeps the classic flush + re-anchor
  path available for a receiver that measures splice-hostile. An Edifier
  MS50A took part in that run but carries no verdict from it, being below
  its render threshold (§6) at stock depth, silent throughout. The commanded
  START selects the splice instant on the line (the same instant for every
  member of a sync group, so a group splices sample-aligned); the pacing
  depth is kept shallow (600 ms) because the receiver's queued audio plays
  out before a splice is audible. A commanded instant at or behind a
  member's head is corrected forward to that member's head plus the 250 ms
  minimum warm lead, which breaks the shared instant unless the caller
  re-aligns — so the flush ack carries the frozen head's audible instant
  (`[STATUS] flushed head_unix_ms=<ms>`), the depth rides `warm_lead_ms` on
  the `[STATUS] latency` line, and the caller anchors every warm START beyond
  all members' heads (plus their sync adjustments). The correction is logged
  at WARN and the corrected instant is what `[STATUS] started at_unix_ms=`
  reports, so a caller detects it by comparing that against what it asked
  for. It lands one lead beyond the head rather than at it because the
  keepalive advances the head 1:1 with the wall clock: an ack naming the bare
  head sends the corrective retry chasing a moving target (+212/+418/+15 ms
  rounds, no convergence).
  A lapsed line (resume over a long-idle pipeline) re-anchors fresh — the
  clean session-start shape — and deny-listed receivers keep the classic
  warm path throughout. The deny-list overrides the depth control: the
  pacing window reads the splice depth only on this timeline, so a
  deny-listed receiver's `--latency` stops doing anything and its queue
  reverts to the reported or assumed window. A receiver that starves above
  that window can therefore never be deny-listed.
- **Realtime send outcomes** — local UDP backpressure is a bounded transient
  drop that advances sequence, RTP, and scheduling timestamps. Encode,
  allocation, encryption, socket, and control failures are terminal and produce
  a nonzero process exit rather than a false EOF.
- **EOF drain** — `[STATUS] eof` means the single stdin input ended (the whole
  feed, not one track). The receiver then drains at most 4 s — the 2 s lead
  request plus 2 s, not the clamped effective lead — a budget the 3000 ms depth
  ceiling (§6) keeps the queued audio inside, since the splice timeline keeps
  feeding silence past the input and so never reports the drain complete on its
  own — and the connection idles
  awaiting the next `START`, the orphan idle timeout, or `DISCONNECT`. The
  session stays in its playing state across EOF, so the timeout arms on the
  input closing rather than on that state (§12).
- **Initial metadata** — pushed at the first START with the `--client-name`
  (default "AirPlay") as placeholder title if the caller has not set any
  (Sonos withholds audio until it has metadata; the
  native flow also requires `RTP-Info` on the metadata request — Sonos 400s
  without it). Before the first START that `RTP-Info` carries the stream's
  timeline at the current wall time, just before its first frame: some
  receivers (Bose) hold metadata until playback reaches its rtptime, so a time
  off the timeline can keep it from ever showing. On the RAOP routes libraop
  stamps it; the build patches its raop_client.c (`patches/`) to use the head
  the first frame will carry (the commanded start, or now) plus the latency,
  where upstream uses 0. A `SENDMETA` processed
  before the first START already delivered real metadata — the command thread
  only runs with the transport connected — so the placeholder push is skipped
  then, rather than re-sending the same bundle as a byte-identical replace
  burst (§8).
- **Apple MediaRemote metadata** — MediaRemote-eligible native sessions (§8) register a
  DEVICE_INFO origin, then send `updateMRNowPlayingInfo` followed by supported
  commands, explicit playback state, and a serialized NowPlayingClient.
  Start/pause/resume/stop transitions stay synchronized with the audio state.
  This path is enabled by default (`CLIAIRPLAY_MRP=0` is the diagnostic opt-out);
  mutable state is snapshotted under a short lock, while RTSP/DataStream I/O
  runs afterward under a separate publication serializer. The feedback worker
  is the sole DataStream state sender, and realtime health reads an atomic event
  snapshot, so best-effort metadata never gates audio (§8).
- **Metadata inputs** — UTF-8 strings become UTF-16BE binary-plist strings when
  needed. `ARTWORK` accepts local files and MA's local HTTP imageproxy URLs;
  imageproxy requests are normalized to supported `size=512&fmt=jpeg` values,
  and fetches have a 5-second overall deadline so metadata I/O cannot starve
  the feedback/event keepalive loop. `ARTWORKFILE` stages the same inputs
  without pushing; the next `SENDMETA` consumes the staged path — success or
  failure — and pushes metadata and artwork as one bundle (§8).

## 11. Device-behavior findings

Facts observed on real hardware that shape the implementation and its
callers:

- **A device's format table understates, and a SETUP 200 overstates.** The
  Apple TV renders 24-bit (0x80000/0x200000) it does not advertise in its
  `/info` realtime table; the Sonos 200-accepts a 48/24 SETUP and then plays
  **silence** at full session health — worse than a 400, undetectable from
  status codes. Callers should default to the best format the device
  advertises and gate hi-res behind an explicit per-device opt-in; a SETUP
  200 is necessary but not sufficient.
- **An RTSP 2xx is never proof of audio.** Sonos plays nothing without valid
  PTP while returning 200s; the Apple TV answers 200 with a TLV error inside
  on a wrong pairing mode. Only audible output (or observed RTP flow)
  validates a route.
- **Receivers discard non-gPTP PTP.** `majorSdoId` must be 1, and the
  announced dataset must out-rank the receiver's own (§4).
- **Receivers only follow clocks from the timing-peer list**, so the sender
  must hold grandmaster for the session timeline (§4).
- **Sonos household stream tracking cross-wires wire-identical sessions**
  from one host; per-process RTP timeline offsets are required (§6).
- **Receiver buffer windows are ~2 s** — the AirPlay standard our own stream
  SETUP proposes as `latencyMax` 88200 frames. The receiver's echo of the
  window is optional (Sonos omits it), so pacing falls back to 1.75 s — for
  the compiled default only, since an explicit `--latency` outranks a window
  that was never reported (§6).
- **Pairing posture differs by vendor**: Sonos/JBL/WiiM accept transient
  pairing (no PIN). Apple TV, and a HomePod whose AirPlay access is restricted
  in Home, require stored credentials from a PIN pair-setup (transient returns
  200 + an in-band TLV error and silence); a HomePod set to "Everyone on the
  same network" accepts transient pairing.
- **Sonos withholds audio until metadata arrives** (§10).
- **Cross-VLAN**: HomeKit pairing and PTP do not survive subnet boundaries;
  same-L2 is assumed.
- **Samsung AirPlay 2 receivers require RECORD before the stream SETUP.** The
  Music Frame (HW-LS60D) 200-ACKs the session-SETUP → stream-SETUP → RECORD
  order but renders silence; moving RECORD immediately before the stream
  SETUP — the order Apple senders and owntone already use — fixes it, with
  no regression seen on Apple TV 4K or Sonos Era 100 (§3).

## 12. Caller-facing output contract

Everything the caller parses is one `[STATUS]` or `[EVENT]` line. **The
contract spans both standard streams, and the split does not follow a semantic
boundary — a parser has to read both.** stderr carries the runtime and
lifecycle lines; stdout carries the one-shot setup lines and the remote-control
events. The `[STATUS] mrp` family is itself split: `artwork=` on stderr,
`path=` on stdout. stderr is unbuffered and every machine-readable stdout line
is flushed as it is written, but the two are separate buffers, so their
relative order is not guaranteed even when merged with `2>&1` — correlate by
content, never by arrival order. Human-readable `LOG_*` output shares stderr,
prefixed `[HH:MM:SS.mmm] <function>:<line>`; `--debug` changes only its
verbosity, never its stream.

| Line | Stream | Emitted |
|---|---|---|
| `[STATUS] route` | stdout | once, before any connect attempt |
| `[STATUS] capabilities` | stdout | once after connect, AirPlay 2 route only |
| `[STATUS] latency` | stdout | once after connect, AirPlay 2 route only |
| `[STATUS] mrp path=channel` | stdout | once after connect, only when type-130 is enabled (§8) |
| `[STATUS] mrp path=command` | stdout | on each change of the `/command` HTTP status |
| `[EVENT] remote command=` | stdout | device-originated remote-control press; a scrub carries `position_ms=`, a skip `interval_ms=` (negative skips back), a shuffle `enabled=` (`0` or `1`), a repeat `mode=` (`off`, `one` or `all`) |
| `[STATUS] connected` | stderr | once, when the session is up |
| `[STATUS] clock_ready` | stderr | after `connected`, then on material change until `state=ready` (§6) |
| `[STATUS] audio buffered_ms=` | stderr | once per start cycle, re-armed by FLUSH (§10) |
| `[STATUS] started` | stderr | exactly one per `ACTION=START` (§6) |
| `[STATUS] clock_verified` / `anchor_corrected` / `content_cut` | stderr | outcomes of a cold-commit clock verification (§6) |
| `[STATUS] flushed` (optional `head_unix_ms=`) | stderr | one per accepted `ACTION=FLUSH` (§10) |
| `[STATUS] REANCHOR` | stderr | the timeline was shifted to recover a gap |
| `[STATUS] playing` / `paused` | stderr | `ACTION=PLAY` / `ACTION=PAUSE`, carrying `elapsed_ms=` |
| `[STATUS] stopped` | stderr | `ACTION=STOP`, once the receiver session ended (§10); the process then exits 0 |
| `[STATUS] mrp artwork=` | stderr | every artwork attempt (§8) |
| `[STATUS] announce_started at_unix_ms= duration_ms=` | stderr | once per armed clip: its first sample was committed, at the reported audible instant (§6a) |
| `[STATUS] announce_done` (optional `cancelled=1`) | stderr | the clip and its tail ramp finished — or were cancelled (§6a) |
| `[STATUS] replaced requested_bytes= late_bytes=` (optional `head_unix_ms=`) | stderr | one per accepted `ACTION=REPLACE` (§6b) |
| `[STATUS] eof` | stderr | the stdin input ended |
| `[STATUS] standby_timeout ms=` | stderr | one per accepted `STANDBY_TIMEOUT_MS`, carrying the bound in effect |
| `[STATUS] idle_timeout` | stderr | the orphan timer or a park's own bound fired; the process then exits 0 |
| `[STATUS] receiver_closed` | stderr | the receiver closed the session's RTSP connection (§10); the process then exits 0 |
| `[STATUS] error code=` | stderr | immediately before the `[ERROR]` line (§3a) |

The utility modes print `CREDENTIALS: <192 hex>` (`--pair-setup`) and
`cliairplay <version> check` (`--check`) on stdout; the pair-setup PIN prompt
goes to stderr precisely so the credentials line stays clean.

**Route and capabilities.**

```
[STATUS] route protocol=<raop|airplay2> flow=<legacy|native|raop-compat> timing=<ptp|ntp> buffered=<0|1>
[STATUS] capabilities requested=0x<hex> realtime_formats=0x<hex> realtime_known=<0|1> buffered_formats=0x<hex> buffered_known=<0|1> aac_formats=0x<hex>
```

`route` reports the resolved route (§2) before the first connect attempt, so it
describes a session that then fails to connect just as well as one that
succeeds, and its `timing=` is route intent rather than effective timing — a
PTP session that falls back to the NTP responder still reports `timing=ptp`
while `[STATUS] clock_ready` reports `mode=ntp`. `buffered=1` means the route
resolved to the buffered stream (§9). `capabilities` carries the session's
`audioFormat` and the device's advertised format tables (§7); a
`*_known=0` means the device published no such table, and `requested=0x0` on
the RAOP-compat flow, which never reads `/info`. Both tables are evidence, not
proof — hardware understates and overstates them (§11). `aac_formats` is what
`--codec aac` can send this receiver (§7), whether it was asked for or not; 0
means it would get ALAC. When `requested` is an AAC-LC code the session runs on
the buffered stream, whatever `route` said before the connect.

**MediaRemote paths.** `[STATUS] mrp path=command status=<http>` is the
`POST /command` status, edge-triggered: it prints only when the status changes
to a new positive value, so a healthy session emits one `status=200` and
nothing further. `[STATUS] mrp path=channel status=<0|1>` reports whether the
type-130 channel came up and appears only when that channel is enabled at all
(§8), so a stock session never sees it.

**REANCHOR.**

```
[STATUS] REANCHOR shifted_frames=<u64> total_shifted_frames=<u64> sample_rate=<hz>
```

The timeline was padded forward to recover a gap: PCM starvation (the feed
produced nothing within the read window) or a delivery stall (the head lapsed
at or behind the wall clock through a process freeze or a network dropout).
Both counts are in PCM frames — divide by `sample_rate` for seconds — where
`shifted_frames` is this event alone and `total_shifted_frames` is **cumulative
since the last START, not since process start**, because a commanded start
zeroes the drift baseline on both sides. Native AirPlay 2 only, and only while
streaming. Repeated recovery while a pad is still draining folds into the pad
already queued, so one stall produces one line rather than a stream of them.

**Orphan idle timeout.** A 120 s safety net ends a session nobody is driving.
It arms when the session is created (so, at connect), on `ACTION=STANDBY`, on
each successful `ACTION=FLUSH` — a FLUSH whose transport leg fails does not
re-arm it — and when the input closes. Only a successful `START` disarms it,
and a `START` after the input closed re-opens the window rather than disarming
it for good, so a caller that keeps commanding is never cut off. On expiry the
binary emits `[STATUS] idle_timeout` and the process exits 0, with no
`[ERROR]` and no `[STATUS] stopped`; a session that connects and never
receives a `START` ends exactly this way, and so does one played to EOF and
then abandoned. In that second case the line reaches nobody but a human reading
the raw log: Music Assistant's reader treats `[STATUS] eof` as terminal and has
stopped parsing long before the timeout fires.

A park can be given a longer bound of its own with `STANDBY_TIMEOUT_MS=<ms>`:
while the session is in `ACTION=STANDBY` it ends after that bound instead of
120 s. Every other idle state (before the first `START`, after a `FLUSH`,
after the input closed) keeps the 120 s net, and so does a park whose input
closes, so a long bound never keeps a session alive after its caller is gone.

The EOF arming is keyed on the input CLOSING, not on the drain finishing or
the ring emptying. A closed stdin is the end of the whole feed — a warm
seek/next is a `FLUSH`, which keeps the writer open — so no later audio can
reach the session and what remains is a bounded playout of the ring and the
receiver's queue. Keying it on the close also covers a session that was paused
when the input closed, where the audio loop never reads and so never observes
the ring run dry. `ACTION=PAUSE` on its own does not arm the timer: a paused
session is still being driven and routine pauses outlast 120 s, while a caller
that dies while paused closes its end of stdin and arrives as the EOF case.
