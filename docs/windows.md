# Windows

vigil is meant to run on Windows on the same x86 boxes it runs on with
Linux (`docs/platforms/intel.md`): the decoder through libavcodec's
hwaccel is shared already (`src/platform/x86/av_dec.c`). This page is
where that stands. So far **the core and its unit tests** build for
Windows x86-64 with MinGW-w64; `vigild` itself, its system layer
(`src/sys`), the API and the UI do not yet.

## How the code stays POSIX

`src/core` is POSIX and has no `#ifdef` on the system (CLAUDE.md). On a
Windows build `src/compat/win32/vg_w32.h` is put in front of every file of
vigil's own (`-include`, through the `vigil_compat` library that
`vigil_core` links), and supplies what Windows lacks or does differently,
under the POSIX names:

- **Sockets** are descriptors of their own table (from 4096, files below
  it), not Winsock `SOCKET`s, so an `int` is a descriptor whatever it is
  and `close()`, `read()`, `write()`, `fcntl()` and `poll()` work on both.
  The socket calls set `errno` from Winsock's errors; a non-blocking
  `connect()` gives `EINPROGRESS`.
- **What Winsock does not do as POSIX says**, done in `compat.c`:
  `SO_RCVTIMEO`/`SO_SNDTIMEO` (kept per socket and waited for with
  `WSAPoll`; Winsock's own leave the socket undefined when they expire, and
  did not expire at all under wine); a send that times out returns what
  it sent; `shutdown()` and `close()` wake a thread blocked in `accept()`
  or `recv()`; `MSG_DONTWAIT`; `SO_REUSEADDR` on TCP is
  `SO_EXCLUSIVEADDRUSE` (Winsock's lets another socket take a port in
  use); `socketpair()` (loopback TCP); `sendmsg()`/`recvmsg()` with
  Linux's `IP_PKTINFO`; `getifaddrs()`, `if_nametoindex()` (interfaces by
  their friendly name, "Ethernet").
- **Files** open with every sharing mode, so a file another handle has
  open can be replaced by `rename()` (which replaces an existing file,
  `MoveFileEx`) or deleted, as on POSIX; always binary (no `\n` to
  `\r\n`); 64-bit offsets; `pread()`/`pwrite()`, `fsync()`,
  `posix_fallocate()`, `statvfs()`, `mkstemp()`, `mkdtemp()`,
  `realpath()`, `link()`, `symlink()`.
- `stat()` reports the owner's permission bits only: the C runtime makes
  the group's and others' up from the owner's (0666 for any writable
  file), and the code's checks for a file others can read would always
  fire. Who may read a file is the ACL's business here.
- `getrandom` (the system call `vg_random.c` makes) is the system's
  generator, `BCryptGenRandom`.
- No `#ifdef` was needed in the core. Two changes were portable ones:
  `qos.h` became `vg_qos.h` (Windows has a `qos.h` its `winsock2.h`
  includes), and the tests remove their files in C (`tests/test_fs.h`)
  rather than through `rm -rf`.

The analog decoder chips' drivers (`src/platform/afe`) build too; their
Linux I2C buses do not (`afe_i2c_none.c`): a PC has no DVR board.

## Build

On Linux, with the MinGW-w64 toolchain (Debian, Ubuntu: `mingw-w64`):

```sh
scripts/windows/build-deps.sh /opt/w64      # libyaml 0.2.5, mbedTLS 3.6.5, static
cmake -B build-win -G Ninja --toolchain cmake/toolchains/mingw.cmake -DVIGIL_WIN_DEPS=/opt/w64
cmake --build build-win
```

The executables are static (no MinGW DLLs beside them). CI builds the same
(`Windows build`), without running the tests.

## Tests under wine

```sh
cmake -B build-win ... -DCMAKE_CROSSCOMPILING_EMULATOR=wine
cmake --build build-win
cd build-win && WINEDEBUG=-all ctest
```

## Verified

With wine 11.22 on Linux, not on Windows itself. The build from Debian
trixie's MinGW-w64 (gcc 14, UCRT), 23 test programs: 20 pass (`rec`,
`rec_multi`, `play`, `replay`, the protocols, PTZ, detection, camera
settings, discovery, the AFE drivers, ...); of all their checks, 3832 of
3905 pass. The 73 that do not are in `core` (17 of 1329), `logs` (5 of 77)
and `vbackup` (51 of 70), all of them below.

The build from Ubuntu 24.04's MinGW-w64 (msvcrt, as CI's) compiles with
no warning; `rec`, `afe`, `dahua`, `detect`, `camset`, `ptz` and `talk`
passed under wine.

What does not pass yet, each a step of its own:

- **Time zones** (12 checks in `core`): the C runtime takes no IANA
  name (`TZ=America/New_York`), and `strftime("%z")` gives the zone's name,
  not its offset. Local time on Windows needs a time zone database of its
  own.
- **Where recordings go** (`rec_place.c`; 59 checks: 3 in `core`, 5 in
  `logs`, 51 in `vbackup`, which refuses any destination not from `/`): a recording directory is an absolute path from `/`, and what
  it is on comes from `/proc/self/mountinfo`. On Windows it is `C:/...`, and
  a disk is a fixed NTFS volume (`GetVolumeInformation`, `GetDriveType`).
- **DSCP over IPv6**: Windows has no `IPV6_TCLASS` (IPv4's `IP_TOS` it takes
  and ignores; the QoS2 API is how it marks packets).
- `/dev/shm on this host`: wine shows the Linux host's own `/dev/shm` and
  mountinfo through its `Z:` drive; on Windows there are none, and the
  check does not run.

Not verified: any of it on Windows itself; `vigild`.
