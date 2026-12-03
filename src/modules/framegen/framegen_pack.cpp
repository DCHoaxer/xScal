#include "modules/framegen/framegen_pack.hpp"

#include "platform/diagnostics.hpp"
#include "platform/win32_file.hpp"
#include "plugins/plugin_signature.hpp"

#include <Windows.h>
#include <libdeflate.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace sf::modules::framegen {
namespace {

namespace signing = sf::plugins::signing;

// Same layout as the XNXPACK1 runtime packs, under its own magic:
//   header: magic, u32 entry count, u32 reserved (0), 32-byte pack id
//   entry:  u32 path bytes, UTF-8 path with '/' separators, u64 data offset,
//           u64 stored size, u64 size, u32 method (0 stored, 1 raw deflate),
//           32-byte SHA-256 of the unpacked file
constexpr char kPackMagic[8]{'X', 'N', 'X', 'P', 'A', 'C', 'K', '2'};
constexpr std::uint32_t kMaximumEntries = 256;
constexpr std::uint32_t kMaximumPathBytes = 200;
constexpr std::uint64_t kMaximumFileSize = 512ull * 1024 * 1024;
constexpr std::uint32_t kMethodStored = 0;
constexpr std::uint32_t kMethodDeflate = 1;
constexpr wchar_t kPackName[] = L"Framegen.Pack2";
// Entry paths are relative to this folder, so the pack cannot replace
// dxgi.dll or the game's own files.
constexpr wchar_t kTargetDirectory[] = L"Data\\XSCAL\\Framegen\\";
constexpr wchar_t kStampName[] = L"pack2.id";
constexpr wchar_t kPresenterName[] = L"Fallout76_DLSSFrameGen.dll";

struct Entry {
    std::wstring path;
    std::uint64_t offset{};
    std::uint64_t storedSize{};
    std::uint64_t size{};
    std::uint32_t method{};
    signing::Hash digest{};
};

class File {
public:
    explicit File(HANDLE handle) noexcept : handle_(handle) {}
    ~File() {
        if (valid()) ::CloseHandle(handle_);
    }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    [[nodiscard]] bool valid() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }

private:
    HANDLE handle_;
};

[[nodiscard]] HANDLE OpenForRead(const std::wstring& path) noexcept {
    return ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

[[nodiscard]] bool ReadAt(HANDLE file, std::uint64_t offset, void* buffer, std::uint64_t size) noexcept {
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    if (size > MAXDWORD || !::SetFilePointerEx(file, position, nullptr, FILE_BEGIN))
        return false;
    DWORD read = 0;
    return ::ReadFile(file, buffer, static_cast<DWORD>(size), &read, nullptr) && read == size;
}

// Pack paths are relative, use '/' separators and never leave the target folder.
[[nodiscard]] bool ToWindowsPath(const char* path, std::uint32_t bytes, std::wstring& result) {
    if (bytes == 0 || path[0] == '/')
        return false;
    for (std::uint32_t index = 0; index < bytes; ++index) {
        const char value = path[index];
        if (value == '\\' || value == ':' || value == '\0')
            return false;
    }
    const int length = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path,
        static_cast<int>(bytes), nullptr, 0);
    if (length <= 0)
        return false;
    result.assign(static_cast<std::size_t>(length), L'\0');
    (void)::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, static_cast<int>(bytes),
        result.data(), length);
    for (wchar_t& value : result) {
        if (value == L'/')
            value = L'\\';
    }
    std::size_t start = 0;
    while (start <= result.size()) {
        const std::size_t end = result.find(L'\\', start);
        const std::wstring_view part(result.data() + start,
            (end == std::wstring::npos ? result.size() : end) - start);
        if (part.empty() || part == L"." || part == L"..")
            return false;
        if (end == std::wstring::npos)
            break;
        start = end + 1;
    }
    return true;
}

