#include "modules/core/ba2_mod_list.hpp"

#include "common/crc32_table.hpp"
#include <Windows.h>
#include <libdeflate.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>

namespace sf::modules::ba2 {
namespace {

constexpr std::size_t kHeaderSize = 24;
// A larger count comes from a damaged header and would make the table allocation huge.
constexpr std::uint32_t kMaxFiles = 4u * 1024u * 1024u;

constexpr char kArchiveSection[] = "Archive";
constexpr char kArchiveListKey[] = "sResourceArchive2List";

[[nodiscard]] std::uint16_t ReadLe16(const std::uint8_t* p) noexcept {
    std::uint16_t value;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

[[nodiscard]] std::uint32_t ReadLe32(const std::uint8_t* p) noexcept {
    std::uint32_t value;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

[[nodiscard]] std::uint64_t ReadLe64(const std::uint8_t* p) noexcept {
    std::uint64_t value;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

[[nodiscard]] char LowerAscii(char c) noexcept {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] bool EqualsNoCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (LowerAscii(a[i]) != LowerAscii(b[i]))
            return false;
    }
    return true;
}

[[nodiscard]] std::string_view Trim(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    return text;
}

struct Line final {
    std::size_t start{};
    // End of the text before the line break.
    std::size_t contentEnd{};
    // Start of the next line.
    std::size_t end{};
};

[[nodiscard]] std::vector<Line> SplitLines(std::string_view text) {
    std::vector<Line> lines;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t newline = text.find('\n', start);
        Line line;
        line.start = start;
        line.end = newline == std::string_view::npos ? text.size() : newline + 1;
        line.contentEnd = newline == std::string_view::npos ? text.size() : newline;
        if (line.contentEnd > start && text[line.contentEnd - 1] == '\r')
            --line.contentEnd;
        lines.push_back(line);
        start = line.end;
    }
    return lines;
}

// The section name of a "[name]" line, or no value.
[[nodiscard]] bool ReadSectionName(std::string_view line, std::string_view& name) noexcept {
    line = Trim(line);
    if (line.size() < 2 || line.front() != '[')
        return false;
    const std::size_t close = line.find(']');
    if (close == std::string_view::npos)
        return false;
    name = Trim(line.substr(1, close - 1));
    return true;
}

// The value of a "key = value" line when its key matches.
[[nodiscard]] bool ReadKeyValue(std::string_view line, std::string_view key, std::size_t& valueStart) noexcept {
    const std::size_t equals = line.find('=');
    if (equals == std::string_view::npos)
        return false;
    if (!EqualsNoCase(Trim(line.substr(0, equals)), key))
        return false;
    valueStart = equals + 1;
    return true;
}

struct ListLocation final {
    bool sectionFound{};
    bool keyFound{};
    // The key's line, when keyFound.
    Line keyLine;
    std::size_t valueStart{};
    // Where a new key line goes: after the last non-empty line of the section.
    std::size_t sectionInsert{};
};

[[nodiscard]] ListLocation FindArchiveList(std::string_view text, const std::vector<Line>& lines) {
    ListLocation location;
    bool inSection = false;
    for (const Line& line : lines) {
        const std::string_view content = text.substr(line.start, line.contentEnd - line.start);
        std::string_view section;
        if (ReadSectionName(content, section)) {
            if (location.sectionFound && inSection)
                break;
            inSection = EqualsNoCase(section, kArchiveSection);
            if (inSection) {
                location.sectionFound = true;
                location.sectionInsert = line.end;
            }
            continue;
        }
        if (!inSection)
            continue;
        std::size_t valueStart = 0;
        if (ReadKeyValue(content, kArchiveListKey, valueStart)) {
            location.keyFound = true;
            location.keyLine = line;
            location.valueStart = line.start + valueStart;
            return location;
        }
        if (!Trim(content).empty())
            location.sectionInsert = line.end;
    }
    return location;
}

[[nodiscard]] std::string_view LineEnding(std::string_view text) noexcept {
    std::size_t crlf = 0;
    std::size_t lf = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\n')
            continue;
        if (i > 0 && text[i - 1] == '\r')
            ++crlf;
        else
            ++lf;
    }
    return lf > crlf ? std::string_view("\n") : std::string_view("\r\n");
}

[[nodiscard]] char MapPathByte(char c) noexcept {
    if (c == '/')
        return '\\';
    return LowerAscii(c);
}

// The game's CRC (0x142B1CE50): seed 0, no final inversion, over mapped bytes, stopping at a byte
// that maps to 0.
[[nodiscard]] std::uint32_t HashPathPart(std::string_view part) noexcept {
    std::uint32_t crc = 0;
    for (const char c : part) {
        const char mapped = MapPathByte(c);
        if (mapped == 0)
            break;
        crc = (crc >> 8) ^ sf::kCrc32Table[(crc ^ static_cast<std::uint32_t>(static_cast<std::int32_t>(mapped))) & 0xFF];
    }
    return crc;
}

[[nodiscard]] std::string JoinNames(const std::vector<std::string>& names) {
    std::string value;
    for (const std::string& name : names) {
        if (!value.empty())
            value += ", ";
        value += name;
    }
    return value;
}

}  // namespace

