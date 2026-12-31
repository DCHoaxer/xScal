#include "plugins/plugin_imports.hpp"

namespace sf::plugins {
namespace {

constexpr DWORD kPageSize = 0x1000;
constexpr DWORD kFileSectorSize = 0x200;
constexpr std::size_t kMaximumDlls = 1024;
constexpr std::size_t kMaximumImports = 0x10000;
constexpr std::size_t kMaximumDllName = 260;
constexpr std::size_t kMaximumFunctionName = 4096;

// With small section alignment Windows maps the file as one block, and it
// rounds an unaligned section start down. Both move the tables.
[[nodiscard]] bool HasUsualLayout(const PeFile& file) noexcept {
    if (file.OptionalHeader().SectionAlignment < kPageSize) return false;
    for (WORD index = 0; index < file.SectionCount(); ++index) {
        if (file.Section(index).PointerToRawData % kFileSectorSize != 0) return false;
    }
    return true;
}

[[nodiscard]] bool ReadThunks(
    const PeFile& file, std::string_view dll, DWORD rva, std::vector<PluginImport>& imports) {
    for (;; rva += sizeof(IMAGE_THUNK_DATA64)) {
        IMAGE_THUNK_DATA64 thunk{};
        if (!file.Read(rva, thunk)) return false;
        if (thunk.u1.AddressOfData == 0) return true;
        if (imports.size() == kMaximumImports) return false;
        PluginImport import{dll, {}, 0};
        if (IMAGE_SNAP_BY_ORDINAL64(thunk.u1.Ordinal)) {
            import.ordinal = static_cast<std::uint16_t>(IMAGE_ORDINAL64(thunk.u1.Ordinal));
        } else if (thunk.u1.AddressOfData > MAXDWORD - sizeof(WORD) ||
                   !file.ReadText(static_cast<DWORD>(thunk.u1.AddressOfData) + sizeof(WORD),
                       kMaximumFunctionName, import.name) ||
                   import.name.empty()) {
            return false;
        }
        imports.push_back(import);
    }
}

}  // namespace

bool ReadPluginImports(const PeFile& file, std::vector<PluginImport>& imports) {
    if (!HasUsualLayout(file)) return false;

    // Windows ignores the directory size and stops at an empty entry.
    DWORD rva = file.Directory(IMAGE_DIRECTORY_ENTRY_IMPORT).VirtualAddress;
    for (std::size_t count = 0; rva != 0; ++count, rva += sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        IMAGE_IMPORT_DESCRIPTOR entry{};
        std::string_view dll;
        if (count == kMaximumDlls || !file.Read(rva, entry)) return false;
        if (entry.Name == 0 || entry.FirstThunk == 0) break;
        if (!file.ReadText(entry.Name, kMaximumDllName, dll) ||
            !ReadThunks(file, dll,
                entry.OriginalFirstThunk != 0 ? entry.OriginalFirstThunk : entry.FirstThunk, imports)) {
            return false;
        }
    }

    rva = file.Directory(IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT).VirtualAddress;
    for (std::size_t count = 0; rva != 0; ++count, rva += sizeof(IMAGE_DELAYLOAD_DESCRIPTOR)) {
        IMAGE_DELAYLOAD_DESCRIPTOR entry{};
        std::string_view dll;
        if (count == kMaximumDlls || !file.Read(rva, entry)) return false;
        if (entry.DllNameRVA == 0) break;
        // Without this flag the fields are addresses, which only 32-bit DLLs used.
        if (!entry.Attributes.RvaBased ||
            !file.ReadText(entry.DllNameRVA, kMaximumDllName, dll) ||
            !ReadThunks(file, dll, entry.ImportNameTableRVA, imports)) {
            return false;
        }
    }
    return true;
}

}  // namespace sf::plugins
