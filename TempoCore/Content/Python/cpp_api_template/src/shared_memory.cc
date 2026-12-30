// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "tempo/shared_memory.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <set>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace tempo {

namespace {

constexpr size_t kRefSize = 80;
constexpr char kRefMagic[] = "TEMPOREF";
constexpr char kSegmentMagic[] = "TEMPOSHM";
constexpr uint32_t kVersion = 1;
constexpr size_t kHeaderSize = 128;
constexpr size_t kSlotEntrySize = 16;
constexpr size_t kAttachedOffset = 24;
// Where a segment's header names the larger one that is to replace it.
constexpr size_t kNextStateOffset = 40;
constexpr size_t kNextSizeOffset = 48;
constexpr size_t kNextNameOffset = 56;
constexpr uint32_t kNextAnnounced = 1;
constexpr uint32_t kNextRefused = 2;
constexpr size_t kMaxNameLength = 32;

// The servers, by gRPC target, whose shared memory this process could not map.
struct Unavailable {
	std::mutex mutex;
	std::set<std::string> servers;
};
Unavailable& unavailable() {
	static Unavailable instance;
	return instance;
}

std::string read_name(const uint8_t* at) {
	const char* begin = reinterpret_cast<const char*>(at);
	return std::string(begin, strnlen(begin, kMaxNameLength));
}

template <typename T>
T read_le(const uint8_t* at) {
	T value;
	std::memcpy(&value, at, sizeof(T));
	return value;
}

// The slot and attachment words are shared with the server, which uses atomics on them too.
#if defined(_WIN32)
uint32_t load_acquire(uint32_t* word) { return std::atomic_ref<uint32_t>(*word).load(std::memory_order_acquire); }
void store_release(uint32_t* word, uint32_t value) { std::atomic_ref<uint32_t>(*word).store(value, std::memory_order_release); }
#else
uint32_t load_acquire(uint32_t* word) { return __atomic_load_n(word, __ATOMIC_ACQUIRE); }
void store_release(uint32_t* word, uint32_t value) { __atomic_store_n(word, value, __ATOMIC_RELEASE); }
#endif

// Maps the segment named name, size bytes long. Returns null, with *error set, if it cannot.
uint8_t* map_segment(const std::string& name, size_t size, std::string* error) {
#if defined(_WIN32)
	HANDLE mapping = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
	if (mapping == nullptr) {
		*error = "could not open " + name + ": error " + std::to_string(GetLastError());
		return nullptr;
	}
	// Closing the handle once the view is mapped lets the name go with the server's; the view keeps the memory.
	void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, size);
	const DWORD map_error = GetLastError();
	CloseHandle(mapping);
	if (view == nullptr) {
		*error = "could not map " + name + ": error " + std::to_string(map_error);
		return nullptr;
	}
	return static_cast<uint8_t*>(view);
#else
	const int fd = shm_open(name.c_str(), O_RDWR, 0);
	if (fd < 0) {
		*error = "could not open " + name + ": " + std::strerror(errno);
		return nullptr;
	}
	void* mapped = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	::close(fd);
	if (mapped == MAP_FAILED) {
		*error = "could not map " + name + ": " + std::strerror(errno);
		return nullptr;
	}
	return static_cast<uint8_t*>(mapped);
#endif
}

void unmap_segment(uint8_t* base, size_t size) {
#if defined(_WIN32)
	(void)size;
	UnmapViewOfFile(base);
#else
	munmap(base, size);
#endif
}

std::string metadata_value(const std::multimap<grpc::string_ref, grpc::string_ref>& metadata, const char* key) {
	const auto found = metadata.find(key);
	return found == metadata.end() ? std::string() : std::string(found->second.data(), found->second.size());
}

}  // namespace

bool SharedMemoryReader::enabled(const std::string& server) {
	{
		std::lock_guard<std::mutex> lock(unavailable().mutex);
		if (unavailable().servers.count(server) != 0) {
			return false;
		}
	}
	const char* setting = std::getenv("TEMPO_SHARED_MEMORY");
	return setting == nullptr || std::strcmp(setting, "0") != 0;
}

SharedMemoryReader::~SharedMemoryReader() {
	close();
}

void SharedMemoryReader::close() {
	for (const Segment& segment : segments_) {
		unmap_segment(segment.base, segment.size);
	}
	segments_.clear();
}

