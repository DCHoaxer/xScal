#include "plugins/pe_file.hpp"

#include <algorithm>
#include <cstring>

namespace sf::plugins {

MappedFile::MappedFile(HANDLE file) noexcept {
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(file, &size) || size.QuadPart <= 0) return;
    const HANDLE mapping = ::CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (mapping == nullptr) return;
    // The view keeps the mapping alive after the handle is closed.
    const void* const view = ::MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    (void)::CloseHandle(mapping);
    if (view != nullptr)
        bytes_ = {static_cast<const std::uint8_t*>(view), static_cast<std::size_t>(size.QuadPart)};
}

MappedFile::~MappedFile() {
    if (!bytes_.empty()) (void)::UnmapViewOfFile(bytes_.data());
}

bool PeFile::Parse(std::span<const std::uint8_t> bytes) noexcept {
    constexpr WORD kMaximumSections = 96;
    constexpr std::size_t kOptionalHeaderOffset = sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER);

    *this = {};
    IMAGE_DOS_HEADER dosHeader{};
    if (bytes.size() < sizeof(dosHeader)) return false;
    std::memcpy(&dosHeader, bytes.data(), sizeof(dosHeader));
    if (dosHeader.e_magic != IMAGE_DOS_SIGNATURE || dosHeader.e_lfanew <= 0) return false;
    const auto ntOffset = static_cast<std::size_t>(dosHeader.e_lfanew);
    if (ntOffset > bytes.size() || bytes.size() - ntOffset < sizeof(IMAGE_NT_HEADERS64)) return false;
    IMAGE_NT_HEADERS64 ntHeaders{};
    std::memcpy(&ntHeaders, bytes.data() + ntOffset, sizeof(ntHeaders));
    const WORD optionalSize = ntHeaders.FileHeader.SizeOfOptionalHeader;
    const WORD sectionCount = ntHeaders.FileHeader.NumberOfSections;
    if (ntHeaders.Signature != IMAGE_NT_SIGNATURE ||
        ntHeaders.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        optionalSize < offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory) ||
        sectionCount == 0 || sectionCount > kMaximumSections) {
        return false;
    }
    const std::size_t sectionsOffset = ntOffset + kOptionalHeaderOffset + optionalSize;
    if (sectionsOffset > bytes.size() ||
        bytes.size() - sectionsOffset < sectionCount * sizeof(IMAGE_SECTION_HEADER)) {
        return false;
    }
    bytes_ = bytes;
    optional_ = ntHeaders.OptionalHeader;
    // Directories past the end of a short optional header are section headers.
    const std::size_t directories =
        (optionalSize - offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory)) / sizeof(IMAGE_DATA_DIRECTORY);
    optional_.NumberOfRvaAndSizes = static_cast<DWORD>((std::min)({
        static_cast<std::size_t>(optional_.NumberOfRvaAndSizes), directories,
        std::size_t{IMAGE_NUMBEROF_DIRECTORY_ENTRIES}}));
    sectionsOffset_ = sectionsOffset;
    sectionCount_ = sectionCount;
    return true;
}

IMAGE_SECTION_HEADER PeFile::Section(WORD index) const noexcept {
    IMAGE_SECTION_HEADER section{};
    std::memcpy(&section, bytes_.data() + sectionsOffset_ + index * sizeof(section), sizeof(section));
    return section;
}

IMAGE_DATA_DIRECTORY PeFile::Directory(std::size_t index) const noexcept {
    return index < optional_.NumberOfRvaAndSizes ? optional_.DataDirectory[index] : IMAGE_DATA_DIRECTORY{};
}

std::span<const std::uint8_t> PeFile::DataAt(DWORD rva) const noexcept {
    for (WORD index = 0; index < sectionCount_; ++index) {
        const IMAGE_SECTION_HEADER section = Section(index);
        if (rva < section.VirtualAddress || rva - section.VirtualAddress >= section.SizeOfRawData) continue;
        const std::uint64_t start = std::uint64_t{section.PointerToRawData} + (rva - section.VirtualAddress);
        const std::uint64_t end = (std::min)(
            std::uint64_t{section.PointerToRawData} + section.SizeOfRawData, std::uint64_t{bytes_.size()});
        if (start >= end) return {};
        return bytes_.subspan(static_cast<std::size_t>(start), static_cast<std::size_t>(end - start));
    }
    return {};
}

bool PeFile::Read(DWORD rva, void* target, std::size_t size) const noexcept {
    const auto data = DataAt(rva);
    if (data.size() < size) return false;
    std::memcpy(target, data.data(), size);
    return true;
}

bool PeFile::ReadText(
    DWORD rva, std::size_t maximumLength, std::string_view& text) const noexcept {
    const auto data = DataAt(rva);
    const auto* const end = static_cast<const std::uint8_t*>(
        data.empty() ? nullptr : std::memchr(data.data(), 0, (std::min)(data.size(), maximumLength + 1)));
    if (end == nullptr) return false;
    text = {reinterpret_cast<const char*>(data.data()), static_cast<std::size_t>(end - data.data())};
    return true;
}

}  // namespace sf::plugins
