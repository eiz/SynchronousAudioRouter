// Copyright (c) 2026 Itty Bitty Binaries, Inc.
// SPDX-License-Identifier: MIT

//! One endpoint: its two filter factories, its stream, and the property
//! requests Windows makes on it (sections 7, 8 and 9).
//!
//! # Locks (section 14)
//!
//! An endpoint's lock guards its own memory and is never held across a call
//! that can wait on another part of the system. Three things follow.
//!
//! * A view of the section is mapped, and unmapped, with the lock released.
//!   Whoever mapped one takes the lock again to hand it over, and if the
//!   endpoint has changed meanwhile, removes it.
//! * The two filter factories are not used under the lock. A thread that
//!   has kernel streaming calls to make on them takes them out of the
//!   endpoint's state, makes the calls, and puts them back or deletes them.
//!   While they are out, nobody else can touch them; somebody who wants the
//!   endpoint withdrawn meanwhile takes its owner away and waits for the
//!   thread that has the factories to notice and delete them.
//! * A request that fails for what it says, not for the state of the
//!   endpoint, fails before the lock is taken.
//!
//! On an endpoint that reports a delay, the audio engine's real-time thread
//! makes a request for every packet it writes, some hundred times a second.
//! Those requests do not take the lock at all, because a thread that holds it
//! can be preempted for longer than a period. What they need to know of the
//! stream is kept in atomics as well ([`Reported`]).
#![forbid(unsafe_code)]

use alloc::vec::Vec;
use core::{
    num::NonZeroU32,
    sync::atomic::{AtomicBool, AtomicI32, AtomicU32, AtomicU64, AtomicUsize, Ordering},
};

use ks::{
    device::{Device, DeviceGuard},
    filter::{DataFormat, FilterFactory, Pin, PropertyCall, Target},
    guids, ids,
};
use ntk::{
    alloc_ext::Shared,
    interface::{DeviceInterface, PropertyKey},
    object::EventObject,
    registry::{RegistryKey, KEY_CREATE_SUB_KEY, KEY_SET_VALUE},
    section::UserView,
    sync::{Completion, Mutex},
    time::performance_counter,
    Guid,
};
use ntstatus::{IoStatus, NtStatus};
use sar_core::{
    buffer::{position_accuracy, stream_buffer_geometry},
    cells::CellRun,
    endpoint::{
        reference_string, Direction, EndpointRequest, FilterKind, NameString, ReferenceString, WideString,
    },
    format::{self, EndpointFormat, PinAudioRange},
    layout::CELL_SIZE,
    notify::{Notification, NotificationQueue, Pushed},
    period,
    presentation::{self, Packets, Published},
    properties::{self, BufferRequest},
    registers::{Event, StreamState, GENERATION_RUNNING},
    registry::{InterfaceValue, ValueData, INTERFACE_VALUES, MSEP_SUBKEY_PATH},
};

use crate::{
    control::NotifyQueue,
    filters::{self, pin, same_guid, TopologyFilter, WaveFilter},
    section::SharedSection,
};

/// `DEVPKEY_KsAudio_PacketSize_Constraints2` (ksmedia.h).
const PACKET_SIZE_CONSTRAINTS: PropertyKey = PropertyKey {
    set: Guid {
        Data1: 0x9404_F781,
        Data2: 0x7191,
        Data3: 0x409B,
        Data4: [0x8B, 0x0B, 0x80, 0xBF, 0x6E, 0xC2, 0x29, 0xAE],
    },
    id: 2,
};

/// One open instance of the streaming pin.
struct Stream {
    /// Identifies the pin instance that owns the stream.
    pin_key: usize,
    /// Channels of the stream, from the format it was opened with.
    channels: u32,
    /// The register table as mapped into each process that needed it.
    register_views: Vec<UserView>,
    /// The stream's buffers: the cells and their mapping in the client.
    /// Normally one; see `allocate_buffer` for why it is a list.
    buffers: Vec<(CellRun, UserView)>,
}

/// An endpoint's two filter factories.
struct Factories {
    wave: FilterFactory,
    topology: FilterFactory,
}

impl Factories {
    /// Switches the interfaces of both off.
    fn switch_off(&mut self) {
        let _ = self.wave.set_enabled(false);
        let _ = self.topology.set_enabled(false);
    }

    /// Deletes both, under the device mutex.
    fn delete(self, guard: &DeviceGuard<'_>) {
        self.wave.delete(guard);
        self.topology.delete(guard);
    }
}

struct EndpointState {
    /// The owning control handle's notification queue; `None` once the
    /// endpoint has been withdrawn ("marked as having no owner").
    owner: Option<Shared<NotifyQueue>>,
    /// Set once both factories exist and their interface paths are known.
    /// No filter can be opened before.
    ready: bool,
    /// The factories, while no thread has kernel streaming calls to make on
    /// them (module documentation). `None` before they exist, while a
    /// thread has them, and once they have been deleted.
    factories: Option<Factories>,
    /// Interface paths of the two filters, for the physical connections.
    wave_link: Vec<u16>,
    topology_link: Vec<u16>,
    stream: Option<Stream>,
}

impl EndpointState {
    /// Whether `pin` is the pin instance that has the endpoint's stream.
    fn owns_stream(&self, pin: &Pin) -> bool {
        self.stream.as_ref().is_some_and(|stream| stream.pin_key == pin.key())
    }
}

/// What the packet requests of an endpoint that reports a delay have to know
/// of its stream.
///
/// Written under the endpoint's lock, where the stream itself is, and read
/// without it. A pin is not closed while one of its own requests is in
/// progress, so a request that finds its pin here reads about its own
/// stream. The stream may change state meanwhile: a request made just then
/// is answered with the position before the change or after it, as it would
/// be if it had waited for the lock.
struct Reported {
    /// Frames between the host's taking audio and its being heard.
    delay: NonZeroU32,
    /// The pin that has the stream; 0 for none.
    pin_key: AtomicUsize,
    /// The counter in the stream's `generation`: what the host publishes is
    /// about this stream only if it says so.
    counter: AtomicU32,
    /// The packets of the stream's buffer ([`Packets::to_word`]).
    packets: AtomicU64,
    running: AtomicBool,
    /// What the host had published when the stream was last stopped. Windows
    /// counts from there. The host counts for as long as a stream is open,
    /// because it can miss a stop and a start between two of its periods.
    base: AtomicU64,
    /// How often Windows has said since then that it wrote a packet, what
    /// that is counted from ([`presentation::writes_before_first`]), and the
    /// packets of audio it has lost ([`presentation::lost_packets`]).
    writes: AtomicU32,
    writes_before_first: AtomicU32,
    lost: AtomicI32,
    /// The furthest position Windows has been told since then: the next one
    /// is not to be before it.
    heard: AtomicU64,
    /// Packets that came at the wrong time since the endpoint was created.
    late: AtomicU32,
}