[[nodiscard]] bool ReadIndex(HANDLE file, signing::Hash& packId, std::vector<Entry>& entries) {
    LARGE_INTEGER fileSize{};
    if (!::GetFileSizeEx(file, &fileSize))
        return false;
    char magic[sizeof(kPackMagic)]{};
    std::uint32_t counts[2]{};
    if (!ReadAt(file, 0, magic, sizeof(magic)) ||
        std::memcmp(magic, kPackMagic, sizeof(magic)) != 0 ||
        !ReadAt(file, sizeof(magic), counts, sizeof(counts)) ||
        counts[0] == 0 || counts[0] > kMaximumEntries || counts[1] != 0 ||
        !ReadAt(file, sizeof(magic) + sizeof(counts), packId.data(), packId.size()))
        return false;
    std::uint64_t position = sizeof(magic) + sizeof(counts) + packId.size();
    const auto total = static_cast<std::uint64_t>(fileSize.QuadPart);
    entries.resize(counts[0]);
    for (Entry& entry : entries) {
        std::uint32_t pathBytes = 0;
        char path[kMaximumPathBytes]{};
        std::uint64_t sizes[3]{};
        if (!ReadAt(file, position, &pathBytes, sizeof(pathBytes)) ||
            pathBytes > kMaximumPathBytes ||
            !ReadAt(file, position + 4, path, pathBytes) ||
            !ReadAt(file, position + 4 + pathBytes, sizes, sizeof(sizes)) ||
            !ReadAt(file, position + 4 + pathBytes + sizeof(sizes), &entry.method, sizeof(entry.method)) ||
            !ReadAt(file, position + 4 + pathBytes + sizeof(sizes) + 4, entry.digest.data(), entry.digest.size()) ||
            !ToWindowsPath(path, pathBytes, entry.path))
            return false;
        position += 4 + pathBytes + sizeof(sizes) + 4 + entry.digest.size();
        entry.offset = sizes[0];
        entry.storedSize = sizes[1];
        entry.size = sizes[2];
        if (entry.size > kMaximumFileSize || entry.storedSize > kMaximumFileSize ||
            entry.offset > total || entry.storedSize > total - entry.offset ||
            (entry.method != kMethodStored && entry.method != kMethodDeflate) ||
            (entry.method == kMethodStored && entry.storedSize != entry.size))
            return false;
    }
    return true;
}

[[nodiscard]] std::string HexDigest(const signing::Hash& digest) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string text;
    text.reserve(digest.size() * 2);
    for (const std::uint8_t value : digest) {
        text.push_back(kDigits[value >> 4]);
        text.push_back(kDigits[value & 0xF]);
    }
    return text;
}

[[nodiscard]] bool IsExtractedFrom(const std::wstring& stampPath, const signing::Hash& packId) {
    const File stamp(OpenForRead(stampPath));
    char text[64]{};
    return stamp.valid() && ReadAt(stamp.get(), 0, text, sizeof(text)) &&
        HexDigest(packId).compare(0, sizeof(text), text, sizeof(text)) == 0;
}

[[nodiscard]] bool FileExists(const std::wstring& path) noexcept {
    const DWORD attributes = ::GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// True when the file on disk already has the entry's size and SHA-256, so a
// changed pack does not rewrite the files it shares with the previous one.
[[nodiscard]] bool FileMatches(const std::wstring& path, const Entry& entry) noexcept {
    const File file(OpenForRead(path));
    if (!file.valid())
        return false;
    std::uint64_t size = 0;
    signing::Hash digest{};
    return signing::HashFile(file.get(), size, digest) >= 0 &&
        size == entry.size && digest == entry.digest;
}

[[nodiscard]] bool CreateParents(const std::wstring& path) noexcept {
    for (std::size_t separator = path.find(L'\\', 3); separator != std::wstring::npos;
         separator = path.find(L'\\', separator + 1)) {
        const std::wstring parent = path.substr(0, separator);
        if (!::CreateDirectoryW(parent.c_str(), nullptr) && ::GetLastError() != ERROR_ALREADY_EXISTS)
            return false;
    }
    return true;
}

[[nodiscard]] bool WriteWholeFile(const std::wstring& path, const void* data, std::uint64_t size) noexcept {
    if (size > MAXDWORD)
        return false;
    const File file(::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr));
    DWORD written = 0;
    return file.valid() &&
        ::WriteFile(file.get(), data, static_cast<DWORD>(size), &written, nullptr) && written == size;
}