bool ParseArchiveTable(const ReadAt& read, std::uint64_t fileSize, ArchiveTable& table) {
    table = {};
    std::uint8_t header[kHeaderSize];
    if (fileSize < kHeaderSize || !read(0, header, sizeof(header)) || std::memcmp(header, "BTDX", 4) != 0 ||
        ReadLe32(header + 4) != 1)
        return false;
    if (std::memcmp(header + 8, "GNRL", 4) == 0)
        table.format = ArchiveFormat::General;
    else if (std::memcmp(header + 8, "DX10", 4) == 0)
        table.format = ArchiveFormat::Textures;
    else
        return false;
    const std::uint32_t fileCount = ReadLe32(header + 12);
    if (fileCount > kMaxFiles)
        return false;
    const std::uint64_t nameTableOffset = ReadLe64(header + 16);
    table.nameTableOffset = nameTableOffset < fileSize ? nameTableOffset : 0;

    table.keys.reserve(fileCount);
    table.starts.reserve(static_cast<std::size_t>(fileCount) + 1);
    if (table.format == ArchiveFormat::General) {
        const std::uint64_t tableSize = static_cast<std::uint64_t>(fileCount) * kGeneralRecordSize;
        if (kHeaderSize + tableSize > fileSize)
            return false;
        table.records.resize(static_cast<std::size_t>(tableSize));
        if (tableSize != 0 && !read(kHeaderSize, table.records.data(), table.records.size()))
            return false;
        for (std::uint32_t i = 0; i < fileCount; ++i) {
            const std::uint8_t* const record = table.records.data() + std::size_t{i} * kGeneralRecordSize;
            table.keys.push_back(FileKey{ReadLe32(record), ReadLe32(record + 4), ReadLe32(record + 8)});
            table.starts.push_back(std::size_t{i} * kGeneralRecordSize);
        }
        table.starts.push_back(table.records.size());
        return true;
    }

    // A DX10 record is a texture header followed by as many chunk records as the header says,
    // so the table is walked record by record.
    std::uint64_t position = kHeaderSize;
    for (std::uint32_t i = 0; i < fileCount; ++i) {
        std::uint8_t textureHeader[kTextureHeaderSize];
        if (position + kTextureHeaderSize > fileSize || !read(position, textureHeader, sizeof(textureHeader)))
            return false;
        const std::size_t chunkCount = textureHeader[13];
        if (ReadLe16(textureHeader + 14) != kTextureChunkSize)
            return false;
        const std::size_t size = kTextureHeaderSize + chunkCount * kTextureChunkSize;
        if (position + size > fileSize)
            return false;
        const std::size_t start = table.records.size();
        table.records.resize(start + size);
        std::memcpy(table.records.data() + start, textureHeader, sizeof(textureHeader));
        if (chunkCount != 0 &&
            !read(position + kTextureHeaderSize, table.records.data() + start + kTextureHeaderSize,
                chunkCount * kTextureChunkSize))
            return false;
        table.keys.push_back(FileKey{ReadLe32(textureHeader), ReadLe32(textureHeader + 4), ReadLe32(textureHeader + 8)});
        table.starts.push_back(start);
        position += size;
    }
    table.starts.push_back(table.records.size());
    return true;
}