/// How far the host has got with a stream since it was last stopped.
struct Taken {
    frames: u64,
    /// The performance counter when it had taken them.
    time: u64,
}

impl Reported {
    fn new(delay: NonZeroU32) -> Self {
        Self {
            delay,
            pin_key: AtomicUsize::new(0),
            counter: AtomicU32::new(0),
            packets: AtomicU64::new(0),
            running: AtomicBool::new(false),
            base: AtomicU64::new(0),
            writes: AtomicU32::new(0),
            writes_before_first: AtomicU32::new(0),
            lost: AtomicI32::new(0),
            heard: AtomicU64::new(0),
            late: AtomicU32::new(0),
        }
    }

    /// The stream starts from its beginning, with the host having taken
    /// `base` frames before.
    fn start_over(&self, base: u64) {
        self.base.store(base, Ordering::Relaxed);
        self.writes
            .store(self.writes_before_first.load(Ordering::Relaxed), Ordering::Relaxed);
        self.lost.store(0, Ordering::Relaxed);
        self.heard.store(0, Ordering::Relaxed);
    }

    /// The stream has its buffer, and nothing has been written to it yet.
    /// `exclusive` says whose stream it is.
    fn set_buffer(&self, packets: Option<Packets>, exclusive: bool) {
        let before_first = presentation::writes_before_first(exclusive);
        self.writes_before_first.store(before_first, Ordering::Relaxed);
        self.writes.store(before_first, Ordering::Relaxed);
        self.packets.store(Packets::to_word(packets), Ordering::Release);
    }

    /// The packets of the stream's buffer; `None` if it has no buffer yet, or
    /// one without notifications.
    fn packets(&self) -> Option<Packets> {
        Packets::from_word(self.packets.load(Ordering::Relaxed))
    }

    /// What the host has `published`, as far as it is about this stream.
    fn taken(&self, published: Published) -> Taken {
        if published.generation >> 1 == self.counter.load(Ordering::Relaxed) {
            let base = self.base.load(Ordering::Relaxed);
            Taken { frames: published.frames.saturating_sub(base), time: published.time }
        } else {
            // The host has not taken anything from this stream yet.
            Taken { frames: 0, time: performance_counter() }
        }
    }

    /// The frame that is being heard once the host has taken `frames`. Never
    /// before one it has returned since the stream was last stopped.
    fn frame_heard(&self, frames: u64) -> u64 {
        let lost = self
            .packets()
            .map_or(0, |packets| packets.frames_in(self.lost.load(Ordering::Relaxed)));
        let now = presentation::presented(frames, self.delay.get(), lost);
        now.max(self.heard.fetch_max(now, Ordering::Relaxed))
    }

    /// Windows says it wrote packet `number`. One stream's packets are
    /// written by one thread, one after another.
    fn count_write(&self, number: u32) {
        let writes = self.writes.load(Ordering::Relaxed).wrapping_add(1);
        self.writes.store(writes, Ordering::Relaxed);
        self.lost.store(presentation::lost_packets(writes, number), Ordering::Relaxed);
    }
}

/// One endpoint.
///
/// It is shared by the control handle that created it and by its two filter
/// factories, each of which keeps a reference for as long as the factory or
/// a filter or pin opened from it exists. So it is released, and with it its
/// hold on the section, once it has been withdrawn (the control handle lets
/// go, the factories are deleted) and the last filter and pin a client had
/// open on it has been closed (section 11, "What is released, and when").
pub struct Endpoint {
    direction: Direction,
    index: u32,
    channel_count: u32,
    id: NameString,
    name: NameString,
    wave_reference: ReferenceString,
    topology_reference: ReferenceString,
    section: Shared<SharedSection>,
    /// Set when the endpoint is about to be withdrawn: nothing new is begun
    /// on it from then on.
    withdrawing: AtomicBool,
    /// Set when the endpoint's factories are gone (or it turned out that
    /// there would never be any).
    gone: Completion,
    /// Set together with the loss of the endpoint's owner, for the requests
    /// that do not take the lock.
    disowned: AtomicBool,
    /// For an endpoint that reports a delay.
    reported: Option<Reported>,
    /// The speaker mask: per endpoint, the usual arrangement for its channel
    /// count to begin with (section 7).
    speaker_mask: AtomicU32,
    state: Mutex<EndpointState>,
}

fn not_found() -> IoStatus {
    IoStatus::status(NtStatus::NOT_FOUND)
}

impl Endpoint {
    /// Allocates an endpoint. Nothing of it exists in kernel streaming yet;
    /// see [`create_factories`](Self::create_factories).
    pub fn try_new(
        request: &EndpointRequest,
        section: Shared<SharedSection>,
        owner: Shared<NotifyQueue>,
    ) -> Result<Shared<Self>, NtStatus> {
        let layout = *section.layout();
        let id = NameString::from_units(request.id()).ok_or(NtStatus::INVALID_PARAMETER)?;
        let name = NameString::from_units(request.name()).ok_or(NtStatus::INVALID_PARAMETER)?;
        let wave_reference = reference_string(id.as_units(), request.channel_count, &layout, FilterKind::Wave)?;
        let topology_reference =
            reference_string(id.as_units(), request.channel_count, &layout, FilterKind::Topology)?;
        Shared::try_new(Self {
            direction: request.direction,
            index: request.index,
            channel_count: request.channel_count,
            id,
            name,
            wave_reference,
            topology_reference,
            section,
            withdrawing: AtomicBool::new(false),
            gone: Completion::try_new()?,
            disowned: AtomicBool::new(false),
            reported: request.presentation_delay.map(Reported::new),
            speaker_mask: AtomicU32::new(format::initial_speaker_mask(request.channel_count)),
            state: Mutex::try_new(EndpointState {
                owner: Some(owner),
                ready: false,
                factories: None,
                wave_link: Vec::new(),
                topology_link: Vec::new(),
                stream: None,
            })?,
        })
    }

