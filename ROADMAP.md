# libmbt Roadmap

## Phase 0: Foundation (complete)

- [x] Bencode parser (fuzz-tested, ASan-clean, leak-free, sorted dict keys)
- [x] Bitmap (`mbt_bitmap` — bit-accurate, bounds checked)
- [x] Infohash type (refcounted)
- [x] LSD multicast (BEP 14)
- [x] Event loop abstraction (sd-event + libevent, caller-owned loops)
- [x] Buffered connection abstraction (mbt_conn, async writes)
- [x] Wire format helpers (pack.c)
- [x] Meson build with backend selection, -Dtests=false option
- [x] Logging subsystem (component mask, stderr/syslog/custom, MBT_LOG_ALL)

## Phase 1: Clean layering (complete)

- [x] Peer state machine (peer.c) — callbacks up, commands down
- [x] Torrent coordinator (torrent.c) — piece state, SHA1, storage, picker
- [x] Session (session.c) — torrent list, async connect, LSD/DHT integration
- [x] Storage backends: file (multi-file) + memory (testing)
- [x] Pickers — sequential + random (default: random)
- [x] Request timeout, peer banning (hash failures), endgame mode
- [x] Peer database (peerdb.c) — RB tree, state/source/backoff, torrent-owned
- [x] Out-of-order block assembly (per-piece bitmap tracking)
- [x] Bounded memory: one active piece per peer, strict enforcement
- [x] Metainfo API (parse, create, encode, accessors, auto piece-length)

## Phase 2: Discovery (complete)

- [x] Magnet URI parser
- [x] HTTP tracker client (BEP 3) — via caller HTTP hook
- [x] UDP tracker client (BEP 15) — async, built-in
- [x] UDP tracker server (BEP 15) — HMAC connection_id, shared store
- [x] HTTP tracker server (BEP 3) — minimal, shared store
- [x] Tracker server scrape (BEP 15, BEP 48)
- [x] Auto-announce from announce-list (BEP 12), re-announce timer
- [x] PEX receive (BEP 11)
- [x] DHT (BEP 5) — full Kademlia: routing, lookup, announce, storage, stable ID
- [x] DHT periodic re-lookup (5 min), runtime enable/disable
- [x] LSD listener + announcer (opt-in, runtime toggle)

## Phase 3: Seeding + incoming (complete)

- [x] Listen socket — async accept, route by infohash, enforce max_peers
- [x] Respond to piece requests (read from storage, send)
- [x] Serve BEP 9 metadata requests
- [x] Send bitfield on peer activation
- [x] Resume: SHA1 verify existing pieces on startup
- [x] HAVE broadcast on piece completion
- [x] Metadata retry from multiple peers (resilient to disconnects)
- [x] Immediate piece reassignment on peer choke
- [x] Choking algorithm (BEP 3: top-4 + optimistic every 30s)

## Phase 4: Protocol extensions (mostly complete)

- [x] BEP 6 Fast Extension — HAVE_ALL, HAVE_NONE, REJECT, ALLOWED_FAST
- [x] Deferred HAVE_ALL (applied when piece_count becomes known)
- [x] REJECT handling — instant piece failover
- [x] Drop unsolicited/duplicate piece data
- [x] Named protocol constants (no magic numbers)

## Phase 5: API polish (complete)

- [x] All symbols namespaced `mbt_*`, internals hidden (linker script + visibility)
- [x] Headers in `mbt/` — `#include <mbt/mbt.h>`
- [x] `mbt_ev_new_default()` — backend-agnostic
- [x] DHT/LSD enable/disable at runtime, order-independent
- [x] Custom DHT bootstrap nodes
- [x] Piece map accessor for GUI/TUI
- [x] Safe bencode constructors, sorted dict keys
- [x] `mbt_metainfo` API — parse/create/encode
- [x] `mbt_session_add_torrent_buf` — add torrent from memory
- [x] Shared tracker store (UDP + HTTP see same peers)
- [x] Man page infrastructure (mdoc format, check-docs.sh validator)
- [x] Tools: all use getopt, -h/--help

## Phase 6: Production hardening (in progress)

### Immediate (spec compliance, small)

