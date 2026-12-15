# AES67eleven — technical notes

Details behind the [README](README.md): architecture, stream API, monitor and
player, packaging, conformance.

## Architecture

```
Apps ──play──▶ [AES67 Out] ─loopback─▶ daemon ─▶ RTP sender (PTP-paced) ─▶ network
Network ─▶ RTP receiver ─jitter buffer─▶ daemon ─▶ [AES67 In] ─loopback─▶ apps record
        Daemon: PTP slave ─▶ clock discipline (custom property) ─▶ driver clock
        Daemon: NMOS IS-04/05 node · IS-08 · IS-12/BCP-008 · IS-13 · web UI
```

- **`AES67VSC.driver`** (AudioServerPlugIn, runs inside coreaudiod): **one visible
  device "AES67eleven"** (64 in / 64 out, 48 kHz, Float32) for apps — output goes to
  the network (TX), input comes from the network (RX). Internally there is an
  additional **hidden bridge device** (`AES67VSC:Bridge`,
  `kAudioDevicePropertyIsHidden`) the daemon attaches to; both are cross-wired
  through timeline rings and share one zero-timestamp generator (identical sample
  clock). **The device clock is PTP-disciplined**: the daemon measures d(PTP)/d(host)
  with its IEEE 1588 slave and publishes the rate ~1×/s through a custom property
  (`'ptpS'`) into the driver; the driver's zero timestamps slew towards it
  (±500 ppm clamp, ≤2 ppm per period). No resampling in the audio path — samples run
  1:1 on the media clock. Without daemon/lock: holdover at the last known rate.
- **`aes67vsc-daemon`** (LaunchAgent, no root): PTP slave (slave-only, BMCA, E2E),
  RTP TX/RX (L24/L16, 1 ms ptime, ST 2022-7 legs), NMOS node, web UI.
- **TX capture path**: the driver's IO thread writes all 64 output channels into a
  lock-free ring in POSIX shared memory (`/aes67eleven.tx1`, 16384 frames); the
  daemon maps it read-only and drains it every 1 ms into the per-sender rings. No
  IPC per block, so the app's buffer size and the channel count do not matter. Each
  sender ring keeps a 2 ms cushion against scheduling jitter and gives surplus
  latency back after 20 s without need. If the mapping is refused, the daemon
  falls back to draining through a custom property (`'capP'`, only the channels
  in use; `'capT'` on older drivers). `device.capture_path` and
  `device.capture_driver` in `/api/status` show which path is active and why.

## Installer package (maintainers)

```bash
scripts/package.sh --notarize   # dist/AES67eleven-<version>.pkg, universal (arm64 + x86_64)
```

Builds, signs with hardened runtime and wraps everything into a signed installer
package that sets up the driver, the app and the LaunchAgent. Needs a
"Developer ID Application" and a "Developer ID Installer" certificate in the
keychain, and for `--notarize` a notarytool keychain profile named
`aes67eleven-notary` (`xcrun notarytool store-credentials`). Without the flag
the package is signed but not notarized — fine for your own Macs only.

## Sending / receiving

- **Sending**: route app output to the device → an NMOS sender streams its mapped
  channels as L24 multicast.
- **Receiving**: patch a receiver via IS-05 (SDP as transport_file) or connect it in
  the web UI → the stream appears on the device input for recording.

## Dynamic streams on the 64-channel matrix

AES67 limits a single stream at 48 kHz / 1 ms / L24 to 8 channels; the 64 device
channels are served by **dynamically created senders/receivers** (up to 64 each) with
free channel mapping:

- **Create/remove at runtime** (web UI or API): `POST /api/action/stream-add`
  `{type: "sender"|"receiver", channels, channel_offset or channel_map, label}` ·
  `stream-remove` `{type, index}` ·
  `stream-map` `{type, index, channel_map: [0-based device channels]}`.
- **Matrix routing**: a per-stream `channel_map` routes stream channel i onto device
  channel map[i] — arbitrary, including non-contiguous channels (e.g. a mono stream
  onto channel 33). Without a map, the contiguous block `channel_offset`+`channels`
  applies.
- Every stream carries a persistent `uid` in the config → **NMOS UUIDs stay stable**
  regardless of what is created or removed next to it. Newly created streams get
  deterministic slot uids (`tx-N`/`rx-N`), so deleting and re-creating a stream
  yields the same UUID again. `uid: "legacy"` = the v1 IDs (existing controller
  routes stay valid).