    /// Creates the endpoint's two filter factories. Nothing is visible to
    /// Windows yet: the device interfaces are off until
    /// [`publish`](Self::publish).
    ///
    /// Called once, by the thread that handles the create request, with no
    /// lock held. On failure nothing of the endpoint is left in kernel
    /// streaming; that includes the case that the endpoint lost its owner
    /// meanwhile (`STATUS_FILE_CLOSED`).
    pub fn create_factories(endpoint: &Shared<Self>, device: &Device) -> Result<(), NtStatus> {
        let created = if endpoint.withdrawing.load(Ordering::Acquire) {
            // The control handle has closed already: nothing is created.
            Err(NtStatus::FILE_CLOSED)
        } else {
            Self::build_factories(endpoint, device)
        };
        let (status, factories) = match created {
            Ok((factories, wave_link, topology_link)) => {
                let mut state = endpoint.state.lock();
                if state.owner.is_some() {
                    state.wave_link = wave_link;
                    state.topology_link = topology_link;
                    state.factories = Some(factories);
                    state.ready = true;
                    return Ok(());
                }
                // The control handle closed meanwhile, and its close is
                // waiting for this thread to take the factories away.
                (NtStatus::FILE_CLOSED, Some(factories))
            }
            Err(status) => (status, None),
        };
        endpoint.disown();
        endpoint.take_down(&device.lock(), factories);
        Err(status)
    }

    /// The kernel streaming part of [`create_factories`](Self::create_factories),
    /// under one hold of the device mutex.
    fn build_factories(endpoint: &Shared<Self>, device: &Device) -> Result<(Factories, Vec<u16>, Vec<u16>), NtStatus> {
        let range = PinAudioRange::of(&endpoint.format());
        // One hold of the device mutex from the first factory to the
        // interface paths (section 14): Windows cannot open a filter of an
        // endpoint that is half made, and the host's start is not slowed
        // by the audio service working on its earlier endpoints in between.
        let guard = &device.lock();
        let wave = filters::with_wave_spec(endpoint.direction, range, endpoint.reported.is_some(), |spec| {
            FilterFactory::create::<WaveFilter>(
                guard,
                spec,
                endpoint.wave_reference.as_units_with_nul(),
                endpoint.clone(),
            )
        })?;
        let topology = filters::with_topology_spec(endpoint.direction, |spec| {
            FilterFactory::create::<TopologyFilter>(
                guard,
                spec,
                endpoint.topology_reference.as_units_with_nul(),
                endpoint.clone(),
            )
        });
        let topology = match topology {
            Ok(topology) => topology,
            Err(status) => {
                wave.delete(guard);
                return Err(status);
            }
        };
        let mut factories = Factories { wave, topology };
        // "Cached filter data" (A.9): kernel streaming writes each factory's
        // `FilterData` value and medium cache from the factory's own
        // descriptor, the wave factory first, before any interface is
        // switched on. The results are not checked: a failure here does not
        // fail the request.
        let _ = factories.wave.update_cache_data();
        let _ = factories.topology.update_cache_data();
        let links = factories
            .wave
            .symbolic_link()
            .and_then(|wave_link| Ok((wave_link, factories.topology.symbolic_link()?)));
        match links {
            Ok((wave_link, topology_link)) => Ok((factories, wave_link, topology_link)),
            Err(status) => {
                factories.delete(guard);
                Err(status)
            }
        }
    }

    pub fn index(&self) -> u32 {
        self.index
    }

    fn format(&self) -> EndpointFormat {
        let layout = self.section.layout();
        EndpointFormat {
            sample_rate: layout.sample_rate,
            sample_size: layout.sample_size,
            channel_count: self.channel_count,
        }
    }

    /// `STATUS_NOT_FOUND` once the endpoint has been withdrawn: its
    /// property requests fail as if it were not found.
    fn check_not_withdrawn(&self) -> Result<(), NtStatus> {
        if self.state.lock().owner.is_some() {
            Ok(())
        } else {
            Err(NtStatus::NOT_FOUND)
        }
    }

    /// Whether a filter may be opened: not before the endpoint's factories
    /// are both in place, and not once it has been withdrawn ("its filters
    /// cannot be opened again").
    pub fn check_can_open_filter(&self) -> Result<(), NtStatus> {
        let state = self.state.lock();
        if state.ready && state.owner.is_some() {
            Ok(())
        } else {
            Err(NtStatus::NOT_FOUND)
        }
    }

    /// Writes the registry values of every interface instance of both
    /// filters, then switches the interfaces on (section 7, A.10). Runs on
    /// a system worker thread, with no lock of the driver's held, under one
    /// hold of the device mutex.
    ///
    /// On failure the endpoint no longer exists: its factories have been
    /// deleted. `STATUS_FILE_CLOSED` if it lost its owner before or while
    /// it was published.
    pub fn publish(&self, device: &Device) -> Result<(), NtStatus> {
        let taken = {
            let mut state = self.state.lock();
            if state.owner.is_some() && !self.withdrawing.load(Ordering::Acquire) {
                state.factories.take()
            } else {
                None
            }
        };
        let Some(mut factories) = taken else {
            // The control handle closed while the request was queued, and
            // has withdrawn the endpoint or is about to.
            return Err(NtStatus::FILE_CLOSED);
        };

        // One hold of the device mutex for the whole publication (section
        // 14): Windows finds both filters there when it first gets in.
        //
        // The topology filter is switched on first, so that when the wave
        // filter (the one with the streaming pin) arrives, the whole path
        // to the jack can be followed.
        let guard = device.lock();
        let published = self
            .write_all_interface_values(device.physical_device_object())
            .and_then(|()| factories.topology.set_enabled(true))
            .and_then(|()| factories.wave.set_enabled(true));

        let (status, owner) = {
            let mut state = self.state.lock();
            match published {
                Ok(()) if state.owner.is_some() => {
                    state.factories = Some(factories);
                    return Ok(());
                }
                // The control handle closed meanwhile, and its close is
                // waiting for this thread to take the factories away.
                Ok(()) => (NtStatus::FILE_CLOSED, None),
                // "... or with the failure that stopped it, in which case
                // no endpoint exists."
                Err(status) => (status, state.owner.take()),
            }
        };
        drop(owner);
        self.withdrawing.store(true, Ordering::Release);
        self.take_down(&guard, Some(factories));
        Err(status)
    }

