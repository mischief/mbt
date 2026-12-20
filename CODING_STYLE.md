# Coding Style

C17 on POSIX.1-2024, for Linux, OpenBSD, FreeBSD, illumos and ESP32. The
safety rules come from the JPL C coding standard and the Power of Ten
(Holzmann, 2006). AGENTS.md has the build, test, and before-commit steps.

## What the tools check

- There is no formatter. Match the file you edit: tabs, BSD KNF, the return
  type on its own line in a definition, lines under 100 columns.
- Warnings are errors. The list in `meson.build` rejects VLAs, `alloca`,
  shadowed names, an unmarked fall-through, a function with no prototype
  (make each file-local symbol `static`), and a library stack frame over
  8192 bytes. ASan adds redzones, so a frame near the limit can pass the
  normal build and fail the ASan build.
- `banned.h` poisons these at compile time: `strcpy`, `strcat`, `strncpy`,
  `strncat`, `sprintf`, `gets`, `strtok`, `atoi`, `rand`, `random` and
  `alloca`. Include it last, after all system headers, in each library
  source file. Use `snprintf`, `memcpy` with a checked length, `strtok_r`,
  `mbt_parse_int` and `mbt_parse_port` from `parse.h`, and `arc4random`.
- `./check-docs.sh` fails when an exported symbol has no man page entry.

## Control flow

- No recursion; write a loop. Where a parser must recurse on its input, as
  the bencode parser does, it has a depth limit.
- No `setjmp` or `longjmp`.
- `goto` jumps forward only, to a cleanup label at the end of the function.
- A loop that must end has a bound that the reader can see. A loop over
  untrusted data has an iteration limit, or a bound from the input size.
- Cap each allocation that the input controls.
- Before you subtract from a `size_t`, check that the result cannot wrap.
  `count - 1` with a `count` of 0 is `SIZE_MAX`.
- Prefer an early return to nested `if` blocks. At three levels, split the
  function. Keep a function under about 60 lines, with one job.
- An infinite loop is `for (;;)`. Each `switch` has a `default`.

## Errors

- A library function returns a negative errno value on failure, and 0 or a
  positive value on success. A constructor can return `NULL` instead.
- Convert a libc failure at once: `if (fd < 0) return -errno;`.
- Check every return value. To discard one on purpose, cast it:
  `(void)close(fd);`.
- Library code returns the code. It prints nothing and does not call
  `err(3)`; it logs through `mbt/log.h`, which is silent until the caller
  sets a callback. The tools can use `err(3)` and `warn(3)`.
- A public function checks its arguments with `ASSERT_RETURN` from
  `mbt/useful.h`. It is on in every build, and it returns the error where
  `assert()` aborts:

  ```c
  ASSERT_RETURN(t != NULL, -EINVAL);
  ASSERT_RETURN(len > 0, -EINVAL);
  ```

- Use `assert()` only for invariants inside the library, never for OOM, I/O
  errors, or data from the network or a file. A peer must not be able to
  stop the process. An assertion has no side effects.
- `abort()` only guards unreachable code.

## Memory and cleanup

- Check every allocation. Use `calloc` for zeroed memory.
- A destructor accepts `NULL`. Do not use a pointer after you free its
  object; set it to `NULL`.
- Most functions release on a forward `goto out` or `goto fail`. `cleanup.h`
  also has `autofree` for a heap pointer (start it at `NULL`) and
  `autoclose` for a descriptor (start it at -1). Declare cleanup variables
  at the top of their scope. To return or keep the value, take it first:
  `ret = p; p = NULL;`.
- The cleanup attribute has these traps:
  - The destructor runs at the `}` of the enclosing scope, not at the end of
    each loop iteration. Declare the variable inside the loop body:

    ```c
    /* Wrong: all but the last line leak. */
    autofree char *line = NULL;
    while (more) {
            line = next_line();
    }

    /* Right: each line is freed at the end of its iteration. */
    while (more) {
            autofree char *line = next_line();
    }
    ```

  - A backward `goto` over the declaration skips its initializer.
  - `longjmp` skips the destructors, and a Lua error is a `longjmp`. In a
    function with cleanup variables, call Lua through `lua_pcall` and do
    not call `lua_error`, so that no Lua error leaves the function.
- An object owns each timer and callback that it schedules. Keep the handle
  in the object, and cancel it in the destructor. A timer that nothing owns
  can run after the object is freed.
- A callback can free the object that called it. After a callback returns,
  do not touch the object unless you hold a reference.
- A list link (`TAILQ_ENTRY`, `LIST_ENTRY`) belongs to one list. To put an
  element on a second list, give it a second link.
- A counter that wraps (sequence numbers, byte counts) starts near its wrap
  point, not at 0, so that each run tests the wrap arithmetic.

## Platform

- Open every descriptor with `O_CLOEXEC` or its equivalent. No descriptor
  leaks into a child process.