### Short-term (infrastructure)
- [x] Configurable timers (all hardcoded intervals exposed via mbt_timers struct, in ms)
- [x] NAT traversal — PCP client (RFC 6887, MAP opcode, auto-refresh)
- [x] PCP wired into session (auto-map on startup, retry on failure, -P in mbt-get)
- [x] PCP gateway auto-detect (Linux /proc/net/route, BSD sysctl routing table)
- [x] Rarest-first picker (three-phase: random first → rarest → endgame)
- [x] Anti-snubbing (peer silent → stop requesting, auto-unsnub on data)
- [x] MBT_API visibility macro (-fvisibility=hidden, explicit exports)
- [x] sys/queue.h refactor (SLIST for all linked lists, TAILQ for bencode)
- [x] Tracker stats snapshot API (mbt_tracker_store_stats)
- [x] DHT: reject bogus nodes (0.0.0.0, port 0)
- [x] Dual-stack IPv6 (net.c helpers, all sockets v6 clean, IPV6_V6ONLY=1)
- [x] Tracker re-announce jitter (prevents thundering herd)
- [x] Libevent backend fix (re-fire readcb on watermark change)
- [x] SIGPIPE-safe tracker HTTP (MSG_NOSIGNAL on send)
- [x] OpenBSD portability (TAILQ for bencode dict, send() for connected UDP)
- [x] FreeBSD portability (sha.h compat, libmd linkage)
- [x] BEP 5 PORT message (send/receive DHT port, bootstrap from peers)
- [x] Async HTTP tracker callback API (non-blocking design)
- [x] DHT query rate limiting (20/sec, burst 40)
- [x] Multiple active pieces per peer (configurable, default 4)
- [x] Self-connection rejection (peer_id comparison)
- [x] HAVE broadcast for resumed pieces after metadata arrives
- [x] Torrent state API (init/downloading/stalled/seeding)
- [x] Rate limiting (token bucket, session + per-torrent, configurable at runtime)
- [x] Ephemeral ports (listen_port=0, mbt_session_listen_port, mbt_tracker_server_port)
- [x] Peer source tracking (enum mbt_peer_source, accessor, string helper, TUI column)
- [x] Peer deduplication (outbound by address, incoming by peer_id)
- [x] Skip outbound connects when seeding (100% complete)
- [x] LSD batched announce (multiple infohashes per packet, BEP 14 compliant)
- [x] LSD instant announce on add_infohash
- [x] Storage error propagation (open failures surface to caller)
- [x] Metainfo parser bounds checking (fuzz-hardened)
- [x] Dynamic per-peer request pipeline (slow-start: PIPELINE_INIT→PIPELINE_DEPTH)
- [x] Auto-scale max_pieces_per_peer to fill pipeline
- [x] Skip drive_peer mid-piece once pipeline covers a full piece (steady-state)
- [x] BEP 10 v field — send/receive client version string
- [x] Solaris/illumos portability (poll backend, -lsocket/-lnsl, __EXTENSIONS__)
- [x] poll(2) connection backend (conn_poll.c) for platforms without libevent/sd-event
- [x] peerdb RB tree replaced with portable SLIST hash (drop libbsd-overlay)
- [x] struct iovec replaced in be.h with plain {uint8_t*, size_t}
- [x] err.h removed from library code (lsd.c)
- [x] syslog isolated to optional log_syslog.c (not needed on embedded)
- [x] pack: type-safe cursor API replacing varargs mbt_pack/mbt_unpack
- [x] DHT: rewrite routing table with split buckets + SLIST
- [x] DHT: BEP 51 sample_infohashes (server-side)
- [x] DHT: BEP 5 token validation for announce_peer
- [x] mbt-tui: ncursesw for UTF-8, SIGWINCH resize, scrolling, IPv6 display
- [x] OpenBSD CI (Gitea Actions workflow)
- [x] soversion 0, install targets for tools and library
- [x] 100% man page coverage (check-docs.sh with mandoc lint)

### Medium-term (swarm quality)
- [x] Tracker store: servers expire stale peers on a timer
- [ ] HTTP tracker server: IPv6 support (compact6, dual-stack listen)

### Tracker server scale (target: one million torrents)
- [x] Store: small peer arrays that grow on demand, not 200 inline slots per torrent
- [x] Store: hash table that grows, not 256 fixed buckets
- [x] Store: configurable torrent limit, not a fixed 4096
- [x] Store: incremental gc, a part of the table per tick
- [x] Store: running seeder and leecher totals for mbt_tracker_store_stats
- [x] Configurable announce interval (clients add the jitter)
- [x] HTTP server: queue at the cap (the kernel holds new connections)
- [ ] HTTP server: more than 256 connections
- [ ] Load test: one million torrents, announce rate through `mbt-tracker`
- [ ] Persistence: optional `-Dsqlite`, batched writes of `downloaded`, separate from live swarms
- [ ] Measure one session with thousands of torrents