    fn write_all_interface_values(&self, pdo: &ntk::device::DeviceObject) -> Result<(), NtStatus> {
        for category in filters::wave_categories(self.direction) {
            self.write_interface_values(pdo, &category, self.wave_reference.as_units())?;
        }
        // Without it the engine keeps to its 10 ms, as it did before there
        // was a minimum: no reason not to have the endpoint.
        let _ = self.write_minimum_engine_period(pdo);
        for category in filters::topology_categories() {
            self.write_interface_values(pdo, &category, self.topology_reference.as_units())?;
        }
        Ok(())
    }

    /// Tells Windows the shortest period its audio engine may use here.
    ///
    /// It is the same interface instance each time the host runs, whatever
    /// the host's period is, so a minimum from an earlier run is replaced or
    /// taken away. Windows reads the property when the interface is switched
    /// on, and only for an endpoint it has not seen with this version of the
    /// driver. For others, see [`refresh`](Self::refresh).
    fn write_minimum_engine_period(&self, pdo: &ntk::device::DeviceObject) -> Result<(), NtStatus> {
        let layout = self.section.layout();
        let value = period::constraints(layout.minimum_engine_period, layout.sample_rate);
        DeviceInterface::register(pdo, &guids::KSCATEGORY_AUDIO, Some(self.wave_reference.as_units()))?
            .set_binary_property(&PACKET_SIZE_CONSTRAINTS, value.as_ref().map(|value| &value[..]))
    }

    /// Tells Windows that what it knows of the wave filter's streaming pin is
    /// out of date. Windows then discovers the endpoint's formats and periods
    /// again, and invalidates the streams that are open on it.
    ///
    /// Otherwise it goes by what it found when it first saw the endpoint,
    /// and keeps that through restarts of the host and of Windows. It only
    /// takes notice of this for an endpoint that is active, which the driver
    /// cannot tell: so it is the host that asks for it.
    ///
    /// `STATUS_NOT_FOUND` if the endpoint is not published, or is withdrawn.
    pub fn refresh(&self, device: &Device) -> Result<(), NtStatus> {
        // The factories are back before the device mutex is released, and a
        // closing control handle takes them under that mutex, so it does not
        // find them gone.
        let guard = device.lock();
        let mut factories = self.state.lock().factories.take().ok_or(NtStatus::NOT_FOUND)?;
        let raised =
            factories
                .wave
                .raise_event(&guard, &guids::KSEVENTSETID_PinCapsChange, ids::KSEVENT_PINCAPS_FORMATCHANGE);
        self.state.lock().factories = Some(factories);
        raised
    }

    fn write_interface_values(
        &self,
        pdo: &ntk::device::DeviceObject,
        category: &Guid,
        reference: &[u16],
    ) -> Result<(), NtStatus> {
        // Kernel streaming registered the interface when the factory was
        // created; registering it again returns the same instance.
        let interface = DeviceInterface::register(pdo, category, Some(reference))?;
        let key = interface.open_parameters_key(KEY_SET_VALUE | KEY_CREATE_SUB_KEY)?;

        // The endpoint property values live in the subkey MSEP\0. Failing to
        // open it only matters if a required value has to go there.
        let mut endpoint_key: Result<RegistryKey, NtStatus> = Err(NtStatus::UNSUCCESSFUL);
        for value in &INTERFACE_VALUES {
            let target = if value.subkey.is_some() {
                if endpoint_key.is_err() {
                    endpoint_key = open_endpoint_key(&key);
                }
                endpoint_key.as_ref().map_err(|status| *status)
            } else {
                Ok(&key)
            };
            let result = target.and_then(|key| self.write_value(key, value));
            if value.required {
                result?;
            }
        }
        Ok(())
    }

    fn write_value(&self, key: &RegistryKey, value: &InterfaceValue) -> Result<(), NtStatus> {
        let name = WideString::<64>::from_ascii(value.name).ok_or(NtStatus::UNSUCCESSFUL)?;
        match value.data {
            ValueData::Name => key.set_string(name.as_units(), self.name.as_units_with_nul()),
            ValueData::Id => key.set_string(name.as_units(), self.id.as_units_with_nul()),
            ValueData::Text(text) => {
                let text = WideString::<64>::from_ascii(text).ok_or(NtStatus::UNSUCCESSFUL)?;
                key.set_string(name.as_units(), text.as_units_with_nul())
            }
            ValueData::Dword(number) => key.set_dword(name.as_units(), number),
        }
    }

    /// Says that the endpoint is about to be withdrawn: from here on nothing
    /// new is begun on it. The endpoint itself goes on working until it is
    /// withdrawn.
    ///
    /// Only memory is touched, so a closing control handle does this for
    /// all its endpoints before it withdraws the first.
    pub fn announce_withdrawal(&self) {
        self.withdrawing.store(true, Ordering::Release);
    }

    /// Marks the endpoint as having no owner (section 11): its filters
    /// cannot be opened any more and its property requests fail.
    fn disown(&self) {
        self.announce_withdrawal();
        let owner = self.state.lock().owner.take();
        self.disowned.store(true, Ordering::Release);
        // The reference is released with the lock released.
        drop(owner);
    }

