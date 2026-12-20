# libmbt Roadmap

Open work only. README.md lists what the library does, and `git log` has
the finished work.

Done: download and seed, DHT (BEP 5, 32, 44, 51), tracker client and server
over UDP and HTTP, PEX, LSD, magnets, the Fast Extension, uTP with LEDBAT,
MSE, holepunch, web seeds, v2 and hybrid torrents (BEP 52), PCP, rate
limits, resume state, the sd-event, libevent and poll backends, the tools,
the Lua module, fuzz harnesses for each parser, and the ports to OpenBSD,
FreeBSD, illumos and ESP32.

## Tracker server

- [ ] HTTP server: IPv6 (compact6, dual-stack listen)
- [ ] HTTP server: more than 256 connections
- [ ] Load test: one million torrents, announce rate through `mbt-tracker`
- [ ] Persistence: optional `-Dsqlite`, batched writes of `downloaded`,
      separate from live swarms
- [ ] Policy callbacks (accept or reject an announce, infohash whitelist)
- [ ] Resource limits (peers per torrent, torrents, eviction)

## Many torrents in one session

- [ ] Measure one session with thousands of torrents
- [ ] DHT and trackers: one scheduler with a budget per service
- [ ] Spread each due time over the refresh window
- [ ] Limit the torrents that announce at one time, and rotate the rest
- [ ] Longer refresh for idle seeds
- [ ] Rate that scales with the torrent count, with a hard cap

## Seeding and transfer

- [ ] Seed-mode unchoking: unchoke all interested peers, not tit-for-tat
- [ ] Send-side fairness: a busy seeder can fill its send window on a few
      connections and starve the others; schedule pending_sends across
      peers
- [ ] Upload rate per peer, not only the total
- [ ] Async disk I/O for upload under heavy load
- [ ] OpenSSL SHA1 (SHA-NI): about 2.4 times libmd on x86
- [ ] Incremental SHA-1: update per block, with no full piece buffer at
      verify

## Storage and BEP 52

- [ ] Clean unsafe metadata paths like other clients, not refuse the torrent
- [ ] Smaller stack frames: 4 KiB path buffers
- [ ] Incoming peer on the v1 infohash of a hybrid: upgrade to the v2 swarm
- [ ] Answer hash requests for layers other than the piece layer
- [ ] LSD: announce the v2 infohash too

## Persistent state (`mbt_state`)

- [ ] `.resume`: stats
- [ ] `session.state`: peer_id, DHT node id, about 10 DHT bootstrap nodes,
      not the full routing table
- [ ] `mbt_state_move(st, infohash, new_path)`: move the data and update
      the state
- [ ] Save and load peer hints for faster reconnection
- [ ] Tools pick the path: `$XDG_DATA_HOME/mbt/` on Linux, `/sd/.mbt/` on
      ESP32
- [ ] Save frequency: every piece, every N pieces, or only at shutdown

## uTP

- [ ] FIN eof_pkt wait: utp_handle_fin moves ack_nr past gaps and signals
      EOF at once, so a FIN before a reordered tail truncates the stream
- [ ] ST_RESET for an unknown conn_id
- [ ] RTT samples from SACKed packets; reset the timeout counter on receive
- [ ] Memory: reorder payloads into rbuf (recv_queue holds only metadata);
      fewer timers
- [ ] Memory: allocate rbuf, sbuf and the queues on first data, and grow on
      demand (`mbt_ringbuf`), so that an idle choked peer costs about 1 KiB
- [ ] seq_lt and seq_le helpers for the (int16_t) wrap compares; check
      reply_micro against bad peer timestamps; confirm that the
      all-or-nothing utp_conn_write matches the `mbt_conn` contract
- [ ] An idle uTP peer with nothing unacked is found dead only at
      keepalive, about 130 seconds

## Other protocols

- [ ] PEX: send and use the prefers-encryption flag (0x01)
- [ ] BEP 8 tracker peer obfuscation (not the same as MSE)
- [ ] BEP 46 mutable torrents, BEP 49 helpers
- [ ] DHT: republish stored items
- [ ] Web seeds: start at the biggest gap
- [ ] Web seeds: a stalled server holds its piece until the low-speed
      limit, 30 seconds by default
- [ ] A fixed listen port with IPv4 UDP busy: warn at startup
- [ ] `mbt_ev_watch` on libevent: bufferevents hide the sockets

## Embedding API

- [ ] Event and policy callbacks on the session and tracker configs
- [ ] Session callback to accept or reject a peer
- [ ] DHT, PEX and LSD switches per torrent
- [ ] Metrics and audit hooks (peer churn)

## Tools

- [ ] `mbt-tui`: persistent state in `$XDG_DATA_HOME/mbt/` (bencode)
- [ ] `mbt-tui`: download directory per torrent
- [ ] `mbt-tui`: DOWN and UP columns in the peer list
- [ ] `mbt-daemon`: long-running daemon with a DBus or control interface

## Documentation

- [ ] `./check-docs.sh` fails: `mbt_utp.3` is missing, and some peer,
      ringbuf, session, torrent and tracker functions have no man page
      entry