bool ReadArchiveTable(const std::wstring& path, ArchiveTable& table) noexcept {
    try {
        const HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
            FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return false;
        LARGE_INTEGER size{};
        bool read = false;
        if (::GetFileSizeEx(file, &size)) {
            // DX10 tables are read texture by texture; a small read buffer keeps that from
            // turning into one system call per header.
            std::vector<std::uint8_t> buffer;
            std::uint64_t bufferStart = 0;
            const auto readAt = [&](std::uint64_t offset, void* out, std::size_t length) {
                constexpr std::size_t kBufferSize = 1u << 20;
                if (offset >= bufferStart && offset + length <= bufferStart + buffer.size()) {
                    std::memcpy(out, buffer.data() + (offset - bufferStart), length);
                    return true;
                }
                buffer.resize(std::max(kBufferSize, length));
                LARGE_INTEGER position{};
                position.QuadPart = static_cast<LONGLONG>(offset);
                if (!::SetFilePointerEx(file, position, nullptr, FILE_BEGIN))
                    return false;
                std::size_t filled = 0;
                while (filled < buffer.size()) {
                    DWORD got = 0;
                    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(buffer.size() - filled, 1u << 24));
                    if (!::ReadFile(file, buffer.data() + filled, want, &got, nullptr))
                        return false;
                    if (got == 0)
                        break;
                    filled += got;
                }
                buffer.resize(filled);
                bufferStart = offset;
                if (filled < length)
                    return false;
                std::memcpy(out, buffer.data(), length);
                return true;
            };
            read = ParseArchiveTable(readAt, static_cast<std::uint64_t>(size.QuadPart), table);
        }
        ::CloseHandle(file);
        return read;
    } catch (...) {
        table = {};
        return false;
    }
}

bool ReadArchiveFileNames(const std::wstring& path, std::uint64_t nameTableOffset,
    const std::vector<std::uint32_t>& indices, std::vector<std::string>& names) noexcept {
    try {
        names.clear();
        if (indices.empty())
            return true;
        if (nameTableOffset == 0)
            return false;
        const HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
            FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return false;
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(nameTableOffset);
        bool read = ::SetFilePointerEx(file, position, nullptr, FILE_BEGIN) != 0;
        // The table is read front to back in blocks; a name may span two blocks.
        std::vector<std::uint8_t> block;
        std::size_t used = 0;
        const auto take = [&](std::uint8_t* out, std::size_t length) {
            while (length > 0) {
                if (used == block.size()) {
                    block.resize(1u << 20);
                    DWORD got = 0;
                    if (!::ReadFile(file, block.data(), static_cast<DWORD>(block.size()), &got, nullptr) || got == 0)
                        return false;
                    block.resize(got);
                    used = 0;
                }
                const std::size_t part = std::min(length, block.size() - used);
                if (out != nullptr) {
                    std::memcpy(out, block.data() + used, part);
                    out += part;
                }
                used += part;
                length -= part;
            }
            return true;
        };
        std::uint32_t fileIndex = 0;
        for (std::size_t next = 0; read && next < indices.size(); ++fileIndex) {
            std::uint8_t lengthBytes[2];
            if (!take(lengthBytes, sizeof(lengthBytes))) {
                read = false;
                break;
            }
            const std::size_t length = ReadLe16(lengthBytes);
            if (fileIndex != indices[next]) {
                read = take(nullptr, length);
                continue;
            }
            std::string name(length, '\0');
            read = take(reinterpret_cast<std::uint8_t*>(name.data()), length);
            names.push_back(std::move(name));
            ++next;
        }
        ::CloseHandle(file);
        if (!read)
            names.clear();
        return read;
    } catch (...) {
        names.clear();
        return false;
    }
}

