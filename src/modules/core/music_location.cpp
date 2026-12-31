#include "modules/core/music_location.hpp"

#include "modules/core/address_resolve.hpp"
#include "platform/diagnostics.hpp"
#include "plugins/plugins.hpp"
#include "xscal/address_ids.h"
#include "xscal/plugin_api.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string_view>

// A BSResource location that answers for Data\Music\xScal\Plugin<n>.xwm with bytes in memory. The
// game calls these objects through their vtables. The game uses
// the Microsoft x64 convention, so plain functions taking the object as the first argument fill the
// slots.

namespace sf::modules {
namespace {

enum ErrorCode : std::uint32_t {
    kNone = 0,
    kNotExist = 1,
    // A PacketAlignedBuffer that cannot hold the aligned read.
    kBufferTooSmall = 5,
    kOutOfRange = 7,
    kUnsupported = 8,
};

// StreamBase::flags: the low 12 bits are state, the reference count starts at bit 12.
constexpr std::uint32_t kRefCountUnit = 0x1000;
constexpr std::uint32_t kRefCountMask = 0xFFFFF000;
constexpr std::size_t kStreamSlotCount = 22;
constexpr std::size_t kAsyncStreamSlotCount = 13;
constexpr std::size_t kLocationSlotCount = 12;
// AsyncStream::minPacketSize; the audio code sizes its read buffers from it.
constexpr std::uint32_t kPacketSize = 0x200;

using Bytes = std::span<const std::uint8_t>;

struct GameAddresses final {
    // void RegisterLocation(Location*, uint32 priority). Lower priorities are asked first.
    void(__fastcall* registerLocation)(void* location, std::uint32_t priority);
    // LooseAudioRegistrar::OnFileAdded(this, const char** path): gives the file a resource ID entry.
    std::uint32_t(__fastcall* registerAudioFile)(void* registrar, const char** path);
    void* audioRegistrar;
    const void* const* streamVtable;
    // Both are null until the resource system has started.
    void* const* globalLocations;
    void* const* resourceIndex;
};

// BSResource::Info.
struct FileInfo {
    FILETIME modifyTime;
    FILETIME createTime;
    std::uint64_t fileSize;
};

struct StreamHeader {
    const void* const* vtable;
    std::uint32_t totalSize;
    std::atomic<std::uint32_t> flags;
};
static_assert(sizeof(StreamHeader) == 0x10);

struct MemoryStream {
    StreamHeader header;
    Bytes data;
    std::uint64_t position;
};

// BSResource::AsyncStream::PacketAlignedBuffer.
struct PacketAlignedBuffer {
    std::uint64_t resultOffset;
    std::uint32_t bufferSize;
    char* packetBuffer;
    std::uint32_t dataRequestSize;
    std::uint32_t dataSize;
    char* dataStart;
};
static_assert(sizeof(PacketAlignedBuffer) == 0x28);

// The audio streamer starts one read, then polls Wait until it returns 0. The start call copies the
// bytes and the next Wait reports them.
struct MemoryAsyncStream {
    StreamHeader header;
    std::uint32_t minPacketSize;
    Bytes data;
    PacketAlignedBuffer* pendingBuffer;
    std::uint64_t pendingTransferred;
    bool readPending;
};
static_assert(offsetof(MemoryAsyncStream, minPacketSize) == 0x10);

struct MusicLocation {
    const void* const* vtable;
    bool mounted;
};

struct MusicTrack {
    Bytes data;
    char path[48];
};

std::array<const void*, kStreamSlotCount> streamVtable{};
std::array<const void*, kAsyncStreamSlotCount> asyncStreamVtable{};
std::array<const void*, kLocationSlotCount> locationVtable{};
MusicLocation location{};
GameAddresses addresses{};
bool locationRegistered = false;

// The audio threads look tracks up while the menu adds one. Tracks are never removed.
std::mutex tracksMutex;
std::deque<MusicTrack> tracks;

// The game asks with different prefixes ("Data\...", "Data\Data\...", "Music\..."), so only the end
// of the path is compared. Empty for every other file.
Bytes findTrack(const char* path) noexcept {
    if (path == nullptr) {
        return {};
    }
    const std::string_view asked{path};
    const std::lock_guard lock{tracksMutex};
    for (const MusicTrack& track : tracks) {
        // From "Music\" on.
        const std::string_view tail = std::string_view{track.path}.substr(sizeof("Data\\") - 1);
        if (asked.size() < tail.size()) {
            continue;
        }
        const std::size_t start = asked.size() - tail.size();
        if (start != 0 && asked[start - 1] != '\\' && asked[start - 1] != '/') {
            continue;
        }
        const auto fold = [](char c) {
            return c == '/' ? '\\' : c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        };
        if (std::equal(tail.begin(), tail.end(), asked.begin() + static_cast<std::ptrdiff_t>(start),
                [&](char left, char right) { return fold(left) == fold(right); })) {
            return track.data;
        }
    }
    return {};
}

std::uint64_t copyBytes(Bytes data, std::uint64_t offset, void* buffer, std::uint64_t size) noexcept {
    if (offset >= data.size()) {
        return 0;
    }
    const std::uint64_t count = (std::min)(size, static_cast<std::uint64_t>(data.size()) - offset);
    std::memcpy(buffer, data.data() + offset, count);
    return count;
}

// Stores object in a BSTSmartPointer slot of the game: take a reference on the new object, drop one
// on the old.
void assignStream(StreamHeader** slot, StreamHeader* object) noexcept {
    object->flags.fetch_add(kRefCountUnit);
    StreamHeader* const old = *slot;
    *slot = object;
    if (old == nullptr) {
        return;
    }
    const std::uint32_t before = old->flags.fetch_sub(kRefCountUnit);
    if (((before - kRefCountUnit) & kRefCountMask) == 0) {
        using Destroy = void*(__fastcall*)(StreamHeader*, std::uint32_t);
        reinterpret_cast<Destroy>(const_cast<void*>(old->vtable[0]))(old, 1);
    }
}

MemoryStream* createStream(Bytes data) {
    auto* stream = new MemoryStream{};
    stream->header.vtable = streamVtable.data();
    stream->header.totalSize = static_cast<std::uint32_t>(data.size());
    stream->data = data;
    return stream;
}

MemoryAsyncStream* createAsyncStream(Bytes data) {
    auto* stream = new MemoryAsyncStream{};
    stream->header.vtable = asyncStreamVtable.data();
    stream->header.totalSize = static_cast<std::uint32_t>(data.size());
    stream->minPacketSize = kPacketSize;
    stream->data = data;
    return stream;
}

void fillInfo(FileInfo* info, std::size_t size) noexcept {
    // Any fixed date: the file never changes while the game runs.
    info->modifyTime = {0, 0x01DC0000};
    info->createTime = info->modifyTime;
    info->fileSize = size;
}

template <class Stream>
void* __fastcall streamDestroy(Stream* stream, std::uint32_t flags) {
    if ((flags & 1) != 0) {
        delete stream;
    }
    return stream;
}

template <class Object>
std::uint32_t __fastcall returnNone(Object*) {
    return kNone;
}

template <class Object>
std::uint32_t __fastcall returnUnsupported(Object*) {
    return kUnsupported;
}

// AsyncStream slots.

void __fastcall asyncClose(MemoryAsyncStream* stream) {
    stream->readPending = false;
    stream->pendingBuffer = nullptr;
}

// Same value as the game's default for slot 3.
std::uint64_t __fastcall asyncKey(const MemoryAsyncStream*) {
    return 0xFFFFFFFF00000000ull;
}

std::uint32_t __fastcall asyncInfo(const MemoryAsyncStream* stream, FileInfo* info) {
    fillInfo(info, stream->data.size());
    return kNone;
}

void __fastcall asyncClone(const MemoryAsyncStream* stream, StreamHeader** result) {
    assignStream(result, &createAsyncStream(stream->data)->header);
}

std::uint32_t __fastcall asyncStartRead(
    MemoryAsyncStream* stream, void* buffer, std::uint64_t byteCount, std::uint64_t offset) {
    stream->pendingTransferred = copyBytes(stream->data, offset, buffer, byteCount);
    stream->pendingBuffer = nullptr;
    stream->readPending = true;
    return kNone;
}

// Same bookkeeping as the game's loose-file version: the read starts at offset rounded down to the
// packet size and covers whole packets; dataStart points at offset.
std::uint32_t __fastcall asyncStartPacketAlignedRead(
    MemoryAsyncStream* stream, PacketAlignedBuffer* buffer, std::uint64_t byteCount, std::uint64_t offset) {
    const std::uint64_t packet = stream->minPacketSize;
    const std::uint64_t lead = offset & (packet - 1);
    const std::uint64_t alignedSize = (lead + byteCount + packet - 1) & ~(packet - 1);
    buffer->dataRequestSize = static_cast<std::uint32_t>(byteCount);
    buffer->resultOffset = offset - lead;
    buffer->dataSize = 0;
    if (alignedSize > buffer->bufferSize) {
        stream->pendingBuffer = nullptr;
        return kBufferTooSmall;
    }
    buffer->dataStart = buffer->packetBuffer + lead;
    stream->pendingTransferred = copyBytes(stream->data, offset - lead, buffer->packetBuffer, alignedSize);
    stream->pendingBuffer = buffer;
    stream->readPending = true;
    return kNone;
}

// Slot 8 drops the outstanding read.
std::uint32_t __fastcall asyncCancel(MemoryAsyncStream* stream) {
    asyncClose(stream);
    return kNone;
}

// Mirrors the game's Wait for a finished read: report the bytes read and, for a packet-aligned read,
// the part of them after dataStart.
std::uint32_t __fastcall asyncWait(MemoryAsyncStream* stream, std::uint64_t* transferred, bool) {
    *transferred = 0;
    if (!stream->readPending) {
        return kNone;
    }
    const std::uint64_t done = stream->pendingTransferred;
    *transferred = done;
    PacketAlignedBuffer* const buffer = stream->pendingBuffer;
    if (buffer != nullptr && done != 0) {
        const auto lead = static_cast<std::uint64_t>(buffer->dataStart - buffer->packetBuffer);
        if (lead < done) {
            buffer->dataSize = static_cast<std::uint32_t>(
                (std::min)(done - lead, static_cast<std::uint64_t>(buffer->dataRequestSize)));
            buffer->resultOffset += done;
        }
    }
    asyncClose(stream);
    return kNone;
}

// Stream slots.

void __fastcall streamClose(MemoryStream*) {}

void __fastcall streamClone(const MemoryStream* stream, StreamHeader** result) {
    MemoryStream* const copy = createStream(stream->data);
    copy->position = stream->position;
    assignStream(result, &copy->header);
}

std::uint32_t __fastcall streamRead(
    MemoryStream* stream, void* buffer, std::uint64_t byteCount, std::uint64_t* read) {
    *read = copyBytes(stream->data, stream->position, buffer, byteCount);
    stream->position += *read;
    return kNone;
}

std::uint32_t __fastcall streamReadAt(
    MemoryStream* stream, void* buffer, std::uint64_t byteCount, std::uint64_t position, std::uint64_t* read) {
    *read = copyBytes(stream->data, position, buffer, byteCount);
    return kNone;
}

std::uint32_t __fastcall streamWrite(MemoryStream*, const void*, std::uint64_t, std::uint64_t* written) {
    *written = 0;
    return kUnsupported;
}

// Seek modes: 0 from the start, 1 from the current position, 2 from the end.
std::uint32_t __fastcall streamSeek(
    MemoryStream* stream, std::int64_t offset, std::uint32_t mode, std::uint64_t* position) {
    const auto size = static_cast<std::int64_t>(stream->data.size());
    const std::int64_t base = mode == 1 ? static_cast<std::int64_t>(stream->position) : mode == 2 ? size : 0;
    const std::int64_t target = base + offset;
    if (target < 0 || target > size) {
        return kOutOfRange;
    }
    stream->position = static_cast<std::uint64_t>(target);
    *position = stream->position;
    return kNone;
}

// Slot 18. The sound loader streams the rest of a large file from the AsyncStream it returns.
std::uint32_t __fastcall streamCreateAsync(const MemoryStream* stream, StreamHeader** result) {
    assignStream(result, &createAsyncStream(stream->data)->header);
    return kNone;
}

// Location slots.

void* __fastcall locationDestroy(MusicLocation* self, std::uint32_t) {
    // A static object that the game never owns.
    return self;
}

void __fastcall locationUnmount(MusicLocation*) {}

template <auto Create>
std::uint32_t __fastcall locationOpen(
    MusicLocation* self, const char* path, StreamHeader** result, MusicLocation** owner, bool writable, void*) {
    const Bytes data = writable ? Bytes{} : findTrack(path);
    if (data.empty()) {
        return kNotExist;
    }
    assignStream(result, &Create(data)->header);
    *owner = self;
    return kNone;
}

// kNone would end the game's file listing here, before the Data folder's loose files.
std::uint32_t __fastcall locationTraversePrefix(MusicLocation*, const char*, void*) {
    return kNotExist;
}

std::uint32_t __fastcall locationGetInfo(
    MusicLocation* self, const char* path, FileInfo* info, MusicLocation** owner) {
    const Bytes data = findTrack(path);
    if (data.empty()) {
        return kNotExist;
    }
    fillInfo(info, data.size());
    *owner = self;
    return kNone;
}

// The resource ID index adds its entry from the traverser's slot 1 call; that entry records this
// location, and later opens of the path come here through it.
std::uint32_t __fastcall locationGetInfoForTraverser(
    MusicLocation* self, const char* path, FileInfo* info, void** traverser) {
    const Bytes data = findTrack(path);
    if (data.empty()) {
        return kNotExist;
    }
    fillInfo(info, data.size());
    if (traverser != nullptr) {
        using Found = void(__fastcall*)(void**, const char*, MusicLocation*);
        reinterpret_cast<Found>((*reinterpret_cast<void***>(traverser))[1])(traverser, path, self);
    }
    return kNone;
}

std::uint32_t __fastcall locationDelete(MusicLocation*, const char*) {
    return kUnsupported;
}

const char* __fastcall locationName(const MusicLocation*) {
    return "xScal";
}

// Slots 10 and 11: the buffer hint and the smallest asynchronous packet of the location.
std::uint32_t __fastcall locationPacketSize(const MusicLocation*) {
    return 0x10000;
}

template <class Function>
const void* slot(Function* function) noexcept {
    return reinterpret_cast<const void*>(function);
}

void buildVtables() noexcept {
    // Slots that are not replaced keep the game's BSResource::Stream defaults.
    std::copy_n(addresses.streamVtable, kStreamSlotCount, streamVtable.begin());
    streamVtable[0] = slot(&streamDestroy<MemoryStream>);
    streamVtable[1] = slot(&returnNone<MemoryStream>);
    streamVtable[2] = slot(&streamClose);
    streamVtable[5] = slot(&streamClone);
    streamVtable[6] = slot(&streamRead);
    streamVtable[7] = slot(&streamReadAt);
    streamVtable[8] = slot(&streamWrite);
    streamVtable[9] = slot(&streamSeek);
    streamVtable[18] = slot(&streamCreateAsync);
    asyncStreamVtable = {slot(&streamDestroy<MemoryAsyncStream>), slot(&returnNone<MemoryAsyncStream>),
        slot(&asyncClose), slot(&asyncKey), slot(&asyncInfo), slot(&asyncClone), slot(&asyncStartRead),
        slot(&asyncStartPacketAlignedRead), slot(&asyncCancel), slot(&returnUnsupported<MemoryAsyncStream>),
        slot(&returnUnsupported<MemoryAsyncStream>), slot(&returnUnsupported<MemoryAsyncStream>),
        slot(&asyncWait)};
    locationVtable = {slot(&locationDestroy), slot(&returnNone<MusicLocation>), slot(&locationUnmount),
        slot(&locationOpen<&createStream>), slot(&locationOpen<&createAsyncStream>),
        slot(&locationTraversePrefix), slot(&locationGetInfo), slot(&locationGetInfoForTraverser),
        slot(&locationDelete), slot(&locationName), slot(&locationPacketSize), slot(&locationPacketSize)};
}

template <typename T>
bool resolve(const XScalAddressLibraryV1& library, std::uint64_t id, T& value) noexcept {
    std::uintptr_t address{};
    if (!ResolveAddressValue(library, id, address)) {
        return false;
    }
    value = reinterpret_cast<T>(address);
    return true;
}

bool registerLocation() noexcept {
    const XScalAddressLibraryV1* const library = plugins::AddressLibrary();
    if (library == nullptr ||
        !resolve(*library, XSCAL_ADDRESS_ALL_THEMES_REGISTER_LOCATION, addresses.registerLocation) ||
        !resolve(*library, XSCAL_ADDRESS_ALL_THEMES_REGISTER_AUDIO_FILE, addresses.registerAudioFile) ||
        !resolve(*library, XSCAL_ADDRESS_ALL_THEMES_AUDIO_REGISTRAR, addresses.audioRegistrar) ||
        !resolve(*library, XSCAL_ADDRESS_ALL_THEMES_STREAM_VTABLE, addresses.streamVtable) ||
        !resolve(*library, XSCAL_ADDRESS_ALL_THEMES_GLOBAL_LOCATIONS_SLOT, addresses.globalLocations) ||
        !resolve(*library, XSCAL_ADDRESS_ALL_THEMES_RESOURCE_INDEX_SLOT, addresses.resourceIndex)) {
        DiagnosticLog("xScal plugin music: the Address Library has no records for this game build");
        return false;
    }
    if (*addresses.globalLocations == nullptr || *addresses.resourceIndex == nullptr) {
        return false;
    }
    buildVtables();
    location.vtable = locationVtable.data();
    // Mounted already, so RegisterLocation does not mount it.
    location.mounted = true;
    // Before the Data folder's loose files; every path but the tracks is answered with kNotExist.
    addresses.registerLocation(&location, 0);
    return true;
}

}  // namespace

const char* AddMusicTrack(std::span<const std::uint8_t> xwm) {
    if (xwm.empty()) {
        return nullptr;
    }
    if (!locationRegistered) {
        locationRegistered = registerLocation();
        if (!locationRegistered) {
            return nullptr;
        }
    }
    const char* path = nullptr;
    {
        const std::lock_guard lock{tracksMutex};
        for (const MusicTrack& track : tracks) {
            if (track.data.data() == xwm.data()) {
                return track.path;
            }
        }
        MusicTrack& track = tracks.emplace_back();
        track.data = xwm;
        (void)std::snprintf(track.path, sizeof(track.path), "Data\\Music\\xScal\\Plugin%zu.xwm", tracks.size());
        path = track.path;
    }
    // Outside the lock: the registration asks the location for the file's size.
    const char* registeredPath = path;
    addresses.registerAudioFile(addresses.audioRegistrar, &registeredPath);
    return path;
}

}  // namespace sf::modules
