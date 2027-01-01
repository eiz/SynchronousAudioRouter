// Copyright (c) 2026 Itty Bitty Binaries, Inc.
// SPDX-License-Identifier: MIT

//! The position table, and what a stream that reports a delay answers from
//! it.
//!
//! Windows learns how late a stream is heard by asking for its presentation
//! position, the number of the frame that is being heard. It asks only on a
//! pin that has the "set write packet" property, and there it also moves
//! audio in packets: it does not read the position register, but asks how
//! many packets the host has taken, and says which one it has written.
//! Microsoft documents those requests for PortCls miniports, as methods of
//! `IMiniportWaveRTOutputStream`.
//!
//! The table is the host's (`SarStreamPosition` in `sar.h`). Nothing read
//! from it is used for anything but arithmetic on the numbers Windows is
//! given: a wrong value makes a wrong answer, nothing more.
#![forbid(unsafe_code)]

use core::sync::atomic::{fence, Ordering};

use ntstatus::NtStatus;

use crate::layout::CELL_SIZE;
use crate::registers::RegisterTable;
use crate::wire::{get_u32, put_u32, put_u64};

/// Size of one record of the position table.
pub const POSITION_RECORD_SIZE: u32 = 24;

/// Field offsets within a position record.
pub mod offset {
    pub const SEQUENCE: u32 = 0;
    pub const GENERATION: u32 = 4;
    pub const FRAMES: u32 = 8;
    pub const TIME: u32 = 16;
}

/// Longest delay a host may give: ten seconds at the highest sample rate.
pub const MAX_PRESENTATION_DELAY: u32 = 10 * crate::layout::MAX_SAMPLE_RATE;

/// How often a record that is being written is looked at again. The host
/// writes one in a few instructions, so the second look nearly always finds
/// it finished; a host that was stopped in the middle must not hang the
/// caller.
const READ_ATTEMPTS: u32 = 64;

/// What the host last published about an endpoint's stream.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Published {
    /// The `generation` register of the stream this is about.
    pub generation: u32,
    /// Frames the host has taken from that stream.
    pub frames: u64,
    /// The performance counter when it had.
    pub time: u64,
}

/// Byte offset of position record `index` from the start of the register
/// table: the position table is the cell after the register table's.
pub fn position_record_offset(index: u32) -> u32 {
    CELL_SIZE + index * POSITION_RECORD_SIZE
}

/// Reads position record `index`; `None` if it was being written on every
/// attempt.
///
/// `index` must be below the number of endpoints (2,340); the caller
/// validates it when the endpoint is created.
pub fn read_position<T: RegisterTable + ?Sized>(table: &T, index: u32) -> Option<Published> {
    let base = position_record_offset(index);
    let long = |offset: u32| {
        u64::from(table.read(base + offset)) | u64::from(table.read(base + offset + 4)) << 32
    };
    for _ in 0..READ_ATTEMPTS {
        let before = table.read(base + offset::SEQUENCE);
        if before & 1 == 0 {
            fence(Ordering::Acquire);
            let published = Published {
                generation: table.read(base + offset::GENERATION),
                frames: long(offset::FRAMES),
                time: long(offset::TIME),
            };
            fence(Ordering::Acquire);
            if table.read(base + offset::SEQUENCE) == before {
                return Some(published);
            }
        }
        core::hint::spin_loop();
    }
    None
}

/// How a stream's buffer is divided into packets: one for each notification
/// the client asked for.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Packets {
    /// Frames in one packet. Not zero.
    frames: u32,
    /// Packets in the buffer: 1 or 2.
    count: u32,
}

impl Packets {
    /// `None` for a buffer that has no packets: no notifications, more than
    /// the host serves, or a size they do not divide. Without notifications
    /// (an exclusive-mode stream that polls) Windows follows the position
    /// register on any endpoint, and does not learn of the delay.
    pub fn of(buffer_frames: u32, notification_count: u32) -> Option<Self> {
        if !matches!(notification_count, 1 | 2) || buffer_frames == 0 || buffer_frames % notification_count != 0 {
            return None;
        }
        Some(Self { frames: buffer_frames / notification_count, count: notification_count })
    }

    /// Frames in `count` packets, which can be negative.
    pub fn frames_in(&self, count: i32) -> i64 {
        i64::from(count) * i64::from(self.frames)
    }

