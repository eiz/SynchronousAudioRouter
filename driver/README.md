<!-- Copyright (c) 2026 Itty Bitty Binaries, Inc. SPDX-License-Identifier: MIT -->

# SynchronousAudioRouter.sys

The kernel driver of Synchronous Audio Router, written in Rust.

It was written from a behavioral specification, [docs/behavior.md](docs/behavior.md),
without reference to the C++ driver it replaces. Appendix A of that document
is the binary interface the driver shares with SAR's user-mode software; the
user-mode side of the same interface is `SynchronousAudioRouter/sar.h`.

Unlike the rest of this repository, everything under `driver/` is licensed
under the MIT license ([LICENSE](LICENSE)).

## Layout

| Crate | Role |
|---|---|
| `sar-core` | Everything that needs no kernel API: wire formats, validation, section geometry, the register update rule, format matching, the notification queue's logic. No `unsafe`; unit-tested on the development machine. |
| `ntstatus` | Status value types. |
| `ks-sys` | Raw kernel streaming bindings, generated from `ks.h` and `ksmedia.h`. |
| `ntx-sys` | The C shim for structured exception handling (`shim/seh.c`) and declarations no WDK header carries. |
| `ntk` | Safe wrappers over the kernel APIs the driver uses. |
| `ks` | Safe wrappers over kernel streaming (AVStream). |
| `sar-driver` | The driver. Only its entry point contains `unsafe`. |

`unsafe` is confined to `ntk`, `ks` and the `-sys` crates. The only C is
`ntx-sys/shim/seh.c`: five functions, each one `__try` block, around an
access to user memory or around locking pages in memory, both of which report
failure by raising an exception that Rust cannot catch.

## Building

The kernel crates build on a Windows host only (Microsoft's `wdk-sys` needs
one), with the Windows Driver Kit, rustup, and a `libclang.dll` for bindgen
(Visual Studio's "C++ Clang tools" component provides one; otherwise set
`LIBCLANG_PATH`). `rust-toolchain.toml` pins the compiler; rustup installs
it on first use. Microsoft's driver crates are pinned exactly in `Cargo.toml`.

On Windows, from this directory:

    cargo test
    cargo build --release --target x86_64-pc-windows-msvc -p sar-driver

The image is `target\x86_64-pc-windows-msvc\release\SynchronousAudioRouter.dll`;
`tools\Package-SarDriver.ps1` at the top of the repository turns it into a
driver package.

From WSL, `./build.sh` runs the unit tests there, mirrors the sources to the
Windows side, builds with the Windows cargo and leaves the image, its symbols
and the INF in `./package`.

## Documents

[docs/behavior.md](docs/behavior.md) says what the driver does, and describes
its binary interface. It is kept up to date: a change to what the driver does
changes it too.

What else a change turns up goes here:

| What | Where |
|---|---|
| Why the code has to be the way it is, including what Windows was found to do that Microsoft does not document | A comment at that code |
| How something was measured, and what was tried and dropped | The commit message or the pull request |

[docs/history](docs/history) is not maintained. It holds the notes from when
the driver was first written: [SPEC-GAPS.md](docs/history/SPEC-GAPS.md), what
the specification left open and how each point was settled, and
[PROVENANCE.md](docs/history/PROVENANCE.md), the sources consulted.

Because of the license, no code goes into `driver/` from the rest of this
repository or from the C++ driver in its history.
