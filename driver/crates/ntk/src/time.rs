// Copyright (c) 2026 Itty Bitty Binaries, Inc.
// SPDX-License-Identifier: MIT

//! The performance counter.

use wdk_sys::{ntddk::KeQueryPerformanceCounter, LARGE_INTEGER};

/// The performance counter now: what `QueryPerformanceCounter` gives a
/// program. May be called at any IRQL.
pub fn performance_counter() -> u64 {
    // SAFETY: the routine takes an optional pointer for the frequency and
    // may be called at any IRQL.
    let now = unsafe { KeQueryPerformanceCounter(core::ptr::null_mut()) };
    // SAFETY: the routine sets all 64 bits of the union.
    let ticks = unsafe { now.QuadPart };
    // The counter starts at zero with the machine and is never negative.
    ticks as u64
}

/// Ticks of the performance counter in a second. Fixed while Windows runs.
/// May be called at any IRQL.
pub fn performance_frequency() -> u64 {
    let mut frequency = LARGE_INTEGER::default();
    // SAFETY: `frequency` is a live, writable LARGE_INTEGER, and the routine
    // may be called at any IRQL.
    unsafe { KeQueryPerformanceCounter(&mut frequency) };
    // SAFETY: the routine sets all 64 bits of the union.
    let ticks = unsafe { frequency.QuadPart };
    ticks as u64
}