- No undefined behavior. Do not depend on the width of `int`, `long` or a
  pointer.
- Library code uses a Linux-only or BSD-only interface only behind a shim
  or a build check in `meson.build` (`HAVE_SENDMMSG`), with a comment.
- The core never calls epoll, sd-event or libevent. It uses `mbt/event.h`
  and `mbt/conn.h`; only the backends (`ev_*.c`, `conn_*.c`) know the loop.
- No global state. Pass a context.
- Every socket path handles IPv4 and IPv6. A listener accepts port 0 and
  has an accessor for the bound port.
- Avoid new library dependencies.

## Types and names

- `bool` for truth values. `<stdint.h>` types where the width matters.
  `uint8_t` for bytes, `char` for text. `size_t` for sizes and counts.
- `const` on each pointer parameter that the function does not write
  through.
- Names are `lowercase_with_underscores`. Every exported symbol has the
  prefix `mbt_`. Types are `struct mbt_torrent` and `enum mbt_peer_source`;
  a typedef is only for a function pointer type.
- A public declaration has `MBT_API`. Without it the symbol is hidden.
- A constructor is `int mbt_thing_new(struct mbt_thing **out, ...)`, with
  `mbt_thing_free`. A refcounted object has `mbt_thing_ref` and
  `mbt_thing_unref`.
- Do not start a name with `_`.
- Prefer a `static inline` function to a function-like macro. A macro
  evaluates its argument at each use, so `MIN(i++, j)` is wrong.
- Keep `#if` and `#ifdef` rare. Give the reason in a comment.

## Files

- Each file starts with an SPDX license line. A header has an include guard
  `MBT_NAME_H`, not `#pragma once`.
- Include order: system headers, `mbt/` headers, internal headers, then
  `banned.h`.
- A header in `mbt/` has only what callers need: opaque struct
  declarations, prototypes and essential macros. It includes no internal
  header. To install a new one, add it to `install_headers` in
  `meson.build`.
- Source files are ASCII. UTF-8 is allowed only inside string constants.

## Comments

- Use `/* */`. `//` is for the SPDX line and for debug notes that you do
  not commit.
- Write few comments. Say why, not what. If code needs a comment to be
  understood, first try to make the code clearer.
- No banners. `/* XXX */` marks risky or broken code, `/* TODO */` marks
  unfinished code.

## Testing

- A test is one program in `test/` that checks with `assert()` and returns
  0. Add it to `test/meson.build`. `test/test_util.h` has helpers that step
  the event loop until a condition holds.
- Code that parses network or file input has a fuzz harness in `fuzz/`,
  with a case in `fuzz.sh`. Code that the fuzzer reaches is deterministic
  in a fuzz build: fix random ids, hash seeds and clocks under
  `#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION`. AFL++ reports this as
  "stability"; keep it above 90%.
- Show that each test can fail. After a test passes, break the code it
  covers (skip the check, reverse the compare, drop the call), and run the
  test again. If it still passes, it tests something else: change the test,
  not the code. Then restore the code.
- A test waits for a condition, never for a fixed time. Poll for the state
  the check reads, with a deadline.
- Tests run in parallel. Each one gets its own temporary directories, and
  listens on port 0. A test that needs a fixed port has
  `is_parallel: false`. Keep every test under 10 seconds.
- A test that the system cannot run exits with 77. `meson test` reports it
  as skipped.
- Code that waits (retry backoff, grace periods, timeouts) reads its delay
  from `struct mbt_timers` or another config struct, so that a test can
  shorten it. The field is in milliseconds, with the unit in its name:
  `connect_timeout_ms`, with 0 for the default.
- Compare times as monotonic milliseconds (`CLOCK_MONOTONIC`), not as
  `time(NULL)` seconds.
- To test a protocol, let the test be the other side: a socketpair or a
  loopback socket, with raw bytes. Then the test can send what a good peer
  never sends.
- To test static or hidden functions, a test can include the `.c` file, or
  link the library objects as `fuzz/meson.build` does. Include the `.c`
  file after the system headers, because `banned.h` poisons names that
  those headers declare.
- Tests that use sockets have these traps:
  - A socketpair can hold less than 16 KiB, and a write to a full one
    blocks. Set `SO_SNDBUF` and `SO_RCVBUF` on both ends.
  - Some systems deliver a loopback datagram after `sendto` returns. Use
    `poll` with a deadline before `recv`.
  - `recvfrom` with `MSG_TRUNC` gives the real datagram length on Linux and
    the truncated length on OpenBSD. To find an oversized datagram, read
    into a buffer one byte larger than the largest you accept.
  - The side that closes a TCP connection first holds it in TIME-WAIT for
    about a minute, and many short connections can use all local ports.
    Close test connections with `SO_LINGER` set to {1, 0}, with no
    `shutdown(SHUT_WR)` first.