    /// Withdraws the endpoint (section 11): its interfaces are switched
    /// off, so Windows removes the endpoint; it is marked as having no
    /// owner; and its factories are deleted so that the same identity can
    /// be created again. Streams and filters that are still open keep
    /// working on the section until their clients close them.
    ///
    /// In that order: an endpoint that has lost its owner fails whatever
    /// Windows asks of it, and Windows should find it gone by then, not
    /// present and broken. The caller holds the device mutex, for all of
    /// a closing handle's endpoints together (section 14).
    ///
    /// Returns `true` when that has been done. If another thread has the
    /// factories (it is creating or publishing the endpoint), the endpoint
    /// only loses its owner here and the result is `false`: that thread
    /// switches off and deletes what it has when it finds the endpoint
    /// without an owner, and [`wait_withdrawn`](Self::wait_withdrawn) waits
    /// for it.
    pub fn withdraw(&self, guard: &DeviceGuard<'_>) -> bool {
        self.announce_withdrawal();
        let factories = self.state.lock().factories.take();
        match factories {
            Some(mut factories) => {
                factories.switch_off();
                self.disown();
                factories.delete(guard);
                self.gone.set();
                true
            }
            None => {
                self.disown();
                false
            }
        }
    }

    /// Returns when the endpoint's factories are gone, whoever deletes
    /// them. Waits holding nothing, and only for an endpoint that has lost
    /// its owner: otherwise nobody may ever delete them.
    pub fn wait_withdrawn(&self) {
        self.gone.wait();
    }

    /// Ends the existence in kernel streaming of an endpoint that has no
    /// owner, on the thread that has its factories: switches their
    /// interfaces off and deletes them, then lets go whoever waits for
    /// that. With no factories, only the last.
    fn take_down(&self, guard: &DeviceGuard<'_>, factories: Option<Factories>) {
        if let Some(mut factories) = factories {
            factories.switch_off();
            factories.delete(guard);
        }
        self.gone.set();
    }

    // ---- Streams (section 8) -------------------------------------------

    pub fn open_stream(&self, pin: &Pin) -> Result<(), NtStatus> {
        let channels =
            format::accepted_channels(pin.connection_format(), &self.format()).ok_or(NtStatus::NO_MATCH)?;
        // Whether the stream can be had at all. Looked at twice: before the
        // register table is mapped, to spare a doomed request the mapping,
        // and again when the stream is taken.
        let failure = |state: &EndpointState| {
            if state.owner.is_none() {
                Some(NtStatus::NOT_FOUND)
            } else if state.stream.is_some() {
                Some(NtStatus::RESOURCE_IN_USE)
            } else {
                None
            }
        };
        if let Some(status) = failure(&self.state.lock()) {
            return Err(status);
        }

        let mut stream = Stream {
            pin_key: pin.key(),
            channels,
            register_views: Vec::new(),
            buffers: Vec::new(),
        };
        stream
            .register_views
            .try_reserve(1)
            .map_err(|_| NtStatus::INSUFFICIENT_RESOURCES)?;
        // The register table goes into the opening process, with the lock
        // released: a request on this endpoint does not wait for the
        // mapping.
        stream
            .register_views
            .push(self.section.map_registers_into_current_process()?);

        let mut state = self.state.lock();
        if let Some(status) = failure(&state) {
            // Another open got the stream, or the endpoint was withdrawn,
            // meanwhile. The mapping made for this one is removed again,
            // with the lock released.
            drop(state);
            drop(stream);
            return Err(status);
        }
        let record = self
            .section
            .update_record(self.index, Event::StreamOpened { channels });
        if let Some(reported) = &self.reported {
            reported.counter.store(record.generation >> 1, Ordering::Relaxed);
            reported.packets.store(0, Ordering::Relaxed);
            reported.running.store(false, Ordering::Relaxed);
            reported.start_over(0);
            reported.pin_key.store(stream.pin_key, Ordering::Release);
        }
        state.stream = Some(stream);
        Ok(())
    }

    pub fn close_stream(&self, pin: &Pin) {
        let stream = {
            let mut state = self.state.lock();
            if !state.owns_stream(pin) {
                return;
            }
            self.section.update_record(self.index, Event::StreamClosed);
            if let Some(reported) = &self.reported {
                reported.pin_key.store(0, Ordering::Release);
            }
            state.stream.take()
        };
        // Remove the mappings from every process that had them, and return
        // the cells.
        if let Some(stream) = stream {
            for (cells, view) in stream.buffers {
                drop(view);
                self.section.free_cells(cells);
            }
            drop(stream.register_views);
        }
    }

    pub fn set_stream_state(&self, pin: &Pin, to: u32, from: u32) -> Result<(), NtStatus> {
        let (Some(to), Some(from)) = (StreamState::from_ks(to), StreamState::from_ks(from)) else {
            return Err(NtStatus::INVALID_PARAMETER);
        };
        let state = self.state.lock();
        // Still allowed on a withdrawn endpoint: the stream "can still
        // change state and be closed".
        if state.owns_stream(pin) {
            let event = Event::StateChanged { from, to };
            let record = self.section.update_record(self.index, event);
            if let Some(reported) = &self.reported {
                if event.resets_position() {
                    // The position starts again from zero, as the position
                    // register does.
                    let counter = reported.counter.load(Ordering::Relaxed);
                    let taken = match self.section.published_position(self.index) {
                        Some(published) if published.generation >> 1 == counter => published.frames,
                        // It has not taken anything from this stream yet.
                        Some(_) => 0,
                        // It was stopped in the middle of publishing. The
                        // count is taken on entering the stopped state and
                        // again on leaving it: the one before stands.
                        None => reported.base.load(Ordering::Relaxed),
                    };
                    reported.start_over(taken);
                }
                reported
                    .running
                    .store(record.generation & GENERATION_RUNNING != 0, Ordering::Release);
            }
        }
        Ok(())
    }

    pub fn intersect(&self, pin_id: u32, caller_range: &[u8]) -> Result<DataFormat, NtStatus> {
        if pin_id != pin::WAVE_STREAMING {
            return Err(NtStatus::NO_MATCH);
        }
        // Intersection is a property request like the others: on a
        // withdrawn endpoint it fails as if the endpoint were not found.
        self.check_not_withdrawn()?;
        let mask = self.speaker_mask.load(Ordering::Relaxed);
        let bytes = format::intersect(caller_range, &self.format(), mask)?;
        DataFormat::new(&bytes).ok_or(NtStatus::NO_MATCH)
    }

    // ---- Property requests ---------------------------------------------