    /// Both numbers in one word, for keeping in an atomic; zero is "none".
    pub fn to_word(packets: Option<Self>) -> u64 {
        packets.map_or(0, |packets| u64::from(packets.frames) << 32 | u64::from(packets.count))
    }

    /// The inverse of [`to_word`](Self::to_word).
    pub fn from_word(word: u64) -> Option<Self> {
        let (frames, count) = ((word >> 32) as u32, word as u32);
        (frames != 0 && matches!(count, 1 | 2)).then_some(Self { frames, count })
    }

    /// Packets the host has taken completely once it has taken `frames`.
    /// Windows counts them in 32 bits, which wrap.
    pub fn completed(&self, frames: u64) -> u32 {
        (frames / u64::from(self.frames)) as u32
    }

    /// Whether Windows may have written packet `number` when the host has
    /// taken `frames`.
    ///
    /// The host takes audio in whole periods and at one moment, so a packet
    /// is late from the moment its first frame has been taken, and not
    /// before: a packet that is next in line but untouched is in time.
    /// (Microsoft's text counts that one as late. It has a device in mind
    /// that reads all the time.) While the stream is not running nothing is
    /// taken, and nothing is late.
    ///
    /// Errors: `STATUS_DATA_LATE_ERROR`; `STATUS_DATA_OVERRUN` for a packet
    /// the buffer has no room for yet. After either, Windows asks for the
    /// packet count and goes on from there.
    pub fn check_write(&self, number: u32, frames: u64, running: bool) -> Result<(), NtStatus> {
        let current = self.completed(frames);
        // Serial number arithmetic: the counts wrap.
        let ahead = number.wrapping_sub(current) as i32;
        let partly_taken = frames % u64::from(self.frames) != 0;
        if running && (ahead < 0 || (ahead == 0 && partly_taken)) {
            Err(NtStatus::DATA_LATE_ERROR)
        } else if ahead > 1 {
            // One ahead of the current packet is what Windows writes when it
            // is notified, whether the buffer has one packet or two. It goes
            // further when the host stands still, because it waits only some
            // 16 ms for a notification. By the time the driver is told, the
            // audio is in the buffer, over a packet that the host has yet to
            // take and may now take half written. Only a copy of every packet
            // would prevent that, and the driver does not touch samples.
            Err(NtStatus::DATA_OVERRUN)
        } else {
            Ok(())
        }
    }
}

/// What the count of writes starts from, so that the first makes it 1, or 0
/// if the stream is an `exclusive`-mode client's.
///
/// Such a client fills a buffer ahead of the start, which Windows calls
/// packet 1, and the next as soon as the stream runs. That is packet 1 again,
/// in place of the first, unless the host has taken a packet by then. So what
/// it writes second belongs in packet 1, and the first came before.
pub fn writes_before_first(exclusive: bool) -> u32 {
    if exclusive {
        // One less than 0: the count wraps.
        u32::MAX
    } else {
        0
    }
}

/// How many packets of audio Windows has produced and lost, once it has said
/// that it wrote a packet and that made `writes` of them, counted from
/// [`writes_before_first`], the last being packet `number`.
///
/// Windows produces one packet of audio for each time it says so, whatever
/// the answer, and in the ordinary course the first is packet 1 and each is
/// one more than the last. If a write fails because the host stands still,
/// its audio is lost, and Windows goes on with an earlier number than
/// it would have: the result grows by what was lost. If Windows itself was
/// late, it leaves numbers out, and the result falls.
pub fn lost_packets(writes: u32, number: u32) -> i32 {
    // The counts wrap; their difference is small.
    writes.wrapping_sub(number) as i32
}

/// The frame of the stream that is being heard, when the host has taken
/// `frames`, each is heard `delay` frames after it was taken, and `lost`
/// frames were never put in the buffer. Windows takes the answer for the
/// frame of what it produced, and does not itself allow for what it lost: the
/// clock it gives applications would stay out by that much. A loss counts as
/// soon as it happens, a little before the audio that follows it is heard.
pub fn presented(frames: u64, delay: u32, lost: i64) -> u64 {
    i64::try_from(frames)
        .unwrap_or(i64::MAX)
        .saturating_sub(i64::from(delay))
        .saturating_add(lost)
        .max(0) as u64
}

/// `KSPROPERTY_RTAUDIO_PACKETCOUNT`: a `ULONG`.
pub fn packet_count_reply(count: u32) -> [u8; 4] {
    count.to_le_bytes()
}

