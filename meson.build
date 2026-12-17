project('mbt', 'c', version: '0.4.0', default_options: ['buildtype=debugoptimized', 'c_std=c17', 'warning_level=3', 'werror=true'], license: 'ISC', meson_version: '>=1.1')

add_project_arguments('-D_DEFAULT_SOURCE', '-D_GNU_SOURCE', '-fno-omit-frame-pointer', language: 'c')

if host_machine.system() == 'sunos'
  # __EXTENSIONS__ exposes POSIX extensions (strdup, etc.) on Solaris/illumos
  add_project_arguments('-D__EXTENSIONS__', language: 'c')
endif


cc = meson.get_compiler('c')

checkargs = '''
-Wno-gnu-case-range
-Wno-unused-parameter
-Wno-unused-function
-Wno-gnu-statement-expression-from-macro-expansion
-Wno-gnu-include-next
-Wnull-dereference
-Warray-bounds
-Wfloat-equal
-Wformat
-Wformat-security
-Wuninitialized
-Wshadow
-Wimplicit-fallthrough
-Wswitch
-Wstrict-prototypes
-Wmissing-prototypes
-Wmissing-declarations
-Wvla
-Walloca
-Wshift-overflow
'''.split()
foreach a : checkargs
  if cc.has_argument(a)
    add_project_arguments(a, language: 'c')
  endif
endforeach

mbt_ver = meson.project_version().split('.')
assert(mbt_ver.length() == 3 and mbt_ver[0].to_int() < 10 and mbt_ver[1].to_int() < 10 and
       mbt_ver[2].to_int() < 100, 'the peer id prefix holds versions up to 9.9.99')
mbt_patch2 = mbt_ver[2].to_int() < 10 ? '0' + mbt_ver[2] : mbt_ver[2]
configure_file(
  input: 'mbt/version.h.in',
  output: 'version.h',
  configuration: {
    'VERSION': meson.project_version(),
    'MAJOR': mbt_ver[0],
    'MINOR': mbt_ver[1],
    'PATCH': mbt_ver[2],
    'PEER_ID_PREFIX': '-MB' + mbt_ver[0] + mbt_ver[1] + mbt_patch2 + '-',
  },
  install: not meson.is_subproject(),
  install_dir: get_option('includedir') / 'mbt',
)

deps = []

if host_machine.system() == 'linux'
  libmd_dep = dependency('libmd')
  deps += libmd_dep
elif host_machine.system() == 'freebsd'
  deps += cc.find_library('md')
elif host_machine.system() == 'sunos'
  deps += cc.find_library('socket')
  deps += cc.find_library('nsl')
  deps += cc.find_library('md')
endif

# Event backend (one or the other)
event_backend = get_option('event_backend')
if event_backend == 'auto'
  if host_machine.system() == 'linux'
    event_backend = 'sd-event'
  elif host_machine.system() == 'openbsd'
    event_backend = 'libevent1'
  elif host_machine.system() == 'sunos'
    event_backend = 'poll'
  else
    event_backend = 'libevent'
  endif
endif

if event_backend == 'sd-event'
  libsystemd_dep = dependency('libsystemd')
  deps += libsystemd_dep
  ev_src = ['ev_sd.c', 'conn_sd.c']
  add_project_arguments('-DHAVE_SD_EVENT', language: 'c')
elif event_backend == 'libevent'
  libevent_dep = dependency('libevent')
  deps += libevent_dep
  ev_src = ['ev_libevent.c', 'conn_libevent.c']
  add_project_arguments('-DHAVE_LIBEVENT', language: 'c')
elif event_backend == 'libevent1'
  libevent_dep = cc.find_library('event', required: true)
  deps += libevent_dep
  ev_src = ['ev_libevent.c', 'conn_libevent.c']
  add_project_arguments('-DHAVE_LIBEVENT', '-DHAVE_LIBEVENT1', language: 'c')
