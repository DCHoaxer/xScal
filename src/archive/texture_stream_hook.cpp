#include "archive/texture_stream_hook.hpp"

#include "hook/vtable_hook.hpp"
#include "platform/diagnostics.hpp"
#include "platform/native_access.hpp"

#include <Windows.h>

#include <libdeflate.h>

#include <atomic>
#include <cstddef>
#include <cstring>

namespace sf::archive {
namespace {

// Vtable slots: BSTextureStreamer::zlibStreamDetail and BSShaderResourceManager.
constexpr std::size_t kInflateSlot = 0x60;
constexpr std::size_t kUploadSlot = 0xF8;
constexpr std::size_t kUploadSliceSlot = 0x108;

constexpr std::uint32_t kMaxPackedBytes = 64u * 1024u * 1024u;
constexpr std::uint32_t kMaxUnpackedBytes = 256u * 1024u * 1024u;
// Buffer size a thread keeps between uploads.
constexpr std::uint32_t kKeptBytes = 8u * 1024u * 1024u;
constexpr ULONGLONG kTotalsIntervalMs = 60000;

// zlib's z_stream on 64-bit Windows, up to total_out.
struct ZStream final {
    const std::uint8_t* nextIn;
    std::uint32_t availIn;
    std::uint32_t totalIn;
    std::uint8_t* nextOut;
    std::uint32_t availOut;
    std::uint32_t totalOut;
};

struct TextureStream final {
    void* vtable;
    std::uint64_t windowed;
    ZStream z;
};
static_assert(offsetof(TextureStream, z) == 0x10);

struct TextureBlock final {
    std::uint64_t fileOffset;
    std::uint32_t packedSize;
    std::uint32_t unpackedSize;
    std::uint64_t mips;
};
static_assert(sizeof(TextureBlock) == 0x18);

// The game's description of one texture upload.
struct TextureUpload final {
    TextureStream* stream;
    const TextureBlock* blocks;
    std::uint8_t unknown10[0x34];
    std::uint32_t blockIndex;
    std::uint8_t unknown48[8];
    std::uint32_t lastBlock;
};
static_assert(offsetof(TextureUpload, blockIndex) == 0x44);
static_assert(offsetof(TextureUpload, lastBlock) == 0x50);

using Upload = std::uint8_t (*)(void* manager, void* texture, void* upload,
    std::uint64_t argument4, std::uint64_t argument5);

VtableHook inflateHook;
VtableHook uploadHook;
VtableHook uploadSliceHook;
TextureInflate gameInflate{};
Upload gameUpload{};
Upload gameUploadSlice{};
std::atomic<bool> installed{false};

std::atomic<std::uint64_t> blockCount{0};
std::atomic<std::uint64_t> blockBytes{0};
std::atomic<std::uint64_t> blockTicks{0};
std::atomic<std::uint64_t> fallbackCount{0};
std::atomic<ULONGLONG> nextTotalsTick{0};

class Buffer final {
public:
    ~Buffer() { release(); }

    [[nodiscard]] std::uint8_t* data() const noexcept { return data_; }

