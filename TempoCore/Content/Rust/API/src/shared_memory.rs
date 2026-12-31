// Copyright Tempo Simulation, LLC. All Rights Reserved

//! The client half of the shared-memory transport for streams with large `bytes` fields.
//!
//! A generated stream wrapper whose response type has a top-level `bytes` field asks the server for
//! shared memory. A server on this machine that can offer it names the stream's first segment in the
//! call's initial metadata. Once this client has mapped that segment, the server moves each large
//! `bytes` field into a ring in shared memory and sends a fixed-size reference in its place. The
//! stream's decoder puts the payload back before the caller sees the message, so a caller gets the
//! same messages either way. The layout is documented in TempoCore's `TempoSharedMemory.h`.
//!
//! `TEMPO_SHARED_MEMORY=0` turns it off. If the announced segment cannot be mapped (a client in a
//! container without the sim's `/dev/shm`, say), the server goes on sending every payload inline,
//! and no later stream from that server asks again in this process.

use std::collections::HashSet;
use std::marker::PhantomData;
use std::sync::atomic::Ordering;
use std::sync::{Arc, Mutex};

use tonic::codec::{Codec, DecodeBuf, Decoder, ProstCodec};
use tonic::Status;

/// A message whose top-level `bytes` fields may arrive through shared memory. The generated wrappers
/// implement it for the response type of every stream that asks for shared memory.
pub trait SharedMemoryMessage {
    /// Every top-level singular `bytes` field that is not part of a `oneof`.
    fn shared_memory_fields(&mut self) -> Vec<&mut Vec<u8>>;
}

/// The servers, by gRPC target, whose shared memory this process could not map.
static UNAVAILABLE: Mutex<Option<HashSet<String>>> = Mutex::new(None);

const REF_SIZE: usize = 80;
const REF_MAGIC: &[u8; 8] = b"TEMPOREF";
const SEGMENT_MAGIC: &[u8; 8] = b"TEMPOSHM";
const VERSION: u32 = 1;
const HEADER_SIZE: usize = 128;
const SLOT_ENTRY_SIZE: usize = 16;
const ATTACHED_OFFSET: usize = 24;
// Where a segment's header names the larger one that is to replace it.
const NEXT_STATE_OFFSET: usize = 40;
const NEXT_SIZE_OFFSET: usize = 48;
const NEXT_NAME_OFFSET: usize = 56;
const NEXT_ANNOUNCED: u32 = 1;
const NEXT_REFUSED: u32 = 2;
const MAX_NAME_LENGTH: usize = 32;

/// Whether new streams from the server at this gRPC target ask for shared memory.
pub fn enabled(server: &str) -> bool {
    cfg!(any(unix, windows))
        && std::env::var("TEMPO_SHARED_MEMORY").map(|v| v != "0").unwrap_or(true)
        && !UNAVAILABLE.lock().unwrap().as_ref().is_some_and(|servers| servers.contains(server))
}

/// A request to the server at this gRPC target, with the metadata that asks for shared memory if it may.
pub fn request<T>(message: T, server: &str) -> tonic::Request<T> {
    let mut request = tonic::Request::new(message);
    if enabled(server) {
        request
            .metadata_mut()
            .insert("tempo-shm", tonic::metadata::MetadataValue::from_static("1"));
    }
    request
}

fn u32_at(bytes: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes(bytes[offset..offset + 4].try_into().unwrap())
}

fn u64_at(bytes: &[u8], offset: usize) -> u64 {
    u64::from_le_bytes(bytes[offset..offset + 8].try_into().unwrap())
}

fn name_at(bytes: &[u8], offset: usize) -> String {
    let name = &bytes[offset..offset + MAX_NAME_LENGTH];
    let end = name.iter().position(|&b| b == 0).unwrap_or(name.len());
    String::from_utf8_lossy(&name[..end]).into_owned()
}

#[cfg(any(unix, windows))]
mod segment {
    use super::*;
    use std::sync::atomic::AtomicU32;

