tbmap_test = executable('tbmap_test', 'bitmap_test.c', link_with: [libmbt], include_directories: mbt_inc)
test('tbmap', tbmap_test)

ringbuf_test = executable('ringbuf_test', 'ringbuf_test.c', link_with: [libmbt], include_directories: mbt_inc)
test('ringbuf', ringbuf_test)

be_test = executable('be_test', 'test.c', link_with: [libmbt], include_directories: mbt_inc)
test('be', be_test)

pack_test = executable('pack_test', 'pack_test.c', link_with: [libmbt], include_directories: mbt_inc)
test('pack', pack_test)

hex_test = executable('hex_test', 'hex_test.c', link_with: [libmbt], include_directories: mbt_inc)
test('hex', hex_test)

infohash_test = executable('infohash_test', 'infohash_test.c', link_with: [libmbt], include_directories: mbt_inc)
test('infohash', infohash_test)

magnet_test = executable('magnet_test', 'magnet_test.c', link_with: [libmbt], include_directories: mbt_inc)
test('magnet', magnet_test)

picker_test = executable('picker_test', 'picker_test.c', link_with: [libmbt], include_directories: mbt_inc)
test('picker', picker_test)

storage_test = executable('storage_test', 'storage_test.c', link_with: [libmbt], include_directories: mbt_inc)
test('storage', storage_test)

be_test_file = executable('be_test_file', 'test_file.c', link_with: [libmbt], include_directories: mbt_inc)
foreach tf : ['openbsd76.torrent', 'debian-12.11.0-amd64-netinst.iso.torrent', 'ubuntu-24.04.2-desktop-amd64.iso.torrent']
  test('be_test_file ' + tf, be_test_file, args: [meson.project_source_root() / 'fuzz' / 'corpus' / tf])
endforeach