bool ReadArchiveFile(const std::wstring& path, const ArchiveTable& table, std::size_t index,
    std::size_t maximumSize, std::string& contents) noexcept {
    try {
        contents.clear();
        if (table.format != ArchiveFormat::General || index >= table.keys.size())
            return false;
        const std::uint8_t* const record = table.record(index);
        const std::uint64_t offset = ReadLe64(record + 16);
        const std::size_t packedSize = ReadLe32(record + 24);
        const std::size_t size = ReadLe32(record + 28);
        // packedSize is 0 when it's stored unpacked
        const std::size_t storedSize = packedSize != 0 ? packedSize : size;
        if (size > maximumSize || storedSize > maximumSize)
            return false;
        const HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
            FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return false;
        const std::unique_ptr<void, decltype(&::CloseHandle)> closeFile{file, &::CloseHandle};
        std::string stored(storedSize, '\0');
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        DWORD got = 0;
        if (!::SetFilePointerEx(file, position, nullptr, FILE_BEGIN) ||
            !::ReadFile(file, stored.data(), static_cast<DWORD>(storedSize), &got, nullptr) || got != storedSize)
            return false;
        if (packedSize == 0) {
            contents = std::move(stored);
            return true;
        }
        const std::unique_ptr<libdeflate_decompressor, decltype(&::libdeflate_free_decompressor)> decompressor{
            ::libdeflate_alloc_decompressor(), &::libdeflate_free_decompressor};
        std::string unpacked(size, '\0');
        if (!decompressor || ::libdeflate_zlib_decompress(decompressor.get(), stored.data(), stored.size(),
                unpacked.data(), unpacked.size(), nullptr) != LIBDEFLATE_SUCCESS)
            return false;
        contents = std::move(unpacked);
        return true;
    } catch (...) {
        contents.clear();
        return false;
    }
}

FileKey ComputePathKey(std::string_view path) noexcept {
    // Same split as 0x1433746F0: the last separator and the last '.' of the whole path.
    std::size_t separator = std::string_view::npos;
    std::size_t dot = std::string_view::npos;
    for (std::size_t i = 0; i < path.size() && path[i] != 0; ++i) {
        if (path[i] == '.')
            dot = i;
        else if (path[i] == '/' || path[i] == '\\')
            separator = i;
    }
    const std::size_t end = std::min(path.size(), path.find('\0'));
    FileKey key;
    std::size_t nameStart = 0;
    if (separator != std::string_view::npos) {
        key.directoryHash = HashPathPart(path.substr(0, separator));
        nameStart = separator + 1;
    }
    if (nameStart < end && path[nameStart] != '.') {
        const std::size_t nameEnd = dot != std::string_view::npos && dot > nameStart ? dot : end;
        key.nameHash = HashPathPart(path.substr(nameStart, nameEnd - nameStart));
    }
    // The extension starts at the last '.' even when that lies in the directory part, as in the
    // game's function.
    if (dot != std::string_view::npos) {
        std::uint32_t extension = 0;
        for (std::size_t i = 1; i <= 4 && dot + i < end; ++i)
            extension |= static_cast<std::uint32_t>(static_cast<std::int32_t>(MapPathByte(path[dot + i]))) << ((i - 1) * 8);
        key.extension = extension;
    }
    return key;
}