elif event_backend == 'poll'
  ev_src = ['conn_poll.c']
  add_project_arguments('-DHAVE_POLL_BACKEND', language: 'c')
endif

# DNS resolver backend
dns_backend = get_option('dns_backend')
if dns_backend == 'auto'
  if host_machine.system() == 'openbsd'
    dns_backend = 'asr'
  else
    dns_backend = 'blocking'
  endif
endif

if dns_backend == 'cares'
  cares_dep = dependency('libcares')
  deps += cares_dep
  resolve_src = ['resolve_cares.c']
  add_project_arguments('-DHAVE_CARES', language: 'c')
elif dns_backend == 'asr'
  resolve_src = ['resolve_asr.c']
  add_project_arguments('-DHAVE_ASR', language: 'c')
else
  resolve_src = ['resolve_blocking.c']
endif

# Core library
bt_src = [
  'be.c',
  'hex.c',
  'infohash.c',
  'log.c',
  'log_syslog.c',
  'ev_default.c',
  'ev_poll.c',
  'ratelimit.c',
  'holepunch.c',
  'hybrid.c',
  'info.c',
  'lsd.c',
  'magnet.c',
  'merkle.c',
  'metainfo.c',
  'mse.c',
  'pack.c',
  'peer.c',
  'peerdb.c',
  'picker.c',
  'session.c',
  'storage_fd.c',
  'storage.c',
  'storage_file.c',
  'storage_memory.c',
  'state.c',
  'bitmap.c',
  'ringbuf.c',
  'torrent.c',
  'tracker_http.c',
  'tracker_udp.c',
  'tracker_server_udp.c',
  'tracker_server_http.c',
  'tracker_store.c',
  'pcp.c',
  'net.c',
  'dht.c',
  'ed25519.c',
  'version.c',
  'sdbuf.c',
  'conn.c',
  'utp.c',
  'webseed.c',
  'ledbat.c',
  'udp_mux.c',
] + ev_src + resolve_src

mbt_inc = include_directories('.')

_verscript = '-Wl,--version-script=' + meson.current_source_dir() / 'libmbt.map'
libmbt_link_args = cc.has_link_argument(_verscript) ? [_verscript] : []
libmbt_link_depends = libmbt_link_args.length() > 0 ? files('libmbt.map') : []

if cc.has_function('sendmmsg', prefix: '#define _GNU_SOURCE\n#include <sys/socket.h>')
  add_project_arguments('-DHAVE_SENDMMSG', language: 'c')
endif
if cc.has_header_symbol('netinet/udp.h', 'UDP_SEGMENT')
  add_project_arguments('-DHAVE_UDP_GSO', language: 'c')
endif
if cc.has_header_symbol('netinet/udp.h', 'UDP_GRO')
  add_project_arguments('-DHAVE_UDP_GRO', language: 'c')
endif

libcurl_dep = dependency('libcurl', version: '>= 7.85', required: get_option('curl'))
if libcurl_dep.found()
  bt_src += 'http_curl.c'
  deps += libcurl_dep
  add_project_arguments('-DHAVE_CURL', language: 'c')
endif

libmbt = library('mbt', bt_src, dependencies: deps, install: not meson.is_subproject(),
                 include_directories: mbt_inc,
                 soversion: 0,
                 c_args: ['-fvisibility=hidden', '-DMBT_BUILDING'] +
                         cc.get_supported_arguments('-Wframe-larger-than=8192'),
                 link_args: libmbt_link_args,
                 link_depends: libmbt_link_depends)

