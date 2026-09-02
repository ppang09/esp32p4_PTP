#![no_std]

use core::marker::PhantomData;
use core::ptr;
use core::sync::atomic::{AtomicPtr, AtomicU32, AtomicU8, AtomicUsize, Ordering};

const SLOT_COUNT: usize = 64;

const STATE_EMPTY: u8 = 0;
const STATE_CLAIMED: u8 = 1;
const STATE_RECEIVING: u8 = 2;
const STATE_VALIDATED: u8 = 3;
const STATE_TRANSFER_JOB: u8 = 4;
const STATE_ACKED: u8 = 5;
const STATE_DISCARDED: u8 = 6;
const STATE_RELEASING: u8 = 7;

const OK: i32 = 0;
const INVALID_ARGUMENT: i32 = 1;
const INVALID_STATE: i32 = 2;
const NO_SLOT: i32 = 3;

const COMPLETION_ACK: u32 = 1;
const COMPLETION_SKIP: u32 = 2;

struct Slot {
    state: AtomicU8,
    generation: AtomicU32,
    data: AtomicPtr<u8>,
    capacity: AtomicUsize,
    length: AtomicUsize,
}

impl Slot {
    const fn new() -> Self {
        Self {
            state: AtomicU8::new(STATE_EMPTY),
            generation: AtomicU32::new(0),
            data: AtomicPtr::new(ptr::null_mut()),
            capacity: AtomicUsize::new(0),
            length: AtomicUsize::new(0),
        }
    }
}

static SLOTS: [Slot; SLOT_COUNT] = [const { Slot::new() }; SLOT_COUNT];

trait State {
    const VALUE: u8;
}

/// USB is still filling the PSRAM allocation. Mutable access exists only here.
struct ReceivingImage;
/// Size and content checks have completed; only immutable views are available.
struct ValidatedImage;
/// The queue/sender owns the image, including across every retry.
struct TransferJob;
/// The PC returned ACK_OK or SKIP. This is the only normal release state.
struct Acked;
/// An explicit cancellation/failure path. This is the other final state.
struct Discarded;

impl State for ReceivingImage {
    const VALUE: u8 = STATE_RECEIVING;
}
impl State for ValidatedImage {
    const VALUE: u8 = STATE_VALIDATED;
}
impl State for TransferJob {
    const VALUE: u8 = STATE_TRANSFER_JOB;
}
impl State for Acked {
    const VALUE: u8 = STATE_ACKED;
}
impl State for Discarded {
    const VALUE: u8 = STATE_DISCARDED;
}

struct Image<S: State> {
    slot: &'static Slot,
    index: usize,
    generation: u32,
    _state: PhantomData<S>,
}

impl<S: State> Image<S> {
    fn from_handle(handle: u64) -> Result<Self, i32> {
        let (index, generation) = decode_handle(handle).ok_or(INVALID_ARGUMENT)?;
        let slot = &SLOTS[index];
        if slot.generation.load(Ordering::Acquire) != generation
            || slot.state.load(Ordering::Acquire) != S::VALUE
        {
            return Err(INVALID_STATE);
        }
        Ok(Self {
            slot,
            index,
            generation,
            _state: PhantomData,
        })
    }

    fn handle(&self) -> u64 {
        encode_handle(self.index, self.generation)
    }

    fn transition<T: State>(self) -> Result<Image<T>, i32> {
        self.slot
            .state
            .compare_exchange(S::VALUE, T::VALUE, Ordering::AcqRel, Ordering::Acquire)
            .map_err(|_| INVALID_STATE)?;
        Ok(Image {
            slot: self.slot,
            index: self.index,
            generation: self.generation,
            _state: PhantomData,
        })
    }
}

impl Image<ReceivingImage> {
    fn mutable_view(&mut self) -> Result<(*mut u8, usize), i32> {
        let data = self.slot.data.load(Ordering::Acquire);
        let capacity = self.slot.capacity.load(Ordering::Acquire);
        if data.is_null() || capacity == 0 {
            return Err(INVALID_STATE);
        }
        Ok((data, capacity))
    }

    fn validate(self, length: usize) -> Result<Image<ValidatedImage>, i32> {
        let capacity = self.slot.capacity.load(Ordering::Acquire);
        if length == 0 || length > capacity {
            return Err(INVALID_ARGUMENT);
        }
        self.slot.length.store(length, Ordering::Release);
        self.transition()
    }
}

impl Image<ValidatedImage> {
    fn immutable_view(&self) -> Result<(*const u8, usize), i32> {
        immutable_view(self.slot)
    }