std::vector<std::string> ReadArchiveList(std::string_view iniText) {
    const std::vector<Line> lines = SplitLines(iniText);
    const ListLocation location = FindArchiveList(iniText, lines);
    std::vector<std::string> names;
    if (!location.keyFound)
        return names;
    std::string_view value =
        iniText.substr(location.valueStart, location.keyLine.contentEnd - location.valueStart);
    while (!value.empty()) {
        const std::size_t comma = value.find(',');
        const std::string_view entry = Trim(value.substr(0, comma));
        if (!entry.empty())
            names.emplace_back(entry);
        if (comma == std::string_view::npos)
            break;
        value.remove_prefix(comma + 1);
    }
    return names;
}

bool HasArchiveList(std::string_view iniText) {
    return FindArchiveList(iniText, SplitLines(iniText)).keyFound;
}

std::vector<std::string> ReadOtherArchiveLists(std::string_view iniText) {
    std::vector<std::string> names;
    bool inSection = false;
    for (const Line& line : SplitLines(iniText)) {
        const std::string_view content = iniText.substr(line.start, line.contentEnd - line.start);
        std::string_view section;
        if (ReadSectionName(content, section)) {
            inSection = EqualsNoCase(section, kArchiveSection);
            continue;
        }
        const std::size_t equals = content.find('=');
        if (!inSection || equals == std::string_view::npos)
            continue;
        const std::string_view key = Trim(content.substr(0, equals));
        if (EqualsNoCase(key, kArchiveListKey))
            continue;
        std::string_view value = content.substr(equals + 1);
        while (!value.empty()) {
            const std::size_t comma = value.find(',');
            const std::string_view entry = Trim(value.substr(0, comma));
            constexpr std::string_view kExtension = ".ba2";
            if (entry.size() > kExtension.size() &&
                EqualsNoCase(entry.substr(entry.size() - kExtension.size()), kExtension))
                names.emplace_back(entry);
            if (comma == std::string_view::npos)
                break;
            value.remove_prefix(comma + 1);
        }
    }
    return names;
}

std::string ReplaceArchiveList(std::string_view iniText, const std::vector<std::string>& names) {
    const std::vector<Line> lines = SplitLines(iniText);
    const ListLocation location = FindArchiveList(iniText, lines);
    const std::string value = JoinNames(names);
    std::string text;
    if (location.keyFound) {
        // Keep the spacing after "=" the line already has.
        std::size_t valueStart = location.valueStart;
        while (valueStart < location.keyLine.contentEnd && (iniText[valueStart] == ' ' || iniText[valueStart] == '\t'))
            ++valueStart;
        text.append(iniText.substr(0, valueStart));
        text += value;
        text.append(iniText.substr(location.keyLine.contentEnd));
        return text;
    }
    const std::string_view ending = LineEnding(iniText);
    const std::string keyLine = std::string(kArchiveListKey) + "=" + value + std::string(ending);
    if (location.sectionFound) {
        std::size_t insert = location.sectionInsert;
        text.append(iniText.substr(0, insert));
        // The section's last line may lack a line break at the end of the file.
        if (insert > 0 && iniText[insert - 1] != '\n')
            text += ending;
        text += keyLine;
        text.append(iniText.substr(insert));
        return text;
    }
    text.append(iniText);
    if (!text.empty() && text.back() != '\n')
        text += ending;
    text += "[";
    text += kArchiveSection;
    text += "]";
    text += ending;
    text += keyLine;
    return text;
}

bool SameArchiveName(std::string_view a, std::string_view b) noexcept {
    return EqualsNoCase(Trim(a), Trim(b));
}

bool IsGameArchive(std::string_view name) noexcept {
    constexpr std::string_view kPrefix = "seventysix";
    name = Trim(name);
    return name.size() >= kPrefix.size() && EqualsNoCase(name.substr(0, kPrefix.size()), kPrefix);
}

}  // namespace sf::modules::ba2