### Many torrents in one session
- [x] DHT: queue lookups per session, downloads before seeds
- [ ] DHT and trackers: one scheduler with a budget per service
- [ ] Spread each due time over the refresh window
- [ ] Limit the torrents that announce at one time, and rotate the rest
- [ ] Longer refresh for idle seeds
- [ ] Rate that scales with the torrent count, with a hard cap

### Storage compatibility
- [ ] Clean unsafe metadata paths like other clients, not refuse the torrent
- [x] `path.utf-8` and `name.utf-8`: prefer them over `path` and `name`
- [x] Duplicate paths inside one torrent: rename or refuse
- [x] File names over 255 bytes: shorten and keep the extension
- [x] BEP 52 v2 and SHA-256 infohash
- [x] Move a torrent between storages

### BEP 52 gaps
- [x] v2 and hybrid torrents, merkle piece layers, hash request and reply
- [ ] Incoming peer on the v1 infohash of a hybrid: upgrade to the v2 swarm
- [ ] Answer hash requests for layers other than the piece layer
- [ ] LSD: announce the v2 infohash too
- [x] Refuse a torrent with more than 4M pieces

### Longer-term (enterprise/embedding)
- [ ] Event + policy callback infrastructure on session/tracker configs
- [ ] Tracker policy callbacks (accept/reject announce, infohash whitelist)
- [ ] Tracker resource limits (max peers/torrent, max torrents, eviction)
- [ ] Session peer accept/reject callback
- [ ] Per-torrent feature toggles (DHT/PEX/LSD enable per torrent)
- [x] Totals: bytes up and down, hash failures, per torrent and session
- [ ] Metrics/audit hooks (peer churn)

## Phase 7: Testing

- [x] Unit tests: bencode, bitmap, pack, hex, infohash, magnet, picker, peerdb, metainfo
- [x] Integration: e2e, tracker server (UDP), DHT localhost, resume, partial resume
- [x] Magnet flow, multi-peer, choke cycling, LSD, picker coverage
- [x] Shared tracker store test (UDP+HTTP same store)
- [x] ASan clean (43/43), valgrind clean (42/43 — ratelimit timing-sensitive), zero leaks
- [x] PCP client test (stub server, refresh verification)
- [x] Rarest-first picker test (two-seeder, availability preference)
- [x] Anti-snubbing test (dead seeder + working seeder)
- [x] Hash failure + peer ban test (corrupt seeder, ban after 5)
- [x] Endgame mode test (10 pieces, 2 seeders, endgame triggers)
- [x] Swarm scaling test (parameterized: direct + tracker, up to 100 leechers)
- [x] IPv6 test (peer-to-peer, tracker, DHT over ::1)
- [x] Conn layer test (both backends: watermark, write, large transfer, callbacks)
- [x] Passes on Linux (gcc + clang), OpenBSD 7.9 (amd64 + riscv64), FreeBSD 15.0 (amd64)
- [x] Bitfield test (magnet peer resumes from disk, verifies HAVE propagation)
- [x] Peer source test (enum values, string conversion)
- [x] AFL fuzz targets: bencode, metainfo, LSD, DHT, magnet URI
- [x] AFL fuzz targets: torrent info, MSE, peer wire (v1, v2, BEP 6, BEP 10, BEP 9), uTP datagrams
- [x] AFL fuzz targets: tracker replies (HTTP, UDP), tracker server requests (UDP, HTTP)
- [ ] AFL fuzz targets: PCP and NAT-PMP replies, resume file
- [x] Test suite in about 8 s: ms timers and short timeouts in tests
- [x] Code coverage report (`coverage.sh`, meson coverage and gcovr)
- [x] uTP tests over real loopback UDP (utp, utp_robust with rx-hook loss/reorder)
- [x] Transport variants: swarm_utp_only / swarm_utp_mixed; e2e / e2e_utp / e2e_tcp
- [x] Live interop tested against transmission (libutp) over uTP — handshake parsed
- [x] HTTP tracker client test (`http_curl_test`)

## Phase 8: Tools

- [x] `mbt-get` — download by .torrent/magnet (-S -D -L -l -d flags)
- [x] `mbt-lsd` — LSD auto-replicate
- [x] `mbt-torrent` — create, show, magnet (uses metainfo API)
- [x] `mbt-dht` — standalone DHT lookup
- [x] `mbt-tracker` — UDP + HTTP tracker daemon
- [x] `mbt-pcp` — standalone PCP port mapping tool (-k for persistent)
- [x] `mbt-tui` — ncurses client (torrent list, peers, piece map, log panel)
- [ ] `mbt-tui`: persistent state in $XDG_DATA_HOME/mbt/ (bencode)
- [ ] `mbt-tui`: per-torrent download directory
- [ ] `mbt-daemon` — long-running daemon + DBus/control interface