// Returns the failed step, or nullptr when the file was written.
[[nodiscard]] const char* ExtractEntry(HANDLE pack, const Entry& entry, const std::wstring& path,
    libdeflate_decompressor* decompressor) {
    std::vector<std::uint8_t> stored(static_cast<std::size_t>(entry.storedSize));
    if (!ReadAt(pack, entry.offset, stored.data(), entry.storedSize))
        return "reading packed data";
    std::vector<std::uint8_t> unpacked;
    if (entry.method == kMethodDeflate) {
        unpacked.resize(static_cast<std::size_t>(entry.size));
        std::size_t length = 0;
        if (libdeflate_deflate_decompress(decompressor, stored.data(), stored.size(),
                unpacked.data(), unpacked.size(), &length) != LIBDEFLATE_SUCCESS ||
            length != entry.size)
            return "inflating";
    } else {
        unpacked = std::move(stored);
    }
    signing::Hash digest{};
    if (signing::HashBytes(unpacked.data(), unpacked.size(), digest) < 0 || digest != entry.digest)
        return "checking the SHA-256";
    // Written under a temporary name and renamed, so an interrupted extraction
    // never leaves a partial file that the next start would treat as present.
    const std::wstring partial = path + L".partial";
    if (!CreateParents(path) || !WriteWholeFile(partial, unpacked.data(), unpacked.size()) ||
        !::MoveFileExW(partial.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD error = ::GetLastError();
        (void)::DeleteFileW(partial.c_str());
        ::SetLastError(error);
        return "writing";
    }
    return nullptr;
}

// Returns false when the pack cannot be opened or its index is invalid.
bool ExtractFiles(const std::wstring& packPath, const std::wstring& target) {
    const File pack(OpenForRead(packPath));
    if (!pack.valid()) {
        DiagnosticLogFormatImmediate("xScal Frame Generation: could not open Framegen.Pack2 (%lu)",
            ::GetLastError());
        return false;
    }
    signing::Hash packId{};
    std::vector<Entry> entries;
    if (!ReadIndex(pack.get(), packId, entries)) {
        DiagnosticLogImmediate("xScal Frame Generation: Framegen.Pack2 has no valid Pack2 index");
        return false;
    }
    // While the folder holds this pack's files, a file that already exists is
    // kept, so a runtime the user replaced (for example a newer
    // nvngx_dlss.dll) stays until an update ships different files. A file that
    // cannot be written (for example one locked by an antivirus scan) is
    // skipped, so the files after it still arrive.
    const std::wstring stampPath = target + kStampName;
    const bool packChanged = !IsExtractedFrom(stampPath, packId);
    libdeflate_decompressor* const decompressor = libdeflate_alloc_decompressor();
    if (decompressor == nullptr) {
        DiagnosticLogImmediate("xScal Frame Generation: could not allocate a decompressor");
        return false;
    }
    std::uint32_t extracted = 0;
    bool failed = false;
    try {
        for (const Entry& entry : entries) {
            const std::wstring path = target + entry.path;
            if (FileExists(path) && (!packChanged || FileMatches(path, entry)))
                continue;
            if (const char* step = ExtractEntry(pack.get(), entry, path, decompressor)) {
                failed = true;
                DiagnosticLogFormatImmediate("xScal Frame Generation: %s %ls failed (%lu)",
                    step, entry.path.c_str(), ::GetLastError());
                continue;
            }
            ++extracted;
        }
    } catch (...) {
        libdeflate_free_decompressor(decompressor);
        throw;
    }
    libdeflate_free_decompressor(decompressor);
    if (extracted != 0)
        DiagnosticLogFormatImmediate("xScal Frame Generation: extracted %u of %zu files from Framegen.Pack2",
            extracted, entries.size());
    // Without the id the next start compares the files again, so a file that
    // could not be written is retried.
    if (packChanged && !failed) {
        const std::string id = HexDigest(packId);
        if (!WriteWholeFile(stampPath, id.data(), id.size()))
            DiagnosticLogFormatImmediate("xScal Frame Generation: writing pack2.id failed (%lu)",
                ::GetLastError());
    }
    return true;
}

[[nodiscard]] bool ResolvePackPath(platform::ExecutableRelativePath& path) noexcept {
    return platform::ResolveExecutableRelativePath(kPackName, path);
}

}

bool PackExists() noexcept {
    platform::ExecutableRelativePath path;
    if (!ResolvePackPath(path)) return false;
    const DWORD attributes = ::GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring ExtractPack() noexcept {
    if (!PackExists()) return {};
    platform::ExecutableRelativePath packPath;
    if (!ResolvePackPath(packPath)) return {};
    try {
        constexpr std::size_t kPackNameLength = sizeof(kPackName) / sizeof(wchar_t) - 1;
        const std::wstring packFile(packPath.c_str(), packPath.length);
        const std::wstring target =
            packFile.substr(0, packFile.size() - kPackNameLength) + kTargetDirectory;
        if (!CreateParents(target + kStampName)) {
            DiagnosticLogFormatImmediate("xScal Frame Generation: could not create %ls (%lu)",
                target.c_str(), ::GetLastError());
            return {};
        }
        if (!ExtractFiles(packFile, target)) return {};
        std::wstring presenter = target + kPresenterName;
        if (!FileExists(presenter)) {
            DiagnosticLogImmediate(
                "xScal Frame Generation: Framegen.Pack2 did not provide the presenter DLL");
            return {};
        }
        return presenter;
    } catch (const std::bad_alloc&) {
        DiagnosticLogImmediate("xScal Frame Generation: extraction stopped, out of memory");
        return {};
    }
}

}