# A parent project links mbt in, and installs none of it.
if not meson.is_subproject()
install_headers(
  'mbt/mbt.h',
  'mbt/be.h',
  'mbt/bitmap.h',
  'mbt/conn.h',
  'mbt/dht.h',
  'mbt/ed25519.h',
  'mbt/event.h',
  'mbt/export.h',
  'mbt/hex.h',
  'mbt/http_curl.h',
  'mbt/holepunch.h',
  'mbt/infohash.h',
  'mbt/log.h',
  'mbt/lsd.h',
  'mbt/magnet.h',
  'mbt/metainfo.h',
  'mbt/pack.h',
  'mbt/peer.h',
  'mbt/peer_source.h',
  'mbt/peerdb.h',
  'mbt/pcp.h',
  'mbt/picker.h',
  'mbt/ringbuf.h',
  'mbt/session.h',
  'mbt/storage.h',
  'mbt/torrent.h',
  'mbt/timers.h',
  'mbt/tracker.h',
  'mbt/tracker_server.h',
  'mbt/utp.h',
  'mbt/webseed.h',
  subdir: 'mbt',
)

pkg = import('pkgconfig')
pkg.generate(libmbt, name: 'mbt', description: 'BitTorrent library')
if get_option('tests')
  # A program that links a sanitized libmbt must load the runtime first.
  install_cc = cc.cmd_array()
  if get_option('b_sanitize') != 'none'
    install_cc += '-fsanitize=' + get_option('b_sanitize')
  endif
  test('install', find_program('test/install_test.sh'),
       args: [find_program('meson'), meson.project_build_root()] + install_cc,
       timeout: 60)
endif
endif

# Tests
if get_option('tests')
  subdir('test')
  subdir('fuzz')
endif

# Lua module
which_lua = get_option('lua')
if which_lua != 'false'
  subdir('lua')
endif

# Tools
if not meson.is_subproject()
# Installed binaries find libmbt in a non-system prefix.
mbt_rpath = get_option('prefix') == '/usr' ? '' : get_option('prefix') / get_option('libdir')
executable('mbt-lsd', 'tools/mbt-lsd.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps, install: true, install_rpath: mbt_rpath)
mbt_torrent_exe = executable('mbt-torrent', 'tools/mbt-torrent.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps, install: true, install_rpath: mbt_rpath)
executable('mbt-dht', 'tools/mbt-dht.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps, install: true, install_rpath: mbt_rpath)
mbt_dhtd_exe = executable('mbt-dhtd', 'tools/mbt-dhtd.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps, install: true, install_rpath: mbt_rpath)
mbt_dht_check_exe = executable('mbt-dht-check', 'tools/mbt-dht-check.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps, install: true, install_rpath: mbt_rpath)
if get_option('tests')
  test('dht_check', find_program('test/dht_check_test.sh'), args: [mbt_dhtd_exe, mbt_dht_check_exe], timeout: 40)
endif
mbt_tracker_exe = executable('mbt-tracker', 'tools/mbt-tracker.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps, install: true, install_rpath: mbt_rpath)
if get_option('tests')
  test('tracker_daemon', find_program('test/tracker_daemon_test.sh'), args: [mbt_tracker_exe], timeout: 30)
endif

if libcurl_dep.found()
  mbt_get_exe = executable('mbt-get', 'tools/mbt-get.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps, install: true, install_rpath: mbt_rpath)
  if get_option('tests')
    test('mbt_get', find_program('test/mbt_get_test.sh'), args: [mbt_get_exe, mbt_torrent_exe], timeout: 20)
  endif
endif

# Fuzz
executable('mbt-probe', 'tools/mbt-probe.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps, install: true, install_rpath: mbt_rpath)
executable('mbt-pcp', 'tools/mbt-pcp.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps, install: true, install_rpath: mbt_rpath)

ncurses_dep = dependency('ncursesw', required: false)
if not ncurses_dep.found()
  ncurses_dep = dependency('ncurses', required: false)
endif
if ncurses_dep.found() and libcurl_dep.found()
  executable('mbt-tui', 'tools/mbt-tui.c', link_with: [libmbt], include_directories: mbt_inc, dependencies: deps + [ncurses_dep], install: true, install_rpath: mbt_rpath)
endif
endif