- A topology change is a short soft rebuild: streams stop, NMOS re-registers all
  resources, removed ones are DELETEd from the registry, IS-12 monitors are
  re-enumerated (controllers reconnect). Running streams are interrupted for a few
  seconds.
- Audio path: IOProcs read the tap lists as atomically swapped snapshots — no lock
  on the realtime path.
- Old configs (single sender or fixed slots) are migrated at startup.
- **Web UI**: the "Streams" page shows every sender and receiver as a **tile**
  (add via the "+" tile, remove on the tile itself). Routing is deliberately
  simple: per tile you choose the number of channels (senders) or the maximum
  number of channels (receivers) and the **first device channel** on the 64-channel
  device — the block maps contiguously (a map set through IS-08 that is not a
  block shows as "custom map"). Labels edit in place (via IS-13), a
  "Details" view offers transport settings, SDP, the NMOS sender browser and
  manual SDP connect. (The API still accepts arbitrary `channel_map`s.)
- **Tags** (IS-13) show on the tiles and edit on the "Details" view of a sender
  or receiver and, for node and device together, under "Setup & PTP". A tag is
  a name with comma separated values; changes apply right away, reach the
  registry and do not interrupt the stream. Tags set by a controller appear
  here as well. Source and flow tags are only reachable through IS-13.
- The daemon runs as **"AES67eleven.app"** (`/Applications`) with a **menu bar
  icon**: status line (PTP/TX/RX), "Open web UI", "Quit" (clean stop; launchd only
  restarts after crashes, not after a deliberate quit). Double-clicking in Finder
  starts the app, or opens the web UI when it is already running. The installer
  build is signed with a Developer ID; source builds use the local identity
  "AES67 VSC Signing" so the "Local Network" grant survives updates.
- **ST 2022-7**: set `network.interface_secondary` (e.g. `en5`) → senders duplicate
  onto leg 2 (`multicast_secondary`), receivers merge seamlessly (`a=group:DUP`),
  and the PTP analyzer compares amber/blue via **meta BMCA** (PTP page of the web
  UI). Interface changes apply at runtime.
- **Address changes**: a stream's sockets belong to the address its interface
  had when the stream started. When a stream interface shows a new address (new
  network, DHCP change, dock plugged back in), the daemon reopens all senders
  and lets connected receivers join their groups again, within about a second.
  The PTP client does the same for its own sockets, and what it had measured
  over the old path is dropped. While the PTP interface has no IPv4 address
  (dock not up yet, DHCP pending) the client joins nothing and sends no
  Delay_Req: a join without an address would land on the system's default
  interface - on a Mac with Wi-Fi in the same subnet that is Wi-Fi, where the
  grandmaster's messages arrive late and unevenly. PTP messages that come in
  on an interface other than the configured ones are ignored.
- **SAP** (RFC 2974, group `239.255.255.255` port `9875`), switched under
  "Setup & PTP" (`sap.announce`, `sap.listen`, both on by default, applied
  without a restart):
  - *Announce*: every sender that is on air is announced right away and then
    every 30 s, and withdrawn with a deletion packet when it stops, when its
    SDP changes or when the service stops. With two interfaces each network
    gets the plain single-stream SDP of the leg that leaves there, not the
    `a=group:DUP` description — gear that finds streams through SAP rarely
    understands it. A sender is only announced once PTP has locked.
  - *Discovery*: announcements from other devices are listed on the receiver's
    "Details" view with format, address and origin, and connect with one
    click (the same path as a pasted SDP). An entry goes when its deletion
    packet arrives, or after five missed announcements (150 s at least). The
    two legs of an ST 2022-7 stream show as two entries; a stream that was
    heard on the second network only is received on the second interface.

## Monitor mode (listen to received audio locally)

The daemon can route the receiver's monitor channels (monitor matrix in the UI,
`receiver.monitor_left/right`) directly to a local output device:

- UI: **"Monitor"** button on the receiver page, or config: `monitor.enabled`
  (bool), `monitor.device` (`"default"` | device name, e.g.
  `"MacBook Air Speakers"` | device UID), `monitor.gain_db`.
- With several output devices attached, prefer setting the **device name
  explicitly** — `default` is resolved when the monitor starts and does not follow
  later changes of the system output.
- The monitor path runs on the output device's crystal (not PTP): drift is absorbed
  by trim/silence — meant for listening, not as a synchronous output.

## Speaker receiver (a receiver that plays on the Mac's speakers)

