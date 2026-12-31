<!-- Copyright (c) 2026 Itty Bitty Binaries, Inc. SPDX-License-Identifier: MIT -->

# SynchronousAudioRouter.sys

The kernel driver of Synchronous Audio Router, written in Rust.

The binary interface it shares with SAR's user-mode software is defined in
`sar-core` for the driver and in `SynchronousAudioRouter/sar.h` for user mode.

Unlike the rest of this repository, everything under `driver/` is licensed
under the MIT license ([LICENSE](LICENSE)).

## Layout

| Crate | Role |
|---|---|
| `sar-core` | Everything that doesn't need kernel APIs: wire formats, validation, section geometry, the register update rule, format matching, the notification queue's logic. No `unsafe`; unit-tested on the development machine. |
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

There is no separate description of the driver to keep up to date. What a
change turns up goes here:

| What | Where |
|---|---|
| What the host and the driver have to agree on | A comment in `SynchronousAudioRouter/sar.h` |
| Why the code has to be the way it is, including what Windows was found to do that Microsoft does not document | A comment at that code |
| How something was measured, and what was tried and dropped | The commit message or the pull request |

[docs/history](docs/history) holds the documents from when the driver was
first written. They are not maintained:

- [behavior.md](docs/history/behavior.md): the specification. The Rust driver
  was originally written based on this specification, without reference to the
  C++ driver which it replaces. Comments that cite a section ("section 8",
  "A.5") mean this document. New comments should give the reason itself
  instead.
- [SPEC-GAPS.md](docs/history/SPEC-GAPS.md): what the specification left open,
  and how each point was settled.
- [PROVENANCE.md](docs/history/PROVENANCE.md): the sources consulted.