    [[nodiscard]] bool reserve(std::uint32_t size) noexcept
    {
        if (size <= capacity_)
            return true;
        release();
        const std::uint32_t rounded = (size + 0xFFFFFu) & ~0xFFFFFu;
        data_ = static_cast<std::uint8_t*>(
            VirtualAlloc(nullptr, rounded, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        capacity_ = data_ != nullptr ? rounded : 0;
        return data_ != nullptr;
    }

    void trim() noexcept
    {
        if (capacity_ > kKeptBytes)
            release();
    }

private:
    void release() noexcept
    {
        if (data_ != nullptr)
            VirtualFree(data_, 0, MEM_RELEASE);
        data_ = nullptr;
        capacity_ = 0;
    }

    std::uint8_t* data_{};
    std::uint32_t capacity_{};
};

enum class BlockState {
    None,
    Collecting,
    Unpacked,
    // The game's zlib handles this block.
    Game,
};

// The upload running on this thread and its current block.
struct ThreadUpload final {
    const TextureUpload* upload{};
    BlockState state{BlockState::None};
    std::uint32_t blockIndex{};
    std::uint32_t packedSize{};
    std::uint32_t collected{};
    std::uint32_t unpackedSize{};
    std::uint32_t position{};
    Buffer packed;
    Buffer unpacked;
    libdeflate_decompressor* decompressor{};

    ~ThreadUpload()
    {
        if (decompressor != nullptr)
            libdeflate_free_decompressor(decompressor);
    }

    void begin(const TextureUpload* next) noexcept
    {
        upload = next;
        state = BlockState::None;
        if (next == nullptr) {
            packed.trim();
            unpacked.trim();
        }
    }
};

thread_local ThreadUpload current;

[[nodiscard]] std::uint64_t ticks() noexcept
{
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<std::uint64_t>(counter.QuadPart);
}

void logTotalsIfDue() noexcept
{
    const ULONGLONG now = GetTickCount64();
    ULONGLONG due = nextTotalsTick.load(std::memory_order_relaxed);
    if (now < due ||
        !nextTotalsTick.compare_exchange_strong(due, now + kTotalsIntervalMs, std::memory_order_relaxed))
        return;
    if (due == 0)
        return;
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    DiagnosticLogFormat(
        "xScal TextureStream: %llu blocks, %llu MB, %llu ms in libdeflate, %llu handed back",
        static_cast<unsigned long long>(blockCount.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(blockBytes.load(std::memory_order_relaxed) / (1024 * 1024)),
        static_cast<unsigned long long>(blockTicks.load(std::memory_order_relaxed) * 1000 /
            static_cast<std::uint64_t>(frequency.QuadPart)),
        static_cast<unsigned long long>(fallbackCount.load(std::memory_order_relaxed)));
}

[[nodiscard]] bool isNewBlock(const ZStream& z) noexcept
{
    if (current.state == BlockState::None || current.blockIndex != current.upload->blockIndex)
        return true;
    // The game restarted the same block.
    return current.state == BlockState::Unpacked && z.totalOut != current.position;
}

void beginBlock(const ZStream& z) noexcept
{
    current.blockIndex = current.upload->blockIndex;
    current.state = BlockState::Game;
    if (current.upload->blocks == nullptr || current.blockIndex > current.upload->lastBlock)
        return;
    const TextureBlock& block = current.upload->blocks[current.blockIndex];
    if (block.packedSize == 0 || block.packedSize > kMaxPackedBytes ||
        block.unpackedSize == 0 || block.unpackedSize > kMaxUnpackedBytes ||
        z.availIn == 0 || z.availIn > block.packedSize || z.totalIn != 0 || z.totalOut != 0)
        return;
    if (current.decompressor == nullptr)
        current.decompressor = libdeflate_alloc_decompressor();
    if (current.decompressor == nullptr || !current.unpacked.reserve(block.unpackedSize) ||
        (z.availIn != block.packedSize && !current.packed.reserve(block.packedSize)))
        return;
    current.packedSize = block.packedSize;
    current.unpackedSize = block.unpackedSize;
    current.collected = 0;
    current.position = 0;
    current.state = BlockState::Collecting;
}

// Runs the game's zlib over the whole block, into the same buffer.
[[nodiscard]] bool unpackWithGame(TextureStream* stream, const std::uint8_t* packed) noexcept
{
    ZStream& z = stream->z;
    std::uint8_t* const nextOut = z.nextOut;
    const std::uint32_t availOut = z.availOut;
    z.nextIn = packed;
    z.availIn = current.packedSize;
    z.nextOut = current.unpacked.data();
    z.availOut = current.unpackedSize;
    const bool unpacked = gameInflate(stream);
    current.unpackedSize = z.totalOut;
    z.nextOut = nextOut;
    z.availOut = availOut;
    z.totalOut = 0;
    return unpacked;
}

[[nodiscard]] bool unpackBlock(TextureStream* stream, const std::uint8_t* packed) noexcept
{
    const std::uint64_t start = ticks();
    std::size_t produced = 0;
    if (libdeflate_zlib_decompress(current.decompressor, packed, current.packedSize,
            current.unpacked.data(), current.unpackedSize, &produced) != LIBDEFLATE_SUCCESS ||
        produced != current.unpackedSize) {
        fallbackCount.fetch_add(1, std::memory_order_relaxed);
        return unpackWithGame(stream, packed);
    }
    blockTicks.fetch_add(ticks() - start, std::memory_order_relaxed);
    blockCount.fetch_add(1, std::memory_order_relaxed);
    blockBytes.fetch_add(produced, std::memory_order_relaxed);
    logTotalsIfDue();
    return true;
}

[[nodiscard]] bool copyOut(ZStream& z) noexcept
{
    const std::uint32_t remaining = current.unpackedSize - current.position;
    const std::uint32_t count = z.availOut < remaining ? z.availOut : remaining;
    if (count != 0)
        std::memcpy(z.nextOut, current.unpacked.data() + current.position, count);
    current.position += count;
    z.nextOut += count;
    z.availOut -= count;
    z.totalOut += count;
    // The game asks for more output until no input is left.
    z.availIn = current.position < current.unpackedSize ? 1 : 0;
    return count != 0 || remaining == 0;
}

bool textureInflate(void* pointer) noexcept
{
    auto* const stream = static_cast<TextureStream*>(pointer);
    if (current.upload == nullptr || current.upload->stream != stream)
        return gameInflate(stream);
    ZStream& z = stream->z;
    if (isNewBlock(z))
        beginBlock(z);
    if (current.state == BlockState::Game)
        return gameInflate(stream);
    if (current.state == BlockState::Unpacked)
        return copyOut(z);

    const std::uint32_t remaining = current.packedSize - current.collected;
    if (z.availIn == 0 || z.availIn > remaining)
        return false;
    const std::uint8_t* packed = z.nextIn;
    if (z.availIn != current.packedSize) {
        std::memcpy(current.packed.data() + current.collected, z.nextIn, z.availIn);
        packed = current.packed.data();
    }
    current.collected += z.availIn;
    z.nextIn += z.availIn;
    z.availIn = 0;
    if (current.collected != current.packedSize)
        return true;
    if (!unpackBlock(stream, packed))
        return false;
    current.state = BlockState::Unpacked;
    return copyOut(z);
}

std::uint8_t runUpload(Upload game, void* manager, void* texture, void* upload,
    std::uint64_t argument4, std::uint64_t argument5) noexcept
{
    if (!installed.load(std::memory_order_acquire) || current.upload != nullptr)
        return game(manager, texture, upload, argument4, argument5);
    current.begin(static_cast<const TextureUpload*>(upload));
    const std::uint8_t result = game(manager, texture, upload, argument4, argument5);
    current.begin(nullptr);
    return result;
}

std::uint8_t uploadTexture(void* manager, void* texture, void* upload,
    std::uint64_t argument4, std::uint64_t argument5) noexcept
{
    return runUpload(gameUpload, manager, texture, upload, argument4, argument5);
}

std::uint8_t uploadTextureSlice(void* manager, void* texture, void* upload,
    std::uint64_t argument4, std::uint64_t argument5) noexcept
{
    return runUpload(gameUploadSlice, manager, texture, upload, argument4, argument5);
}

[[nodiscard]] bool installSlot(VtableHook& hook, std::uintptr_t slotRva,
    std::uintptr_t moduleBase, std::uintptr_t expected, void* replacement) noexcept
{
    if (hook.InstallSlot(slotRva, moduleBase, replacement) != VtableHookStatus::Installed)
        return false;
    if (reinterpret_cast<std::uintptr_t>(hook.Original()) == expected)
        return true;
    (void)hook.Restore();
    return false;
}

}

bool InstallTextureStreamHook(
    const config::TextureStreamProfile& profile,
    std::uintptr_t moduleBase) noexcept
{
    if (profile.streamVtable == 0) {
        DiagnosticLog("xScal TextureStream: no texture stream records for this build; textures stay with the game's zlib");
        return false;
    }
    std::uintptr_t streamVtable{};
    std::uintptr_t inflateAddress{};
    std::uintptr_t managerVtable{};
    std::uintptr_t uploadAddress{};
    std::uintptr_t uploadSliceAddress{};
    if (!platform::ResolveRequiredRvas(moduleBase, {
            {profile.streamVtable, &streamVtable},
            {profile.inflate, &inflateAddress},
            {profile.managerVtable, &managerVtable},
            {profile.upload, &uploadAddress},
            {profile.uploadSlice, &uploadSliceAddress},
        }) ||
        !platform::AreReadableAddresses(&::VirtualQuery,
            {streamVtable + kInflateSlot, managerVtable + kUploadSlot, managerVtable + kUploadSliceSlot})) {
        DiagnosticLog("xScal TextureStream: the texture vtables are not readable; textures stay with the game's zlib");
        return false;
    }
    const auto slotValue = [](std::uintptr_t slot) {
        return *reinterpret_cast<const volatile std::uintptr_t*>(slot);
    };
    if (slotValue(streamVtable + kInflateSlot) != inflateAddress ||
        slotValue(managerVtable + kUploadSlot) != uploadAddress ||
        slotValue(managerVtable + kUploadSliceSlot) != uploadSliceAddress) {
        DiagnosticLog("xScal TextureStream: the texture vtables do not hold the game's functions; textures stay with the game's zlib");
        return false;
    }
    gameInflate = reinterpret_cast<TextureInflate>(inflateAddress);
    gameUpload = reinterpret_cast<Upload>(uploadAddress);
    gameUploadSlice = reinterpret_cast<Upload>(uploadSliceAddress);

    // Each replacement only forwards until all three are in place.
    if (!installSlot(inflateHook, profile.streamVtable + kInflateSlot, moduleBase,
            inflateAddress, reinterpret_cast<void*>(&textureInflate)) ||
        !installSlot(uploadHook, profile.managerVtable + kUploadSlot, moduleBase,
            uploadAddress, reinterpret_cast<void*>(&uploadTexture)) ||
        !installSlot(uploadSliceHook, profile.managerVtable + kUploadSliceSlot, moduleBase,
            uploadSliceAddress, reinterpret_cast<void*>(&uploadTextureSlice))) {
        (void)uploadHook.Restore();
        (void)inflateHook.Restore();
        DiagnosticLog("xScal TextureStream: replacing a vtable slot failed; textures stay with the game's zlib");
        return false;
    }
    installed.store(true, std::memory_order_release);
    DiagnosticLog("xScal TextureStream: textures are unpacked with libdeflate");
    return true;
}

void BeginTextureUploadForTest(const void* upload, TextureInflate game) noexcept
{
    gameInflate = game;
    current.begin(static_cast<const TextureUpload*>(upload));
}

bool InflateTextureForTest(void* stream) noexcept
{
    return textureInflate(stream);
}

}