One receiver can play on the speakers of the Mac instead of landing on the
device channels: "Add speaker receiver" on the Streams page. It is a normal
receiver towards the network — its own NMOS receiver, connectable through
NMOS, SAP or a pasted SDP — with up to two channels (a mono stream plays on
both sides).

- The switch on its tile turns the speakers on and off without disconnecting
  the stream (`receivers.N.speaker_on`).
- The output device only runs while that receiver is connected and switched
  on. It is the built-in speakers by default (`speaker.device`: `"builtin"` |
  `"default"` = system output | device name | device UID), level through the
  Mac's volume keys or `speaker.gain_db`. The device is switched to 48 kHz if
  it runs on another rate.
- Like the monitor, this path runs on the speakers' crystal, not on PTP: meant
  for listening, not as a synchronous output. Not available on the Linux
  gateway.

## Player

The web UI has a **Player** tab with 4 decks: upload WAV/MP3 (decoded to 48 kHz on
load), play/pause/stop, loop, **auto-play on service start**, gain, free choice of
the L/R target channels on the 64-channel matrix, seek. The players mix onto the TX
bus — every sender whose matrix covers those channels streams them as AES67.

## Linux / Docker gateway

The same daemon builds on Linux as `aes67vsc-gateway` (no Core Audio): player,
matrix, NMOS, PTP, ST 2022-7 — a headless AES67 playout/monitoring node.

```bash
cd docker && docker compose up -d       # or: image gemini2350/aes67eleven-gw:latest
```

Mandatory: `network_mode: host` (multicast/PTP/DNS-SD); recommended:
`cap_add: [SYS_NICE]` plus an rtprio ulimit for stable packet pacing. Config lives
in the volume at `/data/config.json` (see `docker/config.example.json` — set a
unique `uuid_seed` per host!). Uploaded player files go to `web.audio_files_path`,
by default `audio-files` next to the config. Mount the same folder or volume to
`/data` when you recreate the container, otherwise it starts empty. Note: inside a VM, PTP suffers from vCPU stalls; the
servo is hardened against them, but bare metal remains clearly better.

## NMOS / AMWA conformance

- IS-04 v1.3 (Node), IS-05 v1.1 (Connection), IS-09 v1.0 (System, as a client),
  IS-12/MS-05 (Control, WebSocket),
  **IS-13 v1.0 (Annotation)** — labels/descriptions/tags of node, device, senders,
  receivers, sources and flows can be changed by controllers and persist;
  BCP-008-01/-02 monitors with statusReportingDelay per spec; BCP-002-02 asset tags
  (read-only via IS-13).
- **Finding the registry and the System API**: unicast DNS-SD in the DNS search
  domains (`_nmos-register._tcp`, then `_nmos-registration._tcp`; `_nmos-system._tcp`),
  best `pri` first; a registry typed into the settings takes precedence. One
  lookup for macOS, Linux and iOS (`common/nmos/dnssd`): domains and name servers
  come from the system resolver, which also works where there is no
  `/etc/resolv.conf`. On macOS the search domains of *every* network service are
  asked as well, each at its own name servers — the system resolver only knows the
  primary service, so a registry announced in the domain of the media interface
  was missed while Wi-Fi was primary (up to 0.3.8). No mDNS. Registries that
  announce another version than v1.3 or `https` are left out. A name server that
  does not answer costs seconds; the lookups run on a thread of their own, so a
  node that is being stopped does not wait for them.
- **IS-09 v1.0 (System API, client side)**: at start the node looks for a System
  API, reads `/x-nmos/system/v1.0/global` and takes from it
  - `is04.heartbeat_interval` — seconds between two heartbeats to the registry
    (5 without),
  - `ptp.domain_number` — the PTP domain. **It wins**: auto domain is off and the
    node's own domain field is ignored for as long as a System API gives one, also
    when that domain is silent and another one carries announces,
  - `ptp.announce_receipt_timeout` — a PTP master is dropped after that many of
    its own announce intervals without an announce, never under 0.5 s (6 s flat
    without).

  `syslog`/`syslogv2` are shown, not used: the node has no syslog output. System
  APIs with another version or `https` are left out; of several the best `pri` is
  taken, equal ones at random, and the next one when it answers 5xx or not at all.
  Beyond what IS-09 asks (once per start): the resource is read again every 30 s,
  so a change there arrives without a restart; after three failed reads another
  System API is looked for, and when none is left the values are given back and
  the node's own settings apply again. Without a System API the node keeps
  looking, every 20 s at the most, and at once when its addresses change. The
  start waits up to 3 s for the first answer, so the clock does not lock onto the
  wrong domain first. System id and version are kept in the config
  (`nmos.system_seen`); a change since the last start is logged. Switch:
  `nmos.use_system_api` (Settings → NMOS → System API), on by default.