/// `KSPROPERTY_RTAUDIO_PRESENTATION_POSITION`: a
/// `KSAUDIO_PRESENTATION_POSITION`.
pub fn presentation_reply(frames: u64, time: u64) -> [u8; 16] {
    let mut out = [0u8; 16];
    put_u64(&mut out, 0, frames);
    put_u64(&mut out, 8, time);
    out
}

/// The packet number in a `KSRTAUDIO_SETWRITEPACKET_INFO`; `None` if the
/// value is too short to be one.
pub fn written_packet(value: &[u8]) -> Option<u32> {
    (value.len() >= 12).then(|| get_u32(value, 0))
}

/// Encodes a `KSRTAUDIO_SETWRITEPACKET_INFO` (for tests).
pub fn write_packet_info(number: u32) -> [u8; 12] {
    let mut out = [0u8; 12];
    put_u32(&mut out, 0, number);
    out
}

#[cfg(test)]
mod tests {
    use std::cell::{Cell, RefCell};

    use super::*;
    use crate::layout::MAX_ENDPOINTS;

    struct Table {
        words: RefCell<Vec<u32>>,
        reads: Cell<u32>,
        /// Called with the number of the read about to be made.
        before_read: Box<dyn Fn(u32, &mut Vec<u32>)>,
    }

    impl Table {
        fn new(before_read: impl Fn(u32, &mut Vec<u32>) + 'static) -> Self {
            Self {
                words: RefCell::new(vec![0; 2 * CELL_SIZE as usize / 4]),
                reads: Cell::new(0),
                before_read: Box::new(before_read),
            }
        }

        fn put(&self, index: u32, sequence: u32, published: Published) {
            store(&mut self.words.borrow_mut(), index, sequence, published);
        }
    }

    fn store(words: &mut [u32], index: u32, sequence: u32, published: Published) {
        let at = (position_record_offset(index) / 4) as usize;
        words[at] = sequence;
        words[at + 1] = published.generation;
        words[at + 2] = published.frames as u32;
        words[at + 3] = (published.frames >> 32) as u32;
        words[at + 4] = published.time as u32;
        words[at + 5] = (published.time >> 32) as u32;
    }

    impl RegisterTable for Table {
        fn read(&self, offset: u32) -> u32 {
            let n = self.reads.get();
            self.reads.set(n + 1);
            (self.before_read)(n, &mut self.words.borrow_mut());
            self.words.borrow()[(offset / 4) as usize]
        }
        fn write(&self, _: u32, _: u32) {
            panic!("the driver never writes the position table");
        }
        fn publish(&self, _: u32, _: u32) {
            panic!("the driver never writes the position table");
        }
    }

    const A: Published = Published { generation: 5, frames: 0x1_0000_0002, time: 0x3_0000_0004 };
    const B: Published = Published { generation: 5, frames: 0x2_0000_0009, time: 0x4_0000_0001 };

    #[test]
    fn records_fit_in_their_cell_and_are_aligned() {
        let last = position_record_offset(MAX_ENDPOINTS - 1);
        assert!(last + POSITION_RECORD_SIZE <= 2 * CELL_SIZE);
        assert_eq!(position_record_offset(0), CELL_SIZE);
        // The two 64-bit fields are aligned in every record, so that a
        // 64-bit host stores each at once.
        for index in 0..MAX_ENDPOINTS {
            assert_eq!((position_record_offset(index) + offset::FRAMES) % 8, 0);
            assert_eq!((position_record_offset(index) + offset::TIME) % 8, 0);
        }
    }

    #[test]
    fn reads_a_finished_record_at_once() {
        let table = Table::new(|_, _| {});
        table.put(7, 4, A);
        assert_eq!(read_position(&table, 7), Some(A));
        assert_eq!(table.reads.get(), 7);
        assert_eq!(read_position(&table, 8), Some(Published::default()), "never written: all zero");
    }

    #[test]
    fn never_returns_a_mixture() {
        // The host replaces A by B completely, just before any one read of
        // the first pass.
        for at in 0..7 {
            let table = Table::new(move |n, words| {
                if n == at {
                    store(words, 3, 6, B);
                }
            });
            table.put(3, 4, A);
            let read = read_position(&table, 3).unwrap();
            assert!(read == A || read == B, "write before read {at}: {read:?}");
        }
        // The same, but the write is still going on for a while.
        for at in 0..7 {
            let table = Table::new(move |n, words| {
                if n == at {
                    store(words, 3, 5, Published { time: A.time, ..B });
                } else if n == at + 5 {
                    store(words, 3, 6, B);
                }
            });
            table.put(3, 4, A);
            let read = read_position(&table, 3).unwrap();
            assert!(read == A || read == B, "write from read {at}: {read:?}");
        }
    }