    /// A client's mapping of one segment.
    pub struct Segment {
        base: *mut u8,
        size: usize,
    }

    // The mapping is only touched through &mut Reader, under its mutex.
    unsafe impl Send for Segment {}

    #[cfg(unix)]
    fn map(name: &str, size: usize) -> Result<*mut u8, String> {
        let c_name = std::ffi::CString::new(name).map_err(|e| e.to_string())?;
        // SAFETY: plain libc calls on a valid C string.
        unsafe {
            let fd = libc::shm_open(c_name.as_ptr(), libc::O_RDWR, 0);
            if fd < 0 {
                return Err(format!("could not open {name}: {}", std::io::Error::last_os_error()));
            }
            let mapped = libc::mmap(std::ptr::null_mut(), size, libc::PROT_READ | libc::PROT_WRITE, libc::MAP_SHARED, fd, 0);
            libc::close(fd);
            if mapped == libc::MAP_FAILED {
                return Err(format!("could not map {name}: {}", std::io::Error::last_os_error()));
            }
            Ok(mapped as *mut u8)
        }
    }

    #[cfg(unix)]
    fn unmap(base: *mut u8, size: usize) {
        // SAFETY: a mapping made by map.
        unsafe {
            libc::munmap(base as *mut libc::c_void, size);
        }
    }

    #[cfg(windows)]
    mod kernel32 {
        use std::ffi::c_void;
        pub const FILE_MAP_ALL_ACCESS: u32 = 0x000F_001F;
        #[link(name = "kernel32")]
        extern "system" {
            pub fn OpenFileMappingA(desired_access: u32, inherit_handle: i32, name: *const i8) -> *mut c_void;
            pub fn MapViewOfFile(mapping: *mut c_void, desired_access: u32, offset_high: u32, offset_low: u32, bytes: usize) -> *mut c_void;
            pub fn UnmapViewOfFile(base: *const c_void) -> i32;
            pub fn CloseHandle(handle: *mut c_void) -> i32;
        }
    }

    #[cfg(windows)]
    fn map(name: &str, size: usize) -> Result<*mut u8, String> {
        let c_name = std::ffi::CString::new(name).map_err(|e| e.to_string())?;
        // SAFETY: Win32 calls on a valid C string. The handle is closed once the view is mapped, so the
        // name goes with the server's handle; the view keeps the memory.
        unsafe {
            let mapping = kernel32::OpenFileMappingA(kernel32::FILE_MAP_ALL_ACCESS, 0, c_name.as_ptr() as *const i8);
            if mapping.is_null() {
                return Err(format!("could not open {name}: {}", std::io::Error::last_os_error()));
            }
            let view = kernel32::MapViewOfFile(mapping, kernel32::FILE_MAP_ALL_ACCESS, 0, 0, size);
            let error = std::io::Error::last_os_error();
            kernel32::CloseHandle(mapping);
            if view.is_null() {
                return Err(format!("could not map {name}: {error}"));
            }
            Ok(view as *mut u8)
        }
    }

    #[cfg(windows)]
    fn unmap(base: *mut u8, _size: usize) {
        // SAFETY: a view made by map.
        unsafe {
            kernel32::UnmapViewOfFile(base as *const std::ffi::c_void);
        }
    }

    impl Segment {
        /// Maps a segment. The server uses it once `mark_attached` has told it so.
        pub fn open(name: &str, size: usize) -> Result<Segment, String> {
            if size < HEADER_SIZE {
                return Err(format!("{name} is announced as {size} bytes, too small for its header"));
            }
            let segment = Segment { base: map(name, size)?, size };
            let header = segment.bytes(0, HEADER_SIZE);
            if &header[0..8] != SEGMENT_MAGIC || u32_at(header, 8) != VERSION {
                return Err(format!("{name} has a layout this client does not know"));
            }
            Ok(segment)
        }

