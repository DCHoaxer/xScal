#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

// BA2 file tables and the sResourceArchive2List line of Fallout76Custom.ini, for the BA2 Mods
// page of the performance panel. See RE/ba2_runtime_archives.md.
namespace sf::modules::ba2 {

// The 12 bytes that identify a file in the game's archive indexes: the first 12 bytes of its
// record in the BA2 file table.
struct FileKey final {
    std::uint32_t nameHash{};
    std::uint32_t extension{};
    std::uint32_t directoryHash{};

    auto operator<=>(const FileKey&) const = default;
};

enum class ArchiveFormat {
    General,
    Textures,
};

inline constexpr std::size_t kGeneralRecordSize = 36;
inline constexpr std::size_t kTextureHeaderSize = 24;
inline constexpr std::size_t kTextureChunkSize = 24;

// The file table of one BA2. Each file's bytes are its record exactly as stored in the archive:
// a 36-byte record for a GNRL archive, or a 24-byte texture header followed by its 24-byte chunk
// records for a DX10 archive.
struct ArchiveTable final {
    ArchiveFormat format{};
    std::vector<FileKey> keys;
    std::vector<std::uint8_t> records;
    // keys.size() + 1 offsets into records; file i is records[starts[i] .. starts[i + 1]).
    std::vector<std::size_t> starts;
    // Start of the name table in the file, 0 when the archive has none.
    std::uint64_t nameTableOffset{};

    [[nodiscard]] const std::uint8_t* record(std::size_t file) const noexcept {
        return records.data() + starts[file];
    }
    [[nodiscard]] std::size_t recordSize(std::size_t file) const noexcept {
        return starts[file + 1] - starts[file];
    }
};

// Reads size bytes at offset; false when the file is shorter or the read fails.
using ReadAt = std::function<bool(std::uint64_t offset, void* buffer, std::size_t size)>;

// Reads the header and file table of a version 1 BA2 (BTDX, GNRL or DX10). The name table and
// file data are not read.
[[nodiscard]] bool ParseArchiveTable(const ReadAt& read, std::uint64_t fileSize, ArchiveTable& table);
[[nodiscard]] bool ReadArchiveTable(const std::wstring& path, ArchiveTable& table) noexcept;

// Reads the names of the files at the given indices (ascending) from the name table that starts
// at nameTableOffset. Each name is a 16-bit length followed by that many bytes, in file order.
// names gets one entry per index; false when the table ends early.
[[nodiscard]] bool ReadArchiveFileNames(const std::wstring& path, std::uint64_t nameTableOffset,
    const std::vector<std::uint32_t>& indices, std::vector<std::string>& names) noexcept;

[[nodiscard]] bool ReadArchiveFile(const std::wstring& path, const ArchiveTable& table, std::size_t index,
    std::size_t maximumSize, std::string& contents) noexcept;

// The key the game gives a path (RE/ba2_runtime_archives.md): bytes are mapped A-Z to a-z and
// '/' to '\'; the directory (before the last separator), the name (up to the last '.') and the
// first four bytes of the extension are hashed separately. The archive slots of both indexes are
// identified by the key of the archive name as it was registered, and BA2 file records carry the
// key of the file's path.
[[nodiscard]] FileKey ComputePathKey(std::string_view path) noexcept;

// The entries of sResourceArchive2List in the [Archive] section, trimmed, empty entries dropped.
// Section and key names are compared without case; the first matching line is used.
[[nodiscard]] std::vector<std::string> ReadArchiveList(std::string_view iniText);

// True when the [Archive] section has a sResourceArchive2List line, even an empty one.
[[nodiscard]] bool HasArchiveList(std::string_view iniText);

// The entries of every other key of the [Archive] section whose value lists archives
// (sResourceIndexFileList, sResourceStartUpArchiveList, ...). Those archives are loaded by the
// game whatever the panel does.
[[nodiscard]] std::vector<std::string> ReadOtherArchiveLists(std::string_view iniText);

// The INI text with the value of sResourceArchive2List replaced by names joined with ", ". Every
// other line stays as it is. A missing key is added at the end of the [Archive] section and a
// missing section at the end of the text, with the line ending the text uses (CRLF when it has
// none).
[[nodiscard]] std::string ReplaceArchiveList(std::string_view iniText, const std::vector<std::string>& names);

// Archive names are compared without ASCII case.
[[nodiscard]] bool SameArchiveName(std::string_view a, std::string_view b) noexcept;

// Names starting with "SeventySix" are the game's own archives.
[[nodiscard]] bool IsGameArchive(std::string_view name) noexcept;

}  // namespace sf::modules::ba2