    #[test]
    fn gives_up_on_a_record_nobody_finishes() {
        let table = Table::new(|_, _| {});
        table.put(0, 9, A);
        assert_eq!(read_position(&table, 0), None);
        assert_eq!(table.reads.get(), READ_ATTEMPTS);
    }

    #[test]
    fn packets_of_a_buffer() {
        assert_eq!(Packets::of(960, 2), Some(Packets { frames: 480, count: 2 }));
        assert_eq!(Packets::of(480, 1), Some(Packets { frames: 480, count: 1 }));
        for (frames, notifications) in [(960, 0), (960, 3), (0, 2), (961, 2), (960, u32::MAX)] {
            assert_eq!(Packets::of(frames, notifications), None, "{frames} {notifications}");
        }
    }

    #[test]
    fn packets_survive_the_word() {
        for packets in [None, Packets::of(960, 2), Packets::of(1, 1), Packets::of(u32::MAX, 1)] {
            assert_eq!(Packets::from_word(Packets::to_word(packets)), packets);
        }
        assert_eq!(Packets::from_word(480 << 32), None);
        assert_eq!(Packets::from_word(2), None);
        assert_eq!(Packets::from_word(480 << 32 | 3), None);
    }

    #[test]
    fn completed_counts_whole_packets_and_wraps() {
        let p = Packets::of(960, 2).unwrap();
        assert_eq!(p.completed(0), 0);
        assert_eq!(p.completed(479), 0);
        assert_eq!(p.completed(480), 1);
        assert_eq!(p.completed(480 * (1 << 32) + 480 * 5), 5);
    }

    #[test]
    fn writes_in_the_ordinary_rhythm_are_in_time() {
        let p = Packets::of(960, 2).unwrap();
        // Before the stream runs Windows fills packet 0, and may fill 1.
        assert_eq!(p.check_write(0, 0, false), Ok(()));
        assert_eq!(p.check_write(1, 0, false), Ok(()));
        // Notified that packet k is done, it writes k + 1 ahead.
        for k in 0..10u32 {
            assert_eq!(p.check_write(k + 1, 480 * u64::from(k), true), Ok(()));
            // A whole notification late, but nothing of it was taken yet.
            assert_eq!(p.check_write(k, 480 * u64::from(k), true), Ok(()));
        }
    }

    #[test]
    fn a_packet_is_late_once_its_first_frame_is_gone() {
        let p = Packets::of(960, 2).unwrap();
        assert_eq!(p.check_write(3, 480 * 3, true), Ok(()));
        // A 64-frame period into packet 3.
        assert_eq!(p.check_write(3, 480 * 3 + 64, true), Err(NtStatus::DATA_LATE_ERROR));
        assert_eq!(p.check_write(4, 480 * 3 + 64, true), Ok(()));
        assert_eq!(p.check_write(2, 480 * 3, true), Err(NtStatus::DATA_LATE_ERROR));
        // Paused, nothing is taken: a packet may be written again.
        assert_eq!(p.check_write(3, 480 * 3 + 64, false), Ok(()));
    }

    #[test]
    fn a_packet_the_buffer_has_no_room_for_fails() {
        for p in [Packets::of(960, 2).unwrap(), Packets::of(480, 1).unwrap()] {
            assert_eq!(p.check_write(2, 0, false), Err(NtStatus::DATA_OVERRUN));
            assert_eq!(p.check_write(5, 480 * 3, true), Err(NtStatus::DATA_OVERRUN));
            assert_eq!(p.check_write(4, 480 * 3, true), Ok(()));
        }
    }

    #[test]
    fn packet_numbers_wrap() {
        let p = Packets::of(960, 2).unwrap();
        let before = 480 * u64::from(u32::MAX);
        assert_eq!(p.completed(before), u32::MAX);
        assert_eq!(p.check_write(0, before, true), Ok(()));
        assert_eq!(p.check_write(1, before, true), Err(NtStatus::DATA_OVERRUN));
        assert_eq!(p.check_write(u32::MAX, before + 480, true), Err(NtStatus::DATA_LATE_ERROR));
    }