        pub fn mark_attached(&self) {
            self.atomic(ATTACHED_OFFSET).store(1, Ordering::Release);
        }

        pub fn bytes(&self, offset: usize, length: usize) -> &[u8] {
            assert!(offset.checked_add(length).is_some_and(|end| end <= self.size), "reference out of bounds");
            // SAFETY: in bounds of a live mapping.
            unsafe { std::slice::from_raw_parts(self.base.add(offset), length) }
        }

        pub fn atomic(&self, offset: usize) -> &AtomicU32 {
            assert!(offset + 4 <= self.size && offset % 4 == 0);
            // SAFETY: an aligned u32 in a live, shared mapping, which only atomics touch.
            unsafe { AtomicU32::from_ptr(self.base.add(offset) as *mut u32) }
        }
    }

    impl Drop for Segment {
        fn drop(&mut self) {
            unmap(self.base, self.size);
        }
    }
}

/// Puts one stream's shared-memory payloads back into its messages.
pub struct Reader {
    server: String,
    /// Oldest first. More than one only while messages sent before a move to a larger segment may still be
    /// on their way.
    #[cfg(any(unix, windows))]
    segments: Vec<(String, segment::Segment)>,
}

impl Reader {
    /// A reader of a stream from the server at this gRPC target.
    pub fn new(server: String) -> Self {
        Self {
            server,
            #[cfg(any(unix, windows))]
            segments: Vec::new(),
        }
    }

    /// Maps the segment the server announced in the call's initial metadata, if it announced one.
    /// Returns whether this client can now receive payloads through shared memory.
    pub fn attach(&mut self, metadata: &tonic::metadata::MetadataMap) -> bool {
        let Some(name) = metadata.get("tempo-shm-segment").and_then(|v| v.to_str().ok()) else {
            return false;
        };
        let size = metadata
            .get("tempo-shm-size")
            .and_then(|v| v.to_str().ok())
            .and_then(|v| v.parse::<usize>().ok())
            .unwrap_or(0);
        match self.attach_segment(name, size) {
            Ok(()) => true,
            Err(e) => {
                UNAVAILABLE.lock().unwrap().get_or_insert_with(HashSet::new).insert(self.server.clone());
                eprintln!("Tempo shared memory is unavailable ({e}); payloads arrive inline.");
                false
            }
        }
    }

    /// Maps a segment and tells the server so.
    #[cfg(any(unix, windows))]
    fn attach_segment(&mut self, name: &str, size: usize) -> Result<(), String> {
        let segment = segment::Segment::open(name, size)?;
        segment.mark_attached();
        self.segments.push((name.to_string(), segment));
        Ok(())
    }

    #[cfg(not(any(unix, windows)))]
    fn attach_segment(&mut self, _name: &str, _size: usize) -> Result<(), String> {
        Err("no shared memory on this platform".to_string())
    }

    /// Maps the larger segment the newest one names, if it names one. The server uses it only once it is
    /// marked attached, and goes on sending what doesn't fit the current segment inline if it can't be mapped.
    #[cfg(any(unix, windows))]
    fn attach_next(&mut self) {
        let Some((_, newest)) = self.segments.last() else {
            return;
        };
        if newest.atomic(NEXT_STATE_OFFSET).load(Ordering::Acquire) != NEXT_ANNOUNCED {
            return;
        }
        let size = u64_at(newest.bytes(NEXT_SIZE_OFFSET, 8), 0) as usize;
        let name = name_at(newest.bytes(NEXT_NAME_OFFSET, MAX_NAME_LENGTH), 0);
        if let Err(e) = self.attach_segment(&name, size) {
            if let Some((_, newest)) = self.segments.last() {
                newest.atomic(NEXT_STATE_OFFSET).store(NEXT_REFUSED, Ordering::Release);
            }
            eprintln!("Tempo could not map a larger shared-memory segment ({e}); payloads that need it arrive inline.");
        }
    }

