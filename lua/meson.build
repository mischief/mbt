# require("mbt"): BitTorrent sessions from Lua. See README.md here.
lua_dep_name = which_lua
lua_bin_name = which_lua
if host_machine.system() == 'openbsd'
  lua_dep_name = which_lua.replace('.', '')
  lua_bin_name = lua_dep_name
elif host_machine.system() == 'freebsd'
  lua_bin_name = which_lua.replace('.', '')
  lua_dep_name = which_lua.replace('lua', 'lua-')
endif

lua_dep = dependency(lua_dep_name)

lua_cmod_dir = get_option('lua-module-directory')
if lua_cmod_dir == ''
  lua_cmod_dir = get_option('libdir') / 'lua' / which_lua.replace('lua', '')
endif

# The installed module finds libmbt in a non-system prefix.
mbt_lua_rpath = get_option('prefix') == '/usr' ? '' : get_option('prefix') / get_option('libdir')

# A static parent links the module in: mbt.so would need PIC dependencies.
build_module = not (meson.is_subproject() and get_option('default_library') == 'static')
if build_module
  mbt_lua = shared_module('mbt', 'mbt_lua.c',
    name_prefix: '',
    dependencies: [lua_dep],
    link_with: [libmbt],
    include_directories: mbt_inc,
    install: not meson.is_subproject(),
    install_dir: lua_cmod_dir,
    install_rpath: mbt_lua_rpath,
  )
endif

# A static build also makes libmbt_lua.a, for a program with Lua linked in.
if get_option('default_library') != 'shared'
  libmbt_static = get_option('default_library') == 'both' ? libmbt.get_static_lib() : libmbt
  mbt_lua_static = static_library('mbt_lua', 'mbt_lua.c',
    dependencies: [lua_dep],
    link_with: [libmbt_static],
    include_directories: mbt_inc,
    install: not meson.is_subproject(),
  )
  # A parent project: dependency('mbt-lua', fallback: 'mbt', static: true).
  meson.override_dependency('mbt-lua', declare_dependency(
    link_with: [mbt_lua_static, libmbt_static],
    dependencies: deps + [lua_dep],
    include_directories: mbt_inc,
  ), static: true)
  if not meson.is_subproject()
    install_headers('../mbt/mbt_lua.h', subdir: 'mbt')
    pkg.generate(mbt_lua_static, name: 'mbt-lua',
      description: 'require("mbt") linked into a program',
      requires: ['mbt'], requires_private: [lua_dep])
  endif
  if get_option('tests')
    embed = executable('embed_test', 'embed_test.c',
      dependencies: [lua_dep],
      link_with: [mbt_lua_static, libmbt_static],
      include_directories: mbt_inc,
    )
    test('lua_embed', embed, args: files('embed_test.lua'), timeout: 30)
  endif
endif

lua_bin = find_program(lua_bin_name, required: false)
if lua_bin.found() and get_option('tests') and build_module
  # The built module comes first, before any installed one.
  test('lua', lua_bin, depends: mbt_lua, args: files('mbt_test.lua'),
    env: {'LUA_CPATH': meson.current_build_dir() / '?.so;;'},
    timeout: 60)
  test('lua_dht_late', lua_bin, depends: mbt_lua, args: files('dht_late_test.lua'),
    env: {'LUA_CPATH': meson.current_build_dir() / '?.so;;'},
    timeout: 60)
  test('lua_dht_torrents', lua_bin, depends: mbt_lua, args: files('dht_torrents_test.lua'),
    env: {'LUA_CPATH': meson.current_build_dir() / '?.so;;'},
    timeout: 60)
  test('lua_dht_wait', lua_bin, depends: mbt_lua, args: files('dht_wait_test.lua'),
    env: {'LUA_CPATH': meson.current_build_dir() / '?.so;;'},
    timeout: 30)
  test('lua_log', lua_bin, depends: mbt_lua, args: files('log_test.lua'),
    env: {'LUA_CPATH': meson.current_build_dir() / '?.so;;'},
    timeout: 30)
  test('lua_wait_fd', lua_bin, depends: mbt_lua, args: files('wait_fd_test.lua'),
    env: {'LUA_CPATH': meson.current_build_dir() / '?.so;;'},
    timeout: 30)
  test('lua_knobs', lua_bin, depends: mbt_lua, args: files('knobs_test.lua'),
    env: {'LUA_CPATH': meson.current_build_dir() / '?.so;;'},
    timeout: 60)
  test('lua_mse', lua_bin, depends: mbt_lua, args: files('mse_test.lua'),
    env: {'LUA_CPATH': meson.current_build_dir() / '?.so;;'},
    timeout: 60)
  test('lua_dht_items', lua_bin, depends: mbt_lua, args: files('dht_items_test.lua'),
    env: {'LUA_CPATH': meson.current_build_dir() / '?.so;;'},
    timeout: 60)
  test('lua_stats', lua_bin, depends: mbt_lua, args: files('stats_test.lua'),
    env: {'LUA_CPATH': meson.current_build_dir() / '?.so;;'},
    timeout: 60)
endif