    pub fn wave_property(&self, target: Target<'_>, call: &PropertyCall<'_>, data: &mut [u8]) -> IoStatus {
        match target {
            Target::Filter if same_guid(&call.set, &guids::KSPROPSETID_Pin) => self.wave_pin_set(call, data),
            Target::Node if same_guid(&call.set, &guids::KSPROPSETID_Audio) => self.wave_node(call, data),
            Target::Pin(pin) if same_guid(&call.set, &guids::KSPROPSETID_RtAudio) => self.rt_audio(pin, call, data),
            _ => not_found(),
        }
    }

    /// The standard pin property set on the wave filter.
    fn wave_pin_set(&self, call: &PropertyCall<'_>, data: &mut [u8]) -> IoStatus {
        let Some(pin_id) = properties::pin_id(call.request) else {
            return IoStatus::status(NtStatus::INVALID_PARAMETER);
        };
        match call.id {
            ids::KSPROPERTY_PIN_GLOBALCINSTANCES => {
                let state = self.state.lock();
                if state.owner.is_none() {
                    not_found()
                } else if pin_id == pin::WAVE_STREAMING {
                    properties::instance_counts(data, 1, u32::from(state.stream.is_some()))
                } else {
                    properties::instance_counts(data, 0, 0)
                }
            }
            ids::KSPROPERTY_PIN_PROPOSEDATAFORMAT if pin_id == pin::WAVE_STREAMING => {
                // Nothing of the endpoint's changeable state goes into the
                // answer, apart from whether it still has an owner.
                if self.check_not_withdrawn().is_err() {
                    return not_found();
                }
                if call.is_set {
                    match properties::proposed_format_input(data) {
                        Ok(proposed) if format::accepted_channels(proposed, &self.format()).is_some() => {
                            IoStatus::SUCCESS
                        }
                        Ok(_) => IoStatus::status(NtStatus::NO_MATCH),
                        Err(failure) => failure,
                    }
                } else {
                    let mask = self.speaker_mask.load(Ordering::Relaxed);
                    properties::proposed_format(data, &format::default_format(&self.format(), mask))
                }
            }
            ids::KSPROPERTY_PIN_PHYSICALCONNECTION if pin_id == pin::WAVE_BRIDGE => {
                let state = self.state.lock();
                if state.owner.is_none() {
                    not_found()
                } else {
                    properties::physical_connection(data, pin::TOPOLOGY_BRIDGE, &state.topology_link)
                }
            }
            // Not a property of that pin: it fails for what the request
            // says, without a look at the endpoint (section 14).
            _ => not_found(),
        }
    }

    /// The channel configuration of the wave filter's converter node.
    fn wave_node(&self, call: &PropertyCall<'_>, data: &mut [u8]) -> IoStatus {
        if call.id != ids::KSPROPERTY_AUDIO_CHANNEL_CONFIG || properties::node_id(call.request) != Some(pin::WAVE_NODE)
        {
            return not_found();
        }
        if self.check_not_withdrawn().is_err() {
            return not_found();
        }
        if call.is_set {
            match properties::speaker_mask_input(data) {
                Ok(mask) if format::speaker_mask_allowed(mask, self.channel_count) => {
                    self.speaker_mask.store(mask, Ordering::Relaxed);
                    IoStatus::SUCCESS
                }
                Ok(_) => IoStatus::status(NtStatus::NOT_SUPPORTED),
                Err(failure) => failure,
            }
        } else {
            properties::speaker_mask(data, self.speaker_mask.load(Ordering::Relaxed))
        }
    }

    /// The WaveRT property set on the stream.
    fn rt_audio(&self, pin: &Pin, call: &PropertyCall<'_>, data: &mut [u8]) -> IoStatus {
        match call.id {
            ids::KSPROPERTY_RTAUDIO_BUFFER => self.allocate_buffer(pin, call, false, data),
            ids::KSPROPERTY_RTAUDIO_BUFFER_WITH_NOTIFICATION => self.allocate_buffer(pin, call, true, data),
            ids::KSPROPERTY_RTAUDIO_POSITIONREGISTER => self.position_register(pin, data),
            ids::KSPROPERTY_RTAUDIO_HWLATENCY => match self.stream_of(pin) {
                Ok(_) => properties::hw_latency(data),
                Err(failure) => failure,
            },
            ids::KSPROPERTY_RTAUDIO_QUERY_NOTIFICATION_SUPPORT => match self.stream_of(pin) {
                Ok(_) => properties::boolean(data, true),
                Err(failure) => failure,
            },
            ids::KSPROPERTY_RTAUDIO_REGISTER_NOTIFICATION_EVENT => IoStatus::status(self.register_event(pin, call)),
            ids::KSPROPERTY_RTAUDIO_PACKETCOUNT => match self.packet_count(pin) {
                Ok(count) => properties::bytes(data, &presentation::packet_count_reply(count)),
                Err(status) => IoStatus::status(status),
            },
            ids::KSPROPERTY_RTAUDIO_PRESENTATION_POSITION => match self.presentation_position(pin) {
                Ok((frame, time)) => properties::bytes(data, &presentation::presentation_reply(frame, time)),
                Err(status) => IoStatus::status(status),
            },
            ids::KSPROPERTY_RTAUDIO_SETWRITEPACKET => match self.set_write_packet(pin, data) {
                Ok(()) => IoStatus::SUCCESS,
                Err(status) => IoStatus::status(status),
            },
            // Unregistering and the clock register are not implemented. The
            // failure has nothing to do with the state of the endpoint, so
            // it is made without the endpoint's lock.
            _ => IoStatus::status(NtStatus::NOT_IMPLEMENTED),
        }
    }

    // The three requests Windows makes while it writes a stream in packets.
    // They come from the audio engine's real-time thread, so nothing they do
    // takes a lock, allocates or waits.

    /// "Packet count": the packets the host has taken completely.
    fn packet_count(&self, pin: &Pin) -> Result<u32, NtStatus> {
        let reported = self.reported_stream(pin)?;
        let taken = self.taken(reported)?;
        let packets = reported.packets().ok_or(NtStatus::NOT_SUPPORTED)?;
        Ok(packets.completed(taken.frames))
    }