    /// The mapped segment of this name, after dropping the older ones: the server moves to a new segment
    /// only after its last message in the old one.
    #[cfg(any(unix, windows))]
    fn segment(&mut self, name: &str) -> Result<&segment::Segment, Status> {
        let index = self.segments.iter().position(|(n, _)| n == name).ok_or_else(|| {
            Status::internal(format!("a message refers to shared-memory segment {name}, which this client has not mapped"))
        })?;
        self.segments.drain(..index);
        Ok(&self.segments[0].1)
    }

    /// Replaces each reference in message with the payload it names, and frees its slot.
    pub fn restore<T: SharedMemoryMessage>(&mut self, message: &mut T) -> Result<(), Status> {
        #[cfg(any(unix, windows))]
        {
            let mut released = None;
            for field in message.shared_memory_fields() {
                if field.len() != REF_SIZE || &field[0..8] != REF_MAGIC {
                    continue;
                }
                let version = u32_at(field, 8);
                if version != VERSION {
                    return Err(Status::internal(format!(
                        "a shared-memory reference has version {version}; this client knows {VERSION}"
                    )));
                }
                let slot = u32_at(field, 12) as usize;
                let sequence = u64_at(field, 16);
                let offset = u64_at(field, 24) as usize;
                let length = u64_at(field, 32) as usize;
                let segment = self.segment(&name_at(field, 48))?;
                let entry = HEADER_SIZE + slot * SLOT_ENTRY_SIZE;
                let state = segment.atomic(entry).load(Ordering::Acquire);
                let slot_sequence = u64_at(segment.bytes(entry, SLOT_ENTRY_SIZE), 8);
                if state != 1 || slot_sequence != sequence {
                    return Err(Status::internal(format!(
                        "shared-memory slot {slot} holds message {slot_sequence} (state {state}), not {sequence}"
                    )));
                }
                *field = segment.bytes(offset, length).to_vec();
                released = Some(entry);
            }
            if let (Some(entry), Some((_, segment))) = (released, self.segments.first()) {
                segment.atomic(entry).store(0, Ordering::Release);
            }
            self.attach_next();
        }
        #[cfg(not(any(unix, windows)))]
        let _ = message;
        Ok(())
    }
}

/// The codec of a stream that may receive its payloads through shared memory: prost's, with a
/// decoder that restores them.
pub struct SharedMemoryCodec<T, U> {
    reader: Arc<Mutex<Reader>>,
    inner: ProstCodec<T, U>,
}

impl<T, U> SharedMemoryCodec<T, U> {
    pub fn new(reader: Arc<Mutex<Reader>>) -> Self {
        Self { reader, inner: ProstCodec::default() }
    }
}

impl<T, U> Codec for SharedMemoryCodec<T, U>
where
    T: prost::Message + Send + 'static,
    U: prost::Message + Default + SharedMemoryMessage + Send + 'static,
{
    type Encode = T;
    type Decode = U;
    type Encoder = <ProstCodec<T, U> as Codec>::Encoder;
    type Decoder = SharedMemoryDecoder<U>;

    fn encoder(&mut self) -> Self::Encoder {
        self.inner.encoder()
    }

    fn decoder(&mut self) -> Self::Decoder {
        SharedMemoryDecoder { reader: self.reader.clone(), _message: PhantomData }
    }
}

pub struct SharedMemoryDecoder<U> {
    reader: Arc<Mutex<Reader>>,
    _message: PhantomData<fn() -> U>,
}

impl<U> Decoder for SharedMemoryDecoder<U>
where
    U: prost::Message + Default + SharedMemoryMessage,
{
    type Item = U;
    type Error = Status;

    fn decode(&mut self, buf: &mut DecodeBuf<'_>) -> Result<Option<U>, Status> {
        let mut message = U::decode(buf).map_err(|e| Status::internal(e.to_string()))?;
        self.reader.lock().unwrap().restore(&mut message)?;
        Ok(Some(message))
    }
}

#[cfg(all(test, unix))]
mod tests {
    use super::*;

