// Copyright (c) 2026 Itty Bitty Binaries, Inc.
// SPDX-License-Identifier: MIT

//! The shortest period Windows' audio engine may use on an endpoint.
//!
//! The engine moves shared-mode audio once per period, and its default is
//! 10 ms. A driver can set a minimum in a property of the endpoint's device
//! interface, `DEVPKEY_KsAudio_PacketSize_Constraints2`. If it is below 10 ms,
//! applications that ask for a shorter period (`IAudioClient3`) can have one,
//! down to the minimum. If it is above, it becomes the default, for every
//! application. Microsoft documents the first and not the second; both
//! Windows 10 22H2 and Windows 11 25H2 do it.
#![forbid(unsafe_code)]

use crate::wire::put_u32;

/// Frames in the longest period the engine can have, 100 ms. Windows takes a
/// longer minimum without complaint, and then fails every stream with
/// `AUDCLNT_E_INVALID_DEVICE_PERIOD`.
pub fn longest_engine_period(sample_rate: u32) -> u32 {
    sample_rate / 10
}

/// Size of a `KSAUDIO_PACKETSIZE_CONSTRAINTS2`. The structure ends with an
/// array of constraints for single signal processing modes, and its size
/// includes one element even if, as here, there are none. Windows ignores a
/// shorter value.
pub const CONSTRAINTS_SIZE: usize = 40;

/// The property's value for a minimum of `frames` at `sample_rate`; `None`
/// for no minimum, which is to say no property.
///
/// The value is in units of 100 ns, and Windows rounds it up to whole frames.
/// So it is rounded down here: 256 frames at 48 kHz are 53,333 and a third,
/// and 53,334 would become 257 frames.
pub fn constraints(frames: u32, sample_rate: u32) -> Option<[u8; CONSTRAINTS_SIZE]> {
    if frames == 0 {
        return None;
    }
    let period = (u64::from(frames) * 10_000_000).checked_div(u64::from(sample_rate))?;
    let mut out = [0u8; CONSTRAINTS_SIZE];
    // MinPacketPeriodInHns. The rest stays zero: packets of any alignment
    // (FILE_BYTE_ALIGNMENT), no largest packet, and no modes.
    put_u32(&mut out, 0, u32::try_from(period).ok()?);
    Some(out)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::layout::{MAX_SAMPLE_RATE, MIN_SAMPLE_RATE};
    use crate::wire::get_u32;

    /// What Windows makes of the value (`HnsToBlocksRU` in its audio service).
    fn windows_frames(value: &[u8; CONSTRAINTS_SIZE], sample_rate: u32) -> u64 {
        (u64::from(get_u32(value, 0)) * u64::from(sample_rate)).div_ceil(10_000_000)
    }

    #[test]
    fn windows_gets_the_same_number_of_frames() {
        for rate in [MIN_SAMPLE_RATE, 11_025, 22_050, 44_100, 48_000, 88_200, 96_000, 176_400, MAX_SAMPLE_RATE] {
            for frames in 1..=8192 {
                let value = constraints(frames, rate).unwrap();
                assert_eq!(windows_frames(&value, rate), u64::from(frames), "{frames} at {rate}");
            }
            assert_eq!(windows_frames(&constraints(rate, rate).unwrap(), rate), u64::from(rate));
        }
    }

    #[test]
    fn layout() {
        let value = constraints(768, 48_000).unwrap();
        assert_eq!(get_u32(&value, 0), 160_000, "16 ms");
        assert!(value[4..].iter().all(|byte| *byte == 0));
    }

    #[test]
    fn longest() {
        assert_eq!(longest_engine_period(48_000), 4_800);
        // 100 ms, never more.
        for rate in MIN_SAMPLE_RATE..=MAX_SAMPLE_RATE {
            let value = constraints(longest_engine_period(rate), rate).unwrap();
            assert!(get_u32(&value, 0) <= 1_000_000, "{rate}");
        }
    }

    #[test]
    fn no_minimum() {
        assert_eq!(constraints(0, 48_000), None);
        assert_eq!(constraints(480, 0), None);
    }
}