    #[test]
    fn presented_lags_and_starts_at_zero() {
        assert_eq!(presented(0, 480, 0), 0);
        assert_eq!(presented(479, 480, 0), 0);
        assert_eq!(presented(481, 480, 0), 1);
        assert_eq!(presented(1 << 40, 480, 0), (1 << 40) - 480);
        assert_eq!(presented(1000, 480, 960), 1480);
        assert_eq!(presented(1000, 480, -960), 0);
        // Whatever the host and the client say, it is only a number.
        assert_eq!(presented(u64::MAX, 0, i64::MAX), i64::MAX as u64);
        assert_eq!(presented(0, u32::MAX, i64::MIN), 0);
    }

    /// Plays a list of packet numbers and returns the packets lost after each.
    fn lost_after(numbers: &[u32]) -> Vec<i32> {
        (writes_before_first(false) + 1..).zip(numbers).map(|(writes, number)| lost_packets(writes, *number)).collect()
    }

    #[test]
    fn nothing_is_lost_while_the_numbers_go_up_by_one() {
        assert_eq!(lost_after(&[1, 2, 3, 4]), [0, 0, 0, 0]);
        assert_eq!(lost_packets(u32::MAX, u32::MAX), 0);
        assert_eq!(lost_packets(0, 0), 0, "both have wrapped");
        assert_eq!(lost_packets(1, u32::MAX), 2);
    }

    // The sequences below were traced on Windows 10 and 11, and the clock was
    // out by as many packets.

    #[test]
    fn a_host_that_stands_still_costs_what_windows_wrote_meanwhile() {
        // For 15 ms: packet 3 has no room, and is written again with the
        // audio after it.
        assert_eq!(lost_after(&[1, 2, 3, 3, 4, 5]), [0, 0, 0, 1, 1, 1]);
        // For 40 ms: Windows goes back by one.
        assert_eq!(lost_after(&[1, 2, 3, 2, 3, 4]), [0, 0, 0, 2, 2, 2]);
        // For 200 ms: over and over.
        assert_eq!(lost_after(&[1, 2, 3, 2, 3, 2, 3]), [0, 0, 0, 2, 2, 4, 4]);
    }

    #[test]
    fn an_exclusive_stream_begins_a_packet_earlier() {
        let lost_after = |numbers: &[u32]| -> Vec<i32> {
            let mut writes = writes_before_first(true);
            let count = |number: &u32| {
                writes = writes.wrapping_add(1);
                lost_packets(writes, *number)
            };
            numbers.iter().map(count).collect()
        };
        // The second buffer goes over the first, which is never heard.
        assert_eq!(lost_after(&[1, 1, 2, 3]), [-1, 0, 0, 0]);
        // The host took a packet before the second was written. The first is
        // heard as well, and all that follows a packet later.
        assert_eq!(lost_after(&[1, 2, 3, 4]), [-1, -1, -1, -1]);
        // Windows was late with the third.
        assert_eq!(lost_after(&[1, 1, 3, 4]), [-1, 0, -1, -1]);
    }

    #[test]
    fn numbers_windows_leaves_out_when_it_is_late_are_the_opposite() {
        assert_eq!(lost_after(&[1, 2, 5, 6]), [0, 0, -2, -2]);
        // The host had taken a packet before Windows wrote its first.
        assert_eq!(lost_after(&[2, 3, 4]), [-1, -1, -1]);
        // Both in one start: the host does not begin for 47 ms, and then
        // takes five periods at once.
        assert_eq!(lost_after(&[1, 1, 1, 1, 2, 4, 6]), [0, 1, 2, 3, 3, 2, 1]);
        let p = Packets::of(960, 2).unwrap();
        assert_eq!(p.frames_in(-2), -960);
        assert_eq!(p.frames_in(3), 1440);
    }

    #[test]
    fn replies() {
        assert_eq!(packet_count_reply(0x0102_0304), [4, 3, 2, 1]);
        let r = presentation_reply(0x0102_0304_0506_0708, 9);
        assert_eq!(&r[..8], &[8, 7, 6, 5, 4, 3, 2, 1]);
        assert_eq!(&r[8..], &[9, 0, 0, 0, 0, 0, 0, 0]);
        assert_eq!(written_packet(&write_packet_info(77)), Some(77));
        assert_eq!(written_packet(&[0; 11]), None);
    }
}