    struct Image {
        data: Vec<u8>,
    }

    impl SharedMemoryMessage for Image {
        fn shared_memory_fields(&mut self) -> Vec<&mut Vec<u8>> {
            vec![&mut self.data]
        }
    }

    // A segment laid out as the server lays one out, from the documented layout.
    struct FakeServerSegment {
        name: String,
        base: *mut u8,
        size: usize,
    }

    impl FakeServerSegment {
        fn new() -> Self {
            static COUNTER: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
            let name = format!("/tempo.rs.{:x}.{}", std::process::id(), COUNTER.fetch_add(1, Ordering::Relaxed));
            let size = 4096 + 2 * 65536;
            let c_name = std::ffi::CString::new(name.clone()).unwrap();
            unsafe {
                libc::shm_unlink(c_name.as_ptr());
                let fd = libc::shm_open(c_name.as_ptr(), libc::O_CREAT | libc::O_EXCL | libc::O_RDWR, 0o600);
                assert!(fd >= 0);
                assert_eq!(libc::ftruncate(fd, size as libc::off_t), 0);
                let base = libc::mmap(std::ptr::null_mut(), size, libc::PROT_READ | libc::PROT_WRITE, libc::MAP_SHARED, fd, 0) as *mut u8;
                libc::close(fd);
                let header = std::slice::from_raw_parts_mut(base, HEADER_SIZE);
                header[0..8].copy_from_slice(SEGMENT_MAGIC);
                header[8..12].copy_from_slice(&VERSION.to_le_bytes());
                header[12..16].copy_from_slice(&2u32.to_le_bytes());
                header[16..24].copy_from_slice(&65536u64.to_le_bytes());
                header[32..40].copy_from_slice(&4096u64.to_le_bytes());
                FakeServerSegment { name, base, size }
            }
        }

        fn write(&self, slot: usize, sequence: u64, payload: &[u8]) -> Vec<u8> {
            let offset = 4096 + slot * 65536;
            unsafe {
                std::slice::from_raw_parts_mut(self.base.add(offset), payload.len()).copy_from_slice(payload);
                let entry = std::slice::from_raw_parts_mut(self.base.add(HEADER_SIZE + slot * SLOT_ENTRY_SIZE), 16);
                entry[8..16].copy_from_slice(&sequence.to_le_bytes());
                entry[0..4].copy_from_slice(&1u32.to_le_bytes());
            }
            let mut reference = Vec::with_capacity(REF_SIZE);
            reference.extend_from_slice(REF_MAGIC);
            reference.extend_from_slice(&VERSION.to_le_bytes());
            reference.extend_from_slice(&(slot as u32).to_le_bytes());
            reference.extend_from_slice(&sequence.to_le_bytes());
            reference.extend_from_slice(&(offset as u64).to_le_bytes());
            reference.extend_from_slice(&(payload.len() as u64).to_le_bytes());
            reference.extend_from_slice(&(self.size as u64).to_le_bytes());
            let mut name = self.name.as_bytes().to_vec();
            name.resize(32, 0);
            reference.extend_from_slice(&name);
            reference
        }

        /// Names the segment that is to replace this one.
        fn announce_next(&self, name: &str, size: usize) {
            let header = unsafe { std::slice::from_raw_parts_mut(self.base, HEADER_SIZE) };
            header[NEXT_SIZE_OFFSET..NEXT_SIZE_OFFSET + 8].copy_from_slice(&(size as u64).to_le_bytes());
            header[NEXT_NAME_OFFSET..NEXT_NAME_OFFSET + name.len()].copy_from_slice(name.as_bytes());
            header[NEXT_STATE_OFFSET..NEXT_STATE_OFFSET + 4].copy_from_slice(&NEXT_ANNOUNCED.to_le_bytes());
        }