- Every resource owns its label, description, tags and IS-04 version: patching
  one never changes another. Unset labels fall back to fixed names
  ("AES67eleven sender 1"), they do not follow the device or sender label. New
  streams are named once when they are created.
- IS-13 limits, sizes in bytes of UTF-8: label, description, tag name and tag
  value up to 1024 each; 32 user tags per resource, 16 values per tag; request
  body up to 1 MiB. Anything beyond is rejected with `500` and changes nothing.
- BCP-002-02 tag names are versioned (`urn:x-nmos:tag:asset:…/v1.0`); node and
  device carry manufacturer, product and instance-id, the device also function.
- IS-13 test suite (garethsb `is-13-annotation-tests`): **0 fails**.

### IS-08 channel mapping

`/x-nmos/channelmapping/v1.0/` on the NMOS port, advertised on the device as
`urn:x-nmos:control:cm-ctrl/v1.0`. It controls the same routing as the stream
tiles in the web UI; a change on either side shows on the other.

| | id | channels | routable from |
|---|---|---|---|
| Input | `playout` | 64: what apps play to the device (and the players) | |
| Input | `rx-…`, one per receiver | the receiver's channels; `parent` is the receiver | |
| Input | `player-1` … `player-4` | 2 each: left and right of a file player | |
| Output | `record` | 64: what apps record from the device | the receivers, or unrouted |
| Output | `tx-…`, one per sender | the sender's channels; `sourceid` is its source | `playout`, a player, or unrouted |

- Stream ids derive from the stream's persistent `uid`, so they stay the same
  while the stream exists. A sender that plays a built-in test signal instead of
  the device has no output.
- A player reaches a sender in two ways: mixed onto a device channel pair (the
  "Channels" selector on the player page, it adds to what apps play there), or
  routed to a sender directly through IS-08. Set "Channels" to "Off" to use
  only the direct route.
- Every input can be reordered freely (`reordering: true`, `block_size: 1`). One
  receiver channel can feed several record channels; an unrouted channel is silence.
- Activations: immediate, scheduled relative and scheduled absolute (TAI). An
  output with a pending activation answers `423` to further requests. A map is
  applied while the streams keep running; senders and receivers are not restarted.
- An activation gives the device a new IS-04 version, and the source of every
  changed sender output too. Its channel labels follow the map (`Ch 3`,
  `Player 1 L`, `Unrouted`).
- The map is stored per stream as `channel_map` in the config. A sender entry is
  a device channel (0 to 63), a player channel (64 to 71: player 1 left, right,
  player 2 left …) or `null`. A receiver entry is a device channel, `null`, or a
  list of device channels. Maps set in the web UI may overlap: the later
  receiver is heard while it delivers audio, and IS-08 reports it as the owner.
  An IS-08 activation on `record` rewrites the receiver maps without overlap.
- AMWA nmos-testing IS-08-01 and IS-08-02: **0 fails** (the re-ordering and block
  constraint tests do not apply, no input has such a constraint).

## Verification

- Host test `tests/is09_test.cpp` (`cmake -DAES67_BUILD_TESTS=ON`, then `ctest`):
  the DNS-SD lookup and the IS-09 client against a DNS server and System APIs on
  the loopback interface — priorities, unusable and silent ones, a change of the
  resource, failover, giving the values back. Nothing leaves the machine.
  `tests/fake_dns.h` is that DNS server, for other host tests too.
- AMWA nmos-testing IS-09-02 against the Linux gateway, unicast DNS-SD: the four
  tests that apply pass; the two mDNS tests do not apply (no mDNS), the last one
  is a manual check.

- `api/status` provides PTP offset/rate (`ptp.rate_ppm`), sender pacing
  (`late_avg_us`/`late_max_us`), ring fill levels (`device.*`), driver clock echo
  (`device.clock` = "ppb locked updates").
- On-wire check: `tcpdump -i en6 -w cap.pcap udp port 5004`, then analyze the
  capture with an AES67 PCAP tool.

## Limitations

- 48 kHz only, no SAP (discovery via NMOS/SDP), max. 8 channels per stream
  (AES67 MTU).
- Software PTP: sub-ms phase (good enough for the media clock), no hardware
  timestamping.
- LaunchAgent = runs only while a user is logged in.