    fn into_transfer_job(self) -> Result<Image<TransferJob>, i32> {
        self.transition()
    }
}

impl Image<TransferJob> {
    fn immutable_view(&self) -> Result<(*const u8, usize), i32> {
        immutable_view(self.slot)
    }

    fn rollback_submit(self) -> Result<Image<ValidatedImage>, i32> {
        self.transition()
    }

    fn acknowledge(self) -> Result<Image<Acked>, i32> {
        self.transition()
    }
}

impl Image<Acked> {
    fn release(self) -> Result<(), i32> {
        self.slot
            .state
            .compare_exchange(
                STATE_ACKED,
                STATE_RELEASING,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .map_err(|_| INVALID_STATE)?;
        release_slot(self.slot)
    }
}

impl Image<Discarded> {
    fn release(self) -> Result<(), i32> {
        self.slot
            .state
            .compare_exchange(
                STATE_DISCARDED,
                STATE_RELEASING,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .map_err(|_| INVALID_STATE)?;
        release_slot(self.slot)
    }
}

fn immutable_view(slot: &Slot) -> Result<(*const u8, usize), i32> {
    let data = slot.data.load(Ordering::Acquire);
    let length = slot.length.load(Ordering::Acquire);
    if data.is_null() || length == 0 {
        return Err(INVALID_STATE);
    }
    Ok((data.cast_const(), length))
}

fn encode_handle(index: usize, generation: u32) -> u64 {
    ((generation as u64) << 32) | ((index as u64) + 1)
}

fn decode_handle(handle: u64) -> Option<(usize, u32)> {
    let low = handle as u32;
    let generation = (handle >> 32) as u32;
    if low == 0 || generation == 0 {
        return None;
    }
    let index = (low - 1) as usize;
    (index < SLOT_COUNT).then_some((index, generation))
}

fn register(data: *mut u8, capacity: usize) -> Result<Image<ReceivingImage>, i32> {
    if data.is_null() || capacity == 0 {
        return Err(INVALID_ARGUMENT);
    }
    for (index, slot) in SLOTS.iter().enumerate() {
        if slot
            .state
            .compare_exchange(
                STATE_EMPTY,
                STATE_CLAIMED,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .is_err()
        {
            continue;
        }

        let mut generation = slot.generation.load(Ordering::Relaxed).wrapping_add(1);
        if generation == 0 {
            generation = 1;
        }
        slot.generation.store(generation, Ordering::Relaxed);
        slot.data.store(data, Ordering::Relaxed);
        slot.capacity.store(capacity, Ordering::Relaxed);
        slot.length.store(0, Ordering::Relaxed);
        slot.state.store(STATE_RECEIVING, Ordering::Release);
        return Ok(Image {
            slot,
            index,
            generation,
            _state: PhantomData,
        });
    }
    Err(NO_SLOT)
}

fn release_slot(slot: &'static Slot) -> Result<(), i32> {
    let data = slot.data.swap(ptr::null_mut(), Ordering::AcqRel);
    let capacity = slot.capacity.swap(0, Ordering::AcqRel);
    slot.length.store(0, Ordering::Release);
    if data.is_null() || capacity == 0 {
        // Keep the slot quarantined: publishing EMPTY could allow reuse of a
        // corrupted record while its allocation status is unknown.
        return Err(INVALID_STATE);
    }

    // SAFETY: the pointer was registered by the C PSRAM allocator and this
    // RELEASING transition is the single path that takes it out of the slot.
    unsafe { transfer_cache_release_owned(data, capacity) };
    slot.state.store(STATE_EMPTY, Ordering::Release);
    Ok(())
}

fn discard(handle: u64) -> Result<(), i32> {
    let (index, generation) = decode_handle(handle).ok_or(INVALID_ARGUMENT)?;
    let slot = &SLOTS[index];
    if slot.generation.load(Ordering::Acquire) != generation {
        return Err(INVALID_STATE);
    }

    loop {
        let state = slot.state.load(Ordering::Acquire);
        if !matches!(
            state,
            STATE_RECEIVING | STATE_VALIDATED | STATE_TRANSFER_JOB | STATE_ACKED
        ) {
            return Err(INVALID_STATE);
        }
        if slot
            .state
            .compare_exchange(state, STATE_DISCARDED, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
        {
            return Image::<Discarded> {
                slot,
                index,
                generation,
                _state: PhantomData,
            }
            .release();
        }
    }
}

extern "C" {
    fn transfer_cache_release_owned(data: *mut u8, size: usize);
}

/// # Safety
/// `handle` must be writable. `data` must name a live allocation registered in
/// the C cache registry for at least `capacity` bytes.
#[no_mangle]
pub unsafe extern "C" fn image_ownership_receiving_register(
    data: *mut u8,
    capacity: usize,
    handle: *mut u64,
) -> i32 {
    if handle.is_null() {
        return INVALID_ARGUMENT;
    }
    match register(data, capacity) {
        Ok(image) => {
            // SAFETY: checked non-null above; the C ABI grants one writable u64.
            unsafe { handle.write(image.handle()) };
            OK
        }
        Err(error) => error,
    }
}

/// # Safety
/// Output pointers must each be writable for one value.
#[no_mangle]
pub unsafe extern "C" fn image_ownership_receiving_view(
    handle: u64,
    data: *mut *mut u8,
    capacity: *mut usize,
) -> i32 {
    if data.is_null() || capacity.is_null() {
        return INVALID_ARGUMENT;
    }
    let mut image = match Image::<ReceivingImage>::from_handle(handle) {
        Ok(image) => image,
        Err(error) => return error,
    };
    match image.mutable_view() {
        Ok((pointer, size)) => {
            // SAFETY: both outputs were checked and are owned by the caller.
            unsafe {
                data.write(pointer);
                capacity.write(size);
            }
            OK
        }
        Err(error) => error,
    }
}

#[no_mangle]
pub extern "C" fn image_ownership_validate(
    handle: u64,
    length: usize,
    size_valid: u8,
    content_valid: u8,
) -> i32 {
    if size_valid != 1 || content_valid != 1 {
        return INVALID_ARGUMENT;
    }
    match Image::<ReceivingImage>::from_handle(handle).and_then(|image| image.validate(length)) {
        Ok(_) => OK,
        Err(error) => error,
    }
}

/// # Safety
/// Output pointers must each be writable for one value.
#[no_mangle]
pub unsafe extern "C" fn image_ownership_validated_view(
    handle: u64,
    data: *mut *const u8,
    length: *mut usize,
) -> i32 {
    if data.is_null() || length.is_null() {
        return INVALID_ARGUMENT;
    }
    let image = match Image::<ValidatedImage>::from_handle(handle) {
        Ok(image) => image,
        Err(error) => return error,
    };
    match image.immutable_view() {
        Ok((pointer, size)) => {
            // SAFETY: both outputs were checked and are owned by the caller.
            unsafe {
                data.write(pointer);
                length.write(size);
            }
            OK
        }
        Err(error) => error,
    }
}

#[no_mangle]
pub extern "C" fn image_ownership_queue_submit(handle: u64) -> i32 {
    match Image::<ValidatedImage>::from_handle(handle).and_then(Image::into_transfer_job) {
        Ok(_) => OK,
        Err(error) => error,
    }
}

#[no_mangle]
pub extern "C" fn image_ownership_queue_rollback(handle: u64) -> i32 {
    match Image::<TransferJob>::from_handle(handle).and_then(Image::rollback_submit) {
        Ok(_) => OK,
        Err(error) => error,
    }
}

/// # Safety
/// Output pointers must each be writable for one value. The returned pointer
/// is immutable and remains valid only while this TransferJob handle is live.
#[no_mangle]
pub unsafe extern "C" fn image_ownership_transfer_view(
    handle: u64,
    data: *mut *const u8,
    length: *mut usize,
) -> i32 {
    if data.is_null() || length.is_null() {
        return INVALID_ARGUMENT;
    }
    let image = match Image::<TransferJob>::from_handle(handle) {
        Ok(image) => image,
        Err(error) => return error,
    };
    match image.immutable_view() {
        Ok((pointer, size)) => {
            // SAFETY: both outputs were checked and are owned by the caller.
            unsafe {
                data.write(pointer);
                length.write(size);
            }
            OK
        }
        Err(error) => error,
    }
}

#[no_mangle]
pub extern "C" fn image_ownership_ack_release(handle: u64, outcome: u32) -> i32 {
    if outcome != COMPLETION_ACK && outcome != COMPLETION_SKIP {
        return INVALID_ARGUMENT;
    }
    match Image::<TransferJob>::from_handle(handle)
        .and_then(Image::acknowledge)
        .and_then(Image::<Acked>::release)
    {
        Ok(()) => OK,
        Err(error) => error,
    }
}

#[no_mangle]
pub extern "C" fn image_ownership_discard(handle: u64) -> i32 {
    discard(handle).map_or_else(|error| error, |_| OK)
}

#[cfg(not(test))]
#[panic_handler]
fn panic(_info: &core::panic::PanicInfo<'_>) -> ! {
    loop {
        core::hint::spin_loop();
    }
}