ev_test = executable('ev_test', 'ev_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('ev', ev_test)

conn_test = executable('conn_test', 'conn_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('conn', conn_test)

ratelimit_test = executable('ratelimit_test', 'ratelimit_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('ratelimit', ratelimit_test)

bitfield_test = executable('bitfield_test', 'bitfield_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
seed_seed_test = executable('seed_seed_test', 'seed_seed_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('seed_seed', seed_seed_test, suite: 'slow')
dns_test = executable('dns_test', 'dns_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('dns', dns_test)
test('bitfield', bitfield_test)
header_test = executable('header_test', 'header_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('header', header_test)

resume_test = executable('resume_test', 'resume_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('resume', resume_test)

e2e_test = executable('e2e_test', 'e2e_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('e2e', e2e_test, timeout: 15, env: {'MBT_E2E_TRANSPORT': 'both'})
test('e2e_utp', e2e_test, timeout: 15, env: {'MBT_E2E_TRANSPORT': 'utp'})
test('e2e_tcp', e2e_test, timeout: 15, env: {'MBT_E2E_TRANSPORT': 'tcp'})

storage_file_test = executable('storage_file_test', 'storage_file_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('storage_file', storage_file_test)
peer_totals_test = executable('peer_totals_test', 'peer_totals_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('peer_totals', peer_totals_test, timeout: 60)
conn_cap_test = executable('conn_cap_test', 'conn_cap_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('conn_cap', conn_cap_test, timeout: 30)
hairpin_test = executable('hairpin_test', 'hairpin_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('hairpin', hairpin_test, timeout: 30)
if libcurl_dep.found()
  listen_test = executable('listen_test', 'listen_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
  test('listen', listen_test, timeout: 30)
  session_default_test = executable('session_default_test', 'session_default_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
  test('session_default', session_default_test, timeout: 30)
endif
seed_mode_test = executable('seed_mode_test', 'seed_mode_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('seed_mode', seed_mode_test, timeout: 60)
loop_watch_test = executable('loop_watch_test', 'loop_watch_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('loop_watch', loop_watch_test, timeout: 30)
choke_request_test = executable('choke_request_test', 'choke_request_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('choke_request', choke_request_test, timeout: 30)
storage_fd_test = executable('storage_fd_test', 'storage_fd_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('storage_fd', storage_fd_test, timeout: 60)

storage_shared_test = executable('storage_shared_test', 'storage_shared_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('storage_shared', storage_shared_test, timeout: 60)
session_add_test = executable('session_add_test', 'session_add_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('session_add', session_add_test, timeout: 60)

torrent_path_test = executable('torrent_path_test', 'torrent_path_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('torrent_path', torrent_path_test)

storage_pad_test = executable('storage_pad_test', 'storage_pad_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('storage_pad', storage_pad_test, timeout: 60)

storage_error_test = executable('storage_error_test', 'storage_error_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('storage_error', storage_error_test, timeout: 60)

peerdb_test = executable('peerdb_test', 'peerdb_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('peerdb', peerdb_test)

toggle_test = executable('toggle_test', 'toggle_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('toggle', toggle_test)

dht_test = executable('dht_test', 'dht_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('dht', dht_test, timeout: 10, suite: 'slow')

tracker_server_test = executable('tracker_server_test', 'tracker_server_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('tracker_server', tracker_server_test, timeout: 15)
tracker_stop_test = executable('tracker_stop_test', 'tracker_stop_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('tracker_stop', tracker_stop_test, timeout: 30)
hybrid_swarm_test = executable('hybrid_swarm_test', 'hybrid_swarm_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('hybrid_swarm', hybrid_swarm_test, timeout: 60)
v2_verify_test = executable('v2_verify_test', 'v2_verify_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('v2_verify', v2_verify_test, timeout: 60)
merkle_test = executable('merkle_test', ['merkle_test.c', '../merkle.c'], include_directories: [mbt_inc, include_directories('..')], dependencies: deps)
test('merkle', merkle_test)
v2_only_test = executable('v2_only_test', 'v2_only_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('v2_only', v2_only_test, timeout: 60)
v2_magnet_test = executable('v2_magnet_test', 'v2_magnet_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('v2_magnet', v2_magnet_test, timeout: 90)
hybrid_create_test = executable('hybrid_create_test', 'hybrid_create_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('hybrid_create', hybrid_create_test, timeout: 60)
hybrid_plen_test = executable('hybrid_plen_test', ['hybrid_plen_test.c', '../hybrid.c', '../merkle.c'], link_with: [libmbt], include_directories: [mbt_inc, include_directories('..')], dependencies: deps)
test('hybrid_plen', hybrid_plen_test)
dht_v2_test = executable('dht_v2_test', 'dht_v2_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('dht_v2', dht_v2_test, timeout: 120)
tracker_store_test = executable('tracker_store_test', 'tracker_store_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('tracker_store', tracker_store_test, timeout: 60)
dht_many_test = executable('dht_many_test', 'dht_many_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('dht_many', dht_many_test, timeout: 30)
dht_token_test = executable('dht_token_test', 'dht_token_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('dht_token', dht_token_test, timeout: 30)
dht_find_test = executable('dht_find_test', 'dht_find_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('dht_find', dht_find_test, timeout: 30)
tracker_retry_test = executable('tracker_retry_test', 'tracker_retry_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('tracker_retry', tracker_retry_test, timeout: 60)
tracker_udp_resend_test = executable('tracker_udp_resend_test', 'tracker_udp_resend_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('tracker_udp_resend', tracker_udp_resend_test, timeout: 60)
tracker_ip_test = executable('tracker_ip_test', 'tracker_ip_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
# tracker_ip and pcp both bind the PCP port on 127.0.0.1.
test('tracker_ip', tracker_ip_test, timeout: 30, is_parallel: false)
tracker_pace_test = executable('tracker_pace_test', 'tracker_pace_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('tracker_pace', tracker_pace_test, timeout: 60)
tracker_burst_test = executable('tracker_burst_test', 'tracker_burst_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('tracker_burst', tracker_burst_test, timeout: 30)
backoff_test = executable('backoff_test', 'backoff_test.c', include_directories: mbt_inc, dependencies: deps)
test('backoff', backoff_test)
tracker_scrape_test = executable('tracker_scrape_test', 'tracker_scrape_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('tracker_scrape', tracker_scrape_test, timeout: 30)

metainfo_test = executable('metainfo_test', 'metainfo_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('metainfo', metainfo_test)
metainfo_v2_test = executable('metainfo_v2_test', 'metainfo_v2_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('metainfo_v2', metainfo_v2_test)
bencode_test = executable('bencode_test', 'bencode_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('bencode', bencode_test)

magnet_flow_test = executable('magnet_flow_test', 'magnet_flow_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('magnet_flow', magnet_flow_test, timeout: 15)

holepunch_test = executable('holepunch_test', 'holepunch_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('holepunch', holepunch_test)
# BEP 55 end to end: relay + two peers behind simulated stateful firewalls
holepunch_swarm_test = executable('holepunch_swarm_test', 'holepunch_swarm_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('holepunch_swarm', holepunch_swarm_test, timeout: 60, suite: 'utp')

self_dial_test = executable('self_dial_test', 'self_dial_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('self_dial', self_dial_test, timeout: 30)

# peer wire framing: messages whose length disagrees with what the handler
# reads must not desync the stream (see peer_wire_test.c).
peer_wire_test = executable('peer_wire_test', 'peer_wire_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('peer_wire', peer_wire_test, timeout: 30)

multi_peer_test = executable('multi_peer_test', 'multi_peer_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('multi_peer', multi_peer_test, timeout: 15)

choke_test = executable('choke_test', 'choke_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('choke', choke_test, timeout: 20)

lsd_test = executable('lsd_test', 'lsd_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('lsd', lsd_test, timeout: 5)
lsd_rotate_test = executable('lsd_rotate_test', 'lsd_rotate_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('lsd_rotate', lsd_rotate_test, timeout: 60)

partial_resume_test = executable('partial_resume_test', 'partial_resume_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('partial_resume', partial_resume_test, timeout: 15)

picker_full_test = executable('picker_full_test', 'picker_full_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('picker_full', picker_full_test, timeout: 15)

tracker_shared_test = executable('tracker_shared_test', 'tracker_shared_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('tracker_shared', tracker_shared_test, timeout: 15)

pcp_test = executable('pcp_test', 'pcp_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('pcp', pcp_test, timeout: 10, suite: 'slow', is_parallel: false)

rarest_test = executable('rarest_test', 'rarest_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('rarest', rarest_test, timeout: 20)

snub_test = executable('snub_test', 'snub_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('snub', snub_test, timeout: 20)

hashfail_test = executable('hashfail_test', 'hashfail_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('hashfail', hashfail_test, timeout: 35)

endgame_test = executable('endgame_test', 'endgame_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('endgame', endgame_test, timeout: 20)

swarm_test = executable('swarm_test', 'swarm_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('swarm_direct',      swarm_test, timeout: 60, args: ['--seeders', '2', '--leechers', '5', '--pieces', '8', '--piece-size', '16'])
test('swarm_tracker',     swarm_test, timeout: 60, suite: 'slow', args: ['--seeders', '3', '--leechers', '10', '--pieces', '4', '--piece-size', '64', '--tracker'])
test('swarm_single_seed', swarm_test, timeout: 60, args: ['--seeders', '1', '--leechers', '8', '--pieces', '20', '--piece-size', '8'])
test('swarm_tcp_only',    swarm_test, timeout: 60, args: ['--seeders', '2', '--leechers', '5', '--pieces', '8', '--piece-size', '16', '--disable-utp'])
test('swarm_utp_only',    swarm_test, timeout: 60, suite: 'utp', args: ['--seeders', '2', '--leechers', '5', '--pieces', '8', '--piece-size', '16', '--disable-tcp'])
test('swarm_utp_mixed',   swarm_test, timeout: 60, suite: 'utp', args: ['--seeders', '2', '--leechers', '5', '--pieces', '8', '--piece-size', '16'])

ipv6_test = executable('ipv6_test', 'ipv6_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)


peer_source_test = executable('peer_source_test', 'peer_source_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('peer_source', peer_source_test)
test('ipv6', ipv6_test, timeout: 30, suite: 'slow')

torrent_nodes_test = executable('torrent_nodes_test', 'torrent_nodes_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('torrent_nodes', torrent_nodes_test)

bep44_test = executable('bep44_test', 'bep44_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('bep44', bep44_test, timeout: 10, suite: 'slow')

poll_test = executable('poll_test', 'poll_test.c',
  link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('poll', poll_test)

dht_routing_test = executable('dht_routing_test', 'dht_routing_test.c',
  link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('dht_routing', dht_routing_test, timeout: 10)

dht_scope_test = executable('dht_scope_test', 'dht_scope_test.c',
  link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('dht_scope', dht_scope_test, timeout: 20)
dht_ip_limit_test = executable('dht_ip_limit_test', 'dht_ip_limit_test.c',
  link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('dht_ip_limit', dht_ip_limit_test, timeout: 30)

dht_state_test = executable('dht_state_test', 'dht_state_test.c',
  link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('dht_state', dht_state_test, timeout: 20)

bep51_test = executable('bep51_test', 'bep51_test.c',
  link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('bep51', bep51_test, timeout: 10)

pex_test = executable('pex_test', 'pex_test.c',
  link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('pex', pex_test, timeout: 30, suite: 'slow')

ledbat_test = executable('ledbat_test', 'ledbat_test.c', '../ledbat.c',
  include_directories: mbt_inc)
test('ledbat', ledbat_test, suite: 'utp')

utp_test = executable('utp_test', 'utp_test.c',
  link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('utp', utp_test, timeout: 30, suite: 'utp')

# robustness tests: large one-way transfers over real loopback UDP under deep
# reorder and tail loss, injected via the rx hook (see utp_robust_test.c).
utp_robust_test = executable('utp_robust_test', 'utp_robust_test.c',
  link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('utp_robust', utp_robust_test, timeout: 60, suite: 'utp')

# wire-level receive tests: a hand-built remote peer feeds crafted DATA packets
# (oversize payloads, seq wrap, window edges, extensions) into mbt_utp_recv().
utp_wire_test = executable('utp_wire_test', 'utp_wire_test.c',
  link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('utp_wire', utp_wire_test, timeout: 30, suite: 'utp')

udp_mux_test = executable('udp_mux_test', 'udp_mux_test.c', '../net.c',
  link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('udp_mux', udp_mux_test, timeout: 30, suite: 'utp')

# A one-way transfer across the 2^32 byte-counter wrap.
utp_throughput_test = executable('utp_throughput_test', 'utp_throughput_test.c',
  link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('utp_throughput', utp_throughput_test, timeout: 90, suite: 'utp')

# A >4 GiB one-way transfer through the TCP mbt_conn path. Compare its rate
# with utp_throughput (MBT_UTP_MB) to find the uTP per-packet cost.
tcp_throughput_test = executable('tcp_throughput_test', 'tcp_throughput_test.c',
  link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('tcp_throughput', tcp_throughput_test, timeout: 900, suite: 'slow')
if libcurl_dep.found()
  http_curl_test = executable('http_curl_test', 'http_curl_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
  test('http_curl', http_curl_test, timeout: 60)
  webseed_test = executable('webseed_test', 'webseed_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
  test('webseed', webseed_test, timeout: 120)
endif
tracker_cancel_test = executable('tracker_cancel_test', 'tracker_cancel_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('tracker_cancel', tracker_cancel_test, timeout: 60)
storage_move_test = executable('storage_move_test', 'storage_move_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('storage_move', storage_move_test, timeout: 60)
dht_txn_test = executable('dht_txn_test', 'dht_txn_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('dht_txn', dht_txn_test, timeout: 30)
api_args_test = executable('api_args_test', 'api_args_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('api_args', api_args_test)

mse_test = executable('mse_test', 'mse_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('mse', mse_test)
mse_kat_test = executable('mse_kat_test', 'mse_kat_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('mse_kat', mse_kat_test)
accept_timeout_test = executable('accept_timeout_test', 'accept_timeout_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('accept_timeout', accept_timeout_test, timeout: 30)
session_accept_test = executable('session_accept_test', 'session_accept_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('session_accept', session_accept_test, timeout: 60)
session_connect_test = executable('session_connect_test', 'session_connect_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('session_connect', session_connect_test, timeout: 60)
session_api_test = executable('session_api_test', 'session_api_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('session_api', session_api_test, timeout: 30)
session_lsd_test = executable('session_lsd_test', 'session_lsd_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('session_lsd', session_lsd_test, timeout: 30)
tracker_events_test = executable('tracker_events_test', 'tracker_events_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('tracker_events', tracker_events_test, timeout: 30)
ed25519_test = executable('ed25519_test', 'ed25519_test.c', link_with: [libmbt], include_directories: mbt_inc)
test('ed25519', ed25519_test)
dht_items_test = executable('dht_items_test', 'dht_items_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('dht_items', dht_items_test, timeout: 60)
version_test = executable('version_test', 'version_test.c', link_with: [libmbt], include_directories: mbt_inc)
test('version', version_test)

# A real torrent with a raw peer on a socketpair (see torrent_wire_test.c).
torrent_wire_test = executable('torrent_wire_test', 'torrent_wire_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
# One test per case, so the cases run in parallel.
torrent_wire_cases = [
  'request_before_metadata',
  'request_bounds',
  'snub_short_piece',
  'reject',
  'piece_edges',
  'rates',
  'metadata_stall',
  'choked_with_requests',
  'holepunch_relay',
  'no_upload',
  'download_limit',
  'choke_rank',
  'keep_seeds',
  'stale_piece',
  'idle_peer',
  'metadata_fetch',
  'gone_totals',
]
foreach c : torrent_wire_cases
  test('torrent_wire_' + c, torrent_wire_test, args: [c], timeout: 30)
endforeach
resume_have_test = executable('resume_have_test', 'resume_have_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('resume_have', resume_have_test, timeout: 30)
piece_cap_test = executable('piece_cap_test', 'piece_cap_test.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps)
test('piece_cap', piece_cap_test, timeout: 60)
