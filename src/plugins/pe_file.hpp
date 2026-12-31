#pragma once

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace sf::plugins {

// Read-only view of a whole file. The view is empty when the file is empty or
// could not be mapped.
class MappedFile final {
public:
    explicit MappedFile(HANDLE file) noexcept;
    ~MappedFile();
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    [[nodiscard]] std::span<const std::uint8_t> Bytes() const noexcept { return bytes_; }

private:
    std::span<const std::uint8_t> bytes_;
};

// Headers and sections of an x64 DLL as it is stored on disk. The bytes must
// outlive the object.
class PeFile final {
public:
    // False when the headers are damaged or not those of an x64 image.
    [[nodiscard]] bool Parse(std::span<const std::uint8_t> bytes) noexcept;

    [[nodiscard]] std::span<const std::uint8_t> Bytes() const noexcept { return bytes_; }
    [[nodiscard]] const IMAGE_OPTIONAL_HEADER64& OptionalHeader() const noexcept { return optional_; }
    [[nodiscard]] WORD SectionCount() const noexcept { return sectionCount_; }
    [[nodiscard]] IMAGE_SECTION_HEADER Section(WORD index) const noexcept;
    // All zero when the file has no such directory.
    [[nodiscard]] IMAGE_DATA_DIRECTORY Directory(std::size_t index) const noexcept;

    // Copies size bytes at rva. False when no section has that many bytes of
    // file data there.
    [[nodiscard]] bool Read(DWORD rva, void* target, std::size_t size) const noexcept;
    template <class T>
    [[nodiscard]] bool Read(DWORD rva, T& target) const noexcept {
        return Read(rva, &target, sizeof(target));
    }
    // The text at rva without its zero. False when it is longer than
    // maximumLength or runs past the end of its section.
    [[nodiscard]] bool ReadText(
        DWORD rva, std::size_t maximumLength, std::string_view& text) const noexcept;

private:
    // File data from rva to the end of its section.
    [[nodiscard]] std::span<const std::uint8_t> DataAt(DWORD rva) const noexcept;

    std::span<const std::uint8_t> bytes_;
    IMAGE_OPTIONAL_HEADER64 optional_{};
    std::size_t sectionsOffset_{};
    WORD sectionCount_{};
};

}  // namespace sf::plugins