### Persistent state (mbt_state)
- [x] Optional/pluggable — not required for oneshot clients or embedded
- [x] `mbt_state_open(dir)` / `mbt_state_close()` — caller chooses path
- [x] Per-torrent: `<infohash>.torrent` (raw info dict) + `<infohash>.resume`
- [x] `.resume`: trackers and web seeds
- [x] `.resume`: have bitmap, and no verify when the files did not change
- [ ] `.resume`: stats
- [ ] Session-level: `session.state` (peer_id, dht node_id, ~10 DHT bootstrap nodes — NOT full routing table)
- [x] Save through `mbt_state_ops`, after metadata and on completion
- [x] Restore at session start, through `enumerate`
- [x] Remove through `mbt_state_ops`
- [ ] `mbt_state_move(st, infohash, new_path)` — relocate data + update state
- [x] Per-torrent storage path (`mbt_add_torrent_cfg`)
- [ ] Save/load peer hints for faster reconnection
- [x] Separate .torrent + .resume files per torrent
- [ ] Tools pick the path: `$XDG_DATA_HOME/mbt/` on Linux, `/sd/.mbt/` on ESP32
- [ ] Tunable save frequency (every piece, every N pieces, on shutdown only)

## Phase 9: Advanced protocols

### µTP transport (BEP 29) — implemented, interop-tested vs libutp/transmission
- [x] `utp.c` / `mbt/utp.h` — uTP multiplexer + stream layer
  - [x] 20-byte header parse/emit (type_ver, extension, conn_id, timestamps, wnd_size, seq_nr, ack_nr)
  - [x] Packet types: ST_DATA, ST_FIN, ST_STATE, ST_RESET, ST_SYN
  - [x] Connection state machine: IDLE → SYN_SENT/SYN_RECV → CONNECTED → FIN_SENT → DESTROY
  - [x] Connection-id direction per BEP 29 (initiator recv=X/send=X+1, SYN=X, data=X+1; acceptor recv=X+1/send=X) — verified on the wire vs transmission
  - [x] Shared UDP socket with DHT (internal udp_mux, first-byte demux: 'd'=DHT, uTP version-nibble)
  - [x] Multiplexer: hash table of sockets keyed by recv conn_id
  - [x] Send buffer + retransmit queue (in-place retransmit, no re-segmentation)
  - [x] Receive buffer: out-of-order reassembly → in-order stream
  - [x] Selective ACK extension (type 1)
  - [x] RTT estimator (rtt + rtt_var, Karn's algorithm)
  - [x] Timeout: max(rtt + 4*rtt_var, 500ms); SYN retransmit cap → connect timeout
  - [x] LEDBAT congestion control (base_delay min, off_target clamp, IW10, MIN_WINDOW floor)
  - [x] Implements `mbt_conn_ops` — plugs into peer.c unchanged
  - [x] Incoming SYN → `mbt_conn` handed to session accept path
  - [x] window_pkts is the single source of truth (queues/SACK/adv-wnd); validated session knob (cfg.utp.window_pkts)
  - [x] `struct mbt_utp_config`: window, stall timeout, connect timeout
  - [x] Batched sends (UDP_SEGMENT, else sendmmsg) and GRO reads in udp_mux
  - [x] Byte counters start 16 MiB before the 2^32 wrap, so each connection tests it
- [x] Session: try uTP first, fall back to TCP (peerdb utp_cap); per-peer transport visible (mbt_peer_transport_name, 'u' flag in tui)
- [ ] FIN eof_pkt wait: utp_handle_fin jumps ack_nr past gaps and signals EOF at once, so a FIN before a reordered tail truncates the stream (cosmetic for hash-checked torrents)
- [ ] ST_RESET for unknown conn_id (politeness/interop)
- [ ] RTT sampling from SACKed packets; reset timeout counter on receive (minor conformance)
- [ ] memory: reorder payloads into rbuf (metadata-only recv_queue); timer consolidation
- [ ] memory: lazy-allocate rbuf/sbuf/queues on first data, grow on demand (mbt_ringbuf); idle choked peers then cost ~1 KiB, not a full window
- [ ] cleanup: seq_lt/seq_le helpers for the (int16_t) wrap compares; sanity-check reply_micro against bogus peer timestamps; confirm all-or-nothing utp_conn_write matches the mbt_conn contract

### Message-stream encryption (MSE/PE)
- [x] DH key exchange + RC4 obfuscation, over TCP and uTP (`mse.c`, `mbt/mse.h`)
- [x] Policy: prefer with plaintext fallback, require, disable
- [ ] PEX: send and use the prefers-encryption flag (0x01)
- [ ] BEP 8 tracker peer obfuscation (a different feature from MSE)

### Holepunch (BEP 55)
- [x] `holepunch.c` / `mbt/holepunch.h`
- [x] Advertise `ut_holepunch` in BEP 10 extension handshake
- [x] Handle `rendezvous` message: forward `connect` to both peers
- [x] Handle `connect` message: initiate simultaneous uTP SYN to target
- [x] Handle `error` message: log and discard
- [x] Error codes: NoSuchPeer, NotConnected, NoSupport, NoSelf
- [x] Depends on uTP being implemented first

### DHT items (BEP 44)
- [x] Store items, serve get and put with tokens, signature check through a hook
- [x] Lua: local store, raw queries, bencode and sha1 helpers
- [x] Network client: get and put through a lookup (BEP 44)
- [ ] BEP 46 mutable torrents, BEP 49 helpers
- [x] ed25519 sign and verify
- [ ] Republish stored items

### HTTP seeding (BEP 19)
- [x] `url-list`, range hook, whole pieces, single-file torrents (`webseed.c`, `mbt/webseed.h`)
- [x] Multi-file torrents
- [x] Contiguous ranges in one request
- [ ] Start at the biggest gap
- [ ] A stalled server holds its piece until the low-speed limit, 30 seconds by default

### Connection edge cases
- [ ] Idle uTP peer with nothing unacked: found only at keepalive, about 130 seconds
- [ ] Fixed listen port with IPv4 UDP busy: warn at startup
- [ ] `mbt_ev_watch` on libevent: bufferevents hide the sockets

## Phase 10: Portability hardening

- [x] Replace peerdb RB tree (sys/tree.h) with portable SLIST hash — drop libbsd dependency
- [x] Remove need for libbsd-overlay on Linux (sys/queue.h sufficient)
- [x] Replace struct iovec in be.h with plain {uint8_t*,size_t} struct
- [x] Remove err.h usage from library code (errx/warnx → tools only)
- [x] Guard syslog.h behind optional log_syslog.c
- [x] poll(2) backend for Solaris/illumos and other platforms
- [x] Bring-your-own event loop documented + tested (ev_esp32 as reference, ESP32 port live)
- [ ] Reduce stack-heavy functions (4KB path buffers → 256)

## Phase 11: Performance

- [x] O(1) piece picker: bucket queue indexed by availability (replacing O(piece_count) bitmap walk)
- [x] O(1) peer lookup: mbt_peer_user pointer set at connect time (replacing O(N) scan)
- [x] Memory-efficient piece bookkeeping: 128-bucket hash table for active pieces only
- [x] Piece avail folded into bucket queue entries (avail[] array eliminated)
- [x] splitmix64 PRNG: single global state replaces per-call getentropy
- [x] pieces_hash: pointer into raw metadata buffer (eliminates per-piece copy)
- [x] Picker hotpath: ~4400× speedup (70µs → 16ns per pick on 24k-piece torrent)
- [x] SHA1Transform dominant at 89% CPU — correct bottleneck for fast peers
- [ ] OpenSSL SHA1 (SHA-NI): ~2.4× speedup over libmd on x86 with SHA extensions
- [ ] Incremental SHA-1: accumulate Update() per block, avoid full piece buffer at verify

## Phase 12: Seeding & transfer improvements

- [x] Fix PEX peers not triggering outbound connects from peerdb
- [x] Order peers by recent delivery (bytes_from) via O(1) TAILQ nudge — new-piece assignment favours proven peers; new peers insert at tail
- [ ] Seed-mode unchoking: unchoke all interested peers (not tit-for-tat)
- [ ] Send-side fairness: a busy seeder can monopolize its send window on a few
      connections and starve others (mbt<->mbt high-leecher hang/tail-slowness);
      fairly schedule pending_sends across peers
- [ ] Upload speed tracking per peer (rate, not just cumulative)
- [ ] mbt-tui: DOWN/UP columns in peer list
- [x] Persisted bitfield for resume without full re-hash
- [x] Async verify: time-bounded timer callback (10ms/tick, 1ms yield), on_verify_progress + on_verify_complete callbacks, mbt_ev_step() on all backends
- [x] ev_sd: timer accuracy 1µs (fixes 250ms coalescing that made verify 50× slower)
- [ ] Async disk I/O for upload under heavy load (stretch goal)

## Phase 13: Documentation

- [x] mbt.3 overview man page (architecture, lifetimes, threading model)
- [ ] Man pages for all public headers (check-docs.sh tracks coverage): `mbt_utp.3` is missing
- [ ] DESIGN.md kept current (test count, feature list)
