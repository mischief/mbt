executable('fuzz_bencode', 'fuzz_bencode.c', link_with: [libmbt], include_directories: mbt_inc)
executable('fuzz_metainfo', 'fuzz_metainfo.c', link_with: [libmbt], include_directories: mbt_inc)
executable('fuzz_lsd', 'fuzz_lsd.c', link_with: [libmbt], include_directories: mbt_inc)
# Links the objects: mbt_dht_input is not in the shared library.
executable('fuzz_dht', 'fuzz_dht.c', objects: libmbt.extract_all_objects(recursive: false),
           dependencies: deps, include_directories: [mbt_inc, include_directories('..')])
executable('fuzz_mse', 'fuzz_mse.c', link_with: [libmbt], include_directories: mbt_inc)
executable('fuzz_magnet', 'fuzz_magnet.c', link_with: [libmbt], include_directories: mbt_inc)
executable('fuzz_torrent', 'fuzz_torrent.c', link_with: [libmbt], include_directories: mbt_inc)
# Links the objects: the piece layer calls are not in the shared library.
executable('fuzz_peer', 'fuzz_peer.c', objects: libmbt.extract_all_objects(recursive: false),
           dependencies: deps, include_directories: [mbt_inc, include_directories('..')])
# Links the objects: mbt_utp_ctx_new_mux is not in the shared library.
executable('fuzz_utp', 'fuzz_utp.c', objects: libmbt.extract_all_objects(recursive: false),
           dependencies: deps, include_directories: [mbt_inc, include_directories('..')])
executable('fuzz_tracker', 'fuzz_tracker.c', link_with: [libmbt], include_directories: mbt_inc)
executable('fuzz_trackerd', 'fuzz_trackerd.c', link_with: [libmbt], include_directories: mbt_inc)
executable('fuzz_pcp', 'fuzz_pcp.c', link_with: [libmbt], include_directories: mbt_inc)
executable('fuzz_state', 'fuzz_state.c', link_with: [libmbt], include_directories: mbt_inc)