const SharedMemoryReader::Segment* SharedMemoryReader::segment(const std::string& name) {
	for (size_t i = 0; i < segments_.size(); ++i) {
		if (segments_[i].name != name) {
			continue;
		}
		// The server moves to a new segment only after its last message in the old one, so the older ones are
		// done with.
		for (size_t older = 0; older < i; ++older) {
			unmap_segment(segments_[older].base, segments_[older].size);
		}
		segments_.erase(segments_.begin(), segments_.begin() + static_cast<std::ptrdiff_t>(i));
		return &segments_.front();
	}
	return nullptr;
}

bool SharedMemoryReader::attach_segment(const std::string& name, size_t size, std::string* error) {
	if (size < kHeaderSize) {
		*error = name + " is announced as too small for its header";
		return false;
	}
	uint8_t* base = map_segment(name, size, error);
	if (base == nullptr) {
		return false;
	}
	if (std::memcmp(base, kSegmentMagic, 8) != 0 || read_le<uint32_t>(base + 8) != kVersion) {
		unmap_segment(base, size);
		*error = name + " has a layout this client does not know";
		return false;
	}
	segments_.push_back(Segment{name, base, size});
	store_release(reinterpret_cast<uint32_t*>(base + kAttachedOffset), 1u);
	return true;
}

void SharedMemoryReader::attach_next() {
	if (segments_.empty()) {
		return;
	}
	uint8_t* const base = segments_.back().base;
	uint32_t* const state = reinterpret_cast<uint32_t*>(base + kNextStateOffset);
	if (load_acquire(state) != kNextAnnounced) {
		return;
	}
	// The server uses it only once it is marked attached, and goes on sending what doesn't fit the current
	// segment inline if it can't be mapped.
	std::string error;
	if (!attach_segment(read_name(base + kNextNameOffset), static_cast<size_t>(read_le<uint64_t>(base + kNextSizeOffset)), &error)) {
		store_release(state, kNextRefused);
		std::cerr << "Tempo could not map a larger shared-memory segment (" << error
			<< "); payloads that need it arrive inline." << std::endl;
	}
}

bool SharedMemoryReader::attach(const std::multimap<grpc::string_ref, grpc::string_ref>& initial_metadata) {
	const std::string name = metadata_value(initial_metadata, "tempo-shm-segment");
	if (name.empty()) {
		return false;
	}
	const size_t size = static_cast<size_t>(std::strtoull(metadata_value(initial_metadata, "tempo-shm-size").c_str(), nullptr, 10));
	std::string error;
	if (!attach_segment(name, size, &error)) {
		{
			std::lock_guard<std::mutex> lock(unavailable().mutex);
			unavailable().servers.insert(server_);
		}
		std::cerr << "Tempo shared memory is unavailable (" << error << "); payloads arrive inline." << std::endl;
		return false;
	}
	return true;
}

bool SharedMemoryReader::restore(const std::vector<std::string*>& fields, std::string* error) {
	uint32_t* released = nullptr;
	for (std::string* field : fields) {
		if (field->size() != kRefSize || std::memcmp(field->data(), kRefMagic, 8) != 0) {
			continue;
		}
		const uint8_t* ref = reinterpret_cast<const uint8_t*>(field->data());
		const uint32_t version = read_le<uint32_t>(ref + 8);
		if (version != kVersion) {
			*error = "a shared-memory reference has version " + std::to_string(version);
			return false;
		}
		const uint32_t slot = read_le<uint32_t>(ref + 12);
		const uint64_t sequence = read_le<uint64_t>(ref + 16);
		const uint64_t offset = read_le<uint64_t>(ref + 24);
		const uint64_t length = read_le<uint64_t>(ref + 32);
		const std::string name = read_name(ref + 48);

		const Segment* mapped = segment(name);
		if (mapped == nullptr) {
			*error = "a message refers to shared-memory segment " + name + ", which this client has not mapped";
			return false;
		}
		const size_t entry = kHeaderSize + slot * kSlotEntrySize;
		if (entry + kSlotEntrySize > mapped->size || offset + length > mapped->size) {
			*error = "a shared-memory reference is out of bounds";
			return false;
		}
		uint32_t* state = reinterpret_cast<uint32_t*>(mapped->base + entry);
		const uint32_t current = load_acquire(state);
		const uint64_t slot_sequence = read_le<uint64_t>(mapped->base + entry + 8);
		if (current != 1 || slot_sequence != sequence) {
			*error = "shared-memory slot " + std::to_string(slot) + " holds message " + std::to_string(slot_sequence)
				+ ", not " + std::to_string(sequence);
			return false;
		}
		field->assign(reinterpret_cast<const char*>(mapped->base + offset), static_cast<size_t>(length));
		released = state;
	}
	if (released != nullptr) {
		store_release(released, 0u);
	}
	attach_next();
	return true;
}

}  // namespace tempo
