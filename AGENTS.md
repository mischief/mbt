# AGENTS.md

libmbt is a BitTorrent client library and embeddable tracker in C17, with
command-line tools and a Lua module. README.md lists the features,
DESIGN.md the layers, ROADMAP.md the open work.

## Layout

- `mbt/`: headers. `*.c` and `*.h` at the top level: the library.
- `tools/`: programs. `lua/`: the Lua module. `man/`: mdoc pages.
- `test/`: one program per test, listed in `test/meson.build`.
- `fuzz/`: AFL++ harnesses, with a corpus in `fuzz/corpus_NAME`.
- `banned.h` and `cleanup.h` are at the top level, and `ASSERT_RETURN` is
  in `mbt/useful.h`.

## Build and test

```sh
meson setup build
ninja -C build
meson test -C build
```

ASan and UBSan (Linux):

```sh
meson setup build-asan \
  -Db_sanitize=address,undefined \
  -Db_lundef=false \
  -Ddefault_library=static \
  -Dc_link_args='-static-libasan'
ninja -C build-asan
meson test -C build-asan
```

- `meson test -C build NAME` runs one test.
- `./check-docs.sh` lists exported symbols that have no man page entry, and
  lints the pages with mandoc.
- `./fuzz.sh NAME` runs one harness with AFL++, ASan and UBSan in
  `build-fuzz`. Stop it with Ctrl-C; crashes are in
  `build-fuzz/fuzz-out-NAME`.
- `./coverage.sh` reports test coverage of the library.
- `./test.sh` is the full run: build, symbol check, docs, ASan, valgrind.
  It deletes `build/` three times and takes minutes. Use it before a
  release, not for each change.

## Before committing

Both `build` and `build-asan` must compile with no warnings and pass
`meson test`. A sanitizer report or test failure blocks the commit, even
when your change did not cause it. If you changed a parser of network or
file input, also run its fuzz harness for a few minutes.

A bug fix needs a test that fails without the fix. Revert the fix, run
the test, and see it fail for the reason in the bug. The test must
check the behavior the bug names, not only that the program runs.

A change that users can see updates its man page in `man/` in the same
commit. `man/STYLE.md` has the mdoc rules. A new public function needs
`MBT_API` in its header and an entry in a man page.

In the bug comment, give the test results for both `build` and
`build-asan`, and say how you saw the new test fail.

## Conventions

Read [CODING_STYLE.md](CODING_STYLE.md) before you write code. The rules
that matter most:

- No formatter: match the file you edit. Tabs, KNF.
- Return `-errno`. Check every return value. `goto` forward only.
- Never `assert()` on data from the network or from a file.
- Every wait and interval is a field of `struct mbt_timers`, in
  milliseconds, so that a test can shorten it.
- No global state, and no direct calls to epoll or sd-event outside the
  event backends.