    /// "Presentation position": the frame that is being heard, and the
    /// performance counter's value that goes with it.
    fn presentation_position(&self, pin: &Pin) -> Result<(u64, u64), NtStatus> {
        let reported = self.reported_stream(pin)?;
        let taken = self.taken(reported)?;
        Ok((reported.frame_heard(taken.frames), taken.time))
    }

    /// "Set write packet": Windows has written the packet that `value` names.
    /// Fails if that was too late, or too early.
    fn set_write_packet(&self, pin: &Pin, value: &[u8]) -> Result<(), NtStatus> {
        let reported = self.reported_stream(pin)?;
        let packets = reported.packets().ok_or(NtStatus::NOT_SUPPORTED)?;
        let number = presentation::written_packet(value).ok_or(NtStatus::INVALID_PARAMETER)?;
        // Before the host's position, which it may not be possible to read:
        // Windows has produced a packet of audio whatever the answer is.
        reported.count_write(number);
        let taken = self.taken(reported)?;
        let written = packets.check_write(number, taken.frames, reported.running.load(Ordering::Acquire));
        if written.is_err() {
            let late = reported.late.fetch_add(1, Ordering::Relaxed).wrapping_add(1);
            self.section.write_late_packets(self.index, late);
        }
        written
    }

    /// The stream `pin` has, on an endpoint that reports a delay.
    /// `STATUS_NOT_IMPLEMENTED` on any other endpoint, `STATUS_NOT_FOUND` if
    /// the endpoint has been withdrawn or `pin` does not have its stream.
    fn reported_stream(&self, pin: &Pin) -> Result<&Reported, NtStatus> {
        let reported = self.reported.as_ref().ok_or(NtStatus::NOT_IMPLEMENTED)?;
        if self.disowned.load(Ordering::Acquire) || reported.pin_key.load(Ordering::Acquire) != pin.key() {
            return Err(NtStatus::NOT_FOUND);
        }
        Ok(reported)
    }

    /// How far the host has got with that stream. `STATUS_DEVICE_NOT_READY`
    /// if it was stopped in the middle of publishing that: there is no audio
    /// either.
    fn taken(&self, reported: &Reported) -> Result<Taken, NtStatus> {
        self.section
            .published_position(self.index)
            .map(|published| reported.taken(published))
            .ok_or(NtStatus::DEVICE_NOT_READY)
    }

    /// What a WaveRT request has to know of the stream it was made on: the
    /// queue of the control handle that owns the endpoint, and the stream's
    /// channel count. `STATUS_NOT_FOUND` if the endpoint has been withdrawn
    /// or `pin` does not have its stream.
    fn stream_of(&self, pin: &Pin) -> Result<(Shared<NotifyQueue>, u32), IoStatus> {
        let state = self.state.lock();
        let owner = state.owner.clone().ok_or_else(not_found)?;
        let stream = state
            .stream
            .as_ref()
            .filter(|stream| stream.pin_key == pin.key())
            .ok_or_else(not_found)?;
        Ok((owner, stream.channels))
    }

    /// Allocates a buffer for the stream (section 8, "Allocating the
    /// buffer").
    ///
    /// A stream is meant to have one buffer. If a client asks again, the
    /// new buffer becomes the one described by the register record, and the
    /// earlier ones stay mapped and reserved until the stream closes, when
    /// all of them are released (the specification's section 13 notes that
    /// the earlier allocation used to be forgotten and never released).
    fn allocate_buffer(&self, pin: &Pin, call: &PropertyCall<'_>, with_notification: bool, data: &mut [u8]) -> IoStatus {
        // What the request itself fails for comes first, without a
        // look at the endpoint.
        let Some(request) = BufferRequest::parse(call.request, with_notification) else {
            return IoStatus::status(NtStatus::INVALID_PARAMETER);
        };
        if request.base_address != 0 {
            // The client may not ask for a particular address.
            return IoStatus::status(NtStatus::NOT_IMPLEMENTED);
        }
        let channels = match self.stream_of(pin) {
            Ok((_, channels)) => channels,
            Err(failure) => return failure,
        };
        // The buffer of an endpoint that reports a delay is divided into as
        // many equal packets as the client wants notifications.
        let packets = match request.notification_count {
            count @ 1..=2 if self.reported.is_some() => count,
            _ => 0,
        };
        let geometry = match stream_buffer_geometry(self.section.layout(), channels, request.requested_size, packets) {
            Ok(geometry) => geometry,
            Err(status) => return IoStatus::status(status),
        };

        // The cells are taken and mapped with the endpoint's lock released.
        let (cells, view) = match self.section.allocate_buffer(geometry.cells) {
            Ok(allocation) => allocation,
            Err(status) => return IoStatus::status(status),
        };
        let reply = properties::rt_buffer(data, view.address(), geometry.size);
        let mut allocation = Some((cells, view));
        let mut failure = None;
        if reply.status.is_success() {
            // The buffer becomes the stream's, if the stream is still
            // there. (It is: a stream is not closed while one of its own
            // requests is in progress.)
            let mut state = self.state.lock();
            match state.stream.as_mut().filter(|stream| stream.pin_key == pin.key()) {
                Some(stream) => {
                    if stream.buffers.try_reserve(1).is_ok() {
                        self.section.update_record(
                            self.index,
                            Event::BufferAllocated {
                                offset: cells.first * CELL_SIZE,
                                size: geometry.size,
                                notification_count: request.notification_count,
                            },
                        );
                        if let Some(buffer) = allocation.take() {
                            stream.buffers.push(buffer);
                        }
                        if let Some(reported) = &self.reported {
                            let frame = (self.section.layout().sample_size * channels).max(1);
                            let packets = Packets::of(geometry.size / frame, request.notification_count);
                            // The audio engine opens the pin of a shared-mode
                            // stream and writes it. An exclusive-mode client
                            // writes its own, on a pin that another process
                            // opened for it. The first view of the register
                            // table is the opening process's. (When the first
                            // packets are written does not tell the two apart:
                            // the audio engine's first can also come just
                            // before the stream runs.)
                            let exclusive = !stream
                                .register_views
                                .first()
                                .is_some_and(UserView::is_in_current_process);
                            reported.set_buffer(packets, exclusive);
                        }
                    } else {
                        failure = Some(NtStatus::INSUFFICIENT_RESOURCES);
                    }
                }
                None => failure = Some(NtStatus::NOT_FOUND),
            }
        }
        // Nothing was handed out: the mapping and the cells are taken back
        // before the failure is reported, with the lock released.
        if let Some((cells, view)) = allocation {
            drop(view);
            self.section.free_cells(cells);
        }
        match failure {
            Some(status) => IoStatus::status(status),
            None => reply,
        }
    }