        fn metadata(&self) -> tonic::metadata::MetadataMap {
            let mut metadata = tonic::metadata::MetadataMap::new();
            metadata.insert("tempo-shm-segment", self.name.parse().unwrap());
            metadata.insert("tempo-shm-size", self.size.to_string().parse().unwrap());
            metadata
        }

        fn u32_at(&self, offset: usize) -> u32 {
            unsafe { u32_at(std::slice::from_raw_parts(self.base, self.size), offset) }
        }
    }

    impl Drop for FakeServerSegment {
        fn drop(&mut self) {
            let c_name = std::ffi::CString::new(self.name.clone()).unwrap();
            unsafe {
                libc::munmap(self.base as *mut libc::c_void, self.size);
                libc::shm_unlink(c_name.as_ptr());
            }
        }
    }

    #[test]
    fn a_reference_is_replaced_by_its_payload_and_frees_its_slot() {
        let server = FakeServerSegment::new();
        let payload: Vec<u8> = (0..50_000u32).map(|i| (i % 251) as u8).collect();
        let mut image = Image { data: server.write(1, 9, &payload) };

        let mut reader = Reader::new("test".into());
        assert!(reader.attach(&server.metadata()));
        assert_eq!(server.u32_at(ATTACHED_OFFSET), 1);

        reader.restore(&mut image).unwrap();
        assert_eq!(image.data, payload);
        assert_eq!(server.u32_at(HEADER_SIZE + SLOT_ENTRY_SIZE), 0, "the slot was not freed");
    }

    #[test]
    fn an_inline_payload_is_left_alone() {
        let mut image = Image { data: vec![1u8; REF_SIZE] };
        Reader::new("test".into()).restore(&mut image).unwrap();
        assert_eq!(image.data, vec![1u8; REF_SIZE]);
    }

    #[test]
    fn a_larger_segment_is_attached_while_the_old_one_is_still_read() {
        let (old, new) = (FakeServerSegment::new(), FakeServerSegment::new());
        let mut reader = Reader::new("test".into());
        assert!(reader.attach(&old.metadata()));
        // Two messages on their way in the old segment when the new one is announced.
        let mut messages = [Image { data: old.write(0, 1, b"first") }, Image { data: old.write(1, 2, b"second") }];
        old.announce_next(&new.name, new.size);

        for (message, payload) in messages.iter_mut().zip([&b"first"[..], b"second"]) {
            reader.restore(message).unwrap();
            assert_eq!(message.data, payload);
            assert_eq!(new.u32_at(ATTACHED_OFFSET), 1);
        }
        let mut moved = Image { data: new.write(0, 3, b"third") };
        reader.restore(&mut moved).unwrap();
        assert_eq!(moved.data, b"third");
        assert_eq!(reader.segments.len(), 1, "the old segment is still mapped");
    }

    #[test]
    fn a_larger_segment_that_cannot_be_mapped_is_refused_and_the_stream_goes_on() {
        let server = FakeServerSegment::new();
        let mut reader = Reader::new("resize".into());
        assert!(reader.attach(&server.metadata()));
        server.announce_next("/tempo.rs.missing", 8192);

        let mut message = Image { data: b"inline".to_vec() };
        reader.restore(&mut message).unwrap();
        assert_eq!(server.u32_at(NEXT_STATE_OFFSET), NEXT_REFUSED);
        let mut message = Image { data: server.write(0, 1, b"still here") };
        reader.restore(&mut message).unwrap();
        assert_eq!(message.data, b"still here");
        assert!(enabled("resize"), "later streams can still use shared memory");
    }

    #[test]
    fn a_failure_turns_shared_memory_off_for_that_server_alone() {
        let mut metadata = tonic::metadata::MetadataMap::new();
        metadata.insert("tempo-shm-segment", "/tempo.rs.missing".parse().unwrap());
        metadata.insert("tempo-shm-size", "8192".parse().unwrap());
        assert!(!Reader::new("contained:1".into()).attach(&metadata));
        assert!(!enabled("contained:1"));
        assert!(enabled("local:2"));
    }
}