    /// The address of this endpoint's position register in the calling
    /// process, mapping the register table there if it is not yet.
    fn position_register(&self, pin: &Pin, data: &mut [u8]) -> IoStatus {
        // A view mapped by this request, until the stream has taken it.
        let mut mapped: Option<UserView> = None;
        let found = loop {
            {
                let mut state = self.state.lock();
                if state.owner.is_none() {
                    break Err(not_found());
                }
                let Some(stream) = state.stream.as_mut().filter(|stream| stream.pin_key == pin.key()) else {
                    break Err(not_found());
                };
                let existing = stream
                    .register_views
                    .iter()
                    .find(|view| view.is_in_current_process());
                if let Some(view) = existing {
                    break Ok((self.section.position_register_address(view, self.index), stream.channels));
                }
                if let Some(view) = mapped.take() {
                    if stream.register_views.try_reserve(1).is_err() {
                        mapped = Some(view);
                        break Err(IoStatus::status(NtStatus::INSUFFICIENT_RESOURCES));
                    }
                    let address = self.section.position_register_address(&view, self.index);
                    stream.register_views.push(view);
                    break Ok((address, stream.channels));
                }
            }
            // The table is not mapped in this process: map it with the lock
            // released, then look again.
            match self.section.map_registers_into_current_process() {
                Ok(view) => mapped = Some(view),
                Err(status) => break Err(IoStatus::status(status)),
            }
        };
        // A view that was not needed after all (another request of the
        // same process mapped the table meanwhile, or the stream went) is
        // removed here, with the lock released.
        drop(mapped);
        match found {
            Ok((address, channels)) => {
                properties::hw_register(data, address, position_accuracy(self.section.layout(), channels))
            }
            Err(failure) => failure,
        }
    }

    /// Queues a client's notification event for the host (section 9).
    fn register_event(&self, pin: &Pin, call: &PropertyCall<'_>) -> NtStatus {
        let Some(handle) = properties::notification_event_handle(call.request) else {
            return NtStatus::INVALID_PARAMETER;
        };
        let owner = match self.stream_of(pin) {
            Ok((owner, _)) => owner,
            Err(failure) => return failure.status,
        };
        // Resolved now, as a handle of the requesting process with that
        // process's own rights, whatever the request says about its origin
        // (A.8). The driver keeps the event itself, not the handle value.
        let event = match EventObject::from_user_handle(handle) {
            Ok(event) => event,
            Err(status) => return status,
        };
        let notification = Notification {
            event,
            generation: self.section.generation(self.index),
            index: self.index,
        };
        // The queue's lock is a spin lock the host's real-time thread
        // takes: nothing is allocated or freed under it (section 14). If
        // the queue needs room, it says so, the room is allocated here with
        // the lock released, and the event is offered again.
        let mut offered = owner.with_state(|queue| queue.push(notification, None));
        if let Pushed::NeedsChunk(notification) = offered {
            offered = match NotificationQueue::new_chunk() {
                Ok(chunk) => owner.with_state(|queue| queue.push(notification, Some(chunk))),
                Err(status) => Pushed::Failed {
                    status,
                    notification,
                    unused: None,
                },
            };
        }
        match offered {
            Pushed::Queued { unused } => {
                drop(unused);
                // Wake the host if it is waiting: its oldest wait completes
                // empty, and it asks again to collect the event.
                if let Some(wait) = owner.pop() {
                    wait.complete(IoStatus::SUCCESS);
                }
                NtStatus::SUCCESS
            }
            Pushed::Failed {
                status,
                notification,
                unused,
            } => {
                // The event and the room are released here, outside the
                // queue's lock.
                drop(notification);
                drop(unused);
                status
            }
            // Cannot happen: the event was offered with room.
            Pushed::NeedsChunk(notification) => {
                drop(notification);
                NtStatus::INSUFFICIENT_RESOURCES
            }
        }
    }

    /// The standard pin property set on the topology filter.
    pub fn topology_property(&self, call: &PropertyCall<'_>, data: &mut [u8]) -> IoStatus {
        if !same_guid(&call.set, &guids::KSPROPSETID_Pin) {
            return not_found();
        }
        let Some(pin_id) = properties::pin_id(call.request) else {
            return IoStatus::status(NtStatus::INVALID_PARAMETER);
        };
        match call.id {
            ids::KSPROPERTY_PIN_NAME if pin_id == pin::TOPOLOGY_JACK => {
                if self.check_not_withdrawn().is_err() {
                    return not_found();
                }
                properties::pin_name(data, self.name.as_units())
            }
            ids::KSPROPERTY_PIN_PHYSICALCONNECTION if pin_id == pin::TOPOLOGY_BRIDGE => {
                let state = self.state.lock();
                if state.owner.is_none() {
                    not_found()
                } else {
                    properties::physical_connection(data, pin::WAVE_BRIDGE, &state.wave_link)
                }
            }
            // Not a property of that pin: it fails without a look at the
            // endpoint.
            _ => not_found(),
        }
    }
}

/// Opens (creating as needed) the `MSEP\0` subkey of an interface's
/// parameters key.
fn open_endpoint_key(parameters: &RegistryKey) -> Result<RegistryKey, NtStatus> {
    let access = KEY_SET_VALUE | KEY_CREATE_SUB_KEY;
    let first = WideString::<16>::from_ascii(MSEP_SUBKEY_PATH[0]).ok_or(NtStatus::UNSUCCESSFUL)?;
    let second = WideString::<16>::from_ascii(MSEP_SUBKEY_PATH[1]).ok_or(NtStatus::UNSUCCESSFUL)?;
    parameters
        .create_subkey(first.as_units(), access)?
        .create_subkey(second.as_units(), access)
}
