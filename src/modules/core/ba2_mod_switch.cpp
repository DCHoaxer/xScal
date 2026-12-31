#include "modules/core/ba2_mod_switch.hpp"

#include "modules/core/address_resolve.hpp"
#include "modules/core/ba2_mod_list.hpp"
#include "platform/diagnostics.hpp"
#include "platform/win32_file.hpp"
#include "plugins/plugins.hpp"
#include "xscal/address_ids.h"
#include "xscal/plugin_api.h"

#include <Windows.h>
#include <ShlObj.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// How a change reaches the running game (RE/ba2_runtime_archives.md):
//
// The game keeps two indexes from file key to (archive slot, offset, sizes): the archive manager's
// for GNRL archives and the texture streamer's for DX10 archives. An archive registered later
// overwrites the entries of the keys it shares with earlier ones, and the overwritten entries are
// lost. The game never closes a single archive, and textures that are streaming keep the slot
// and offsets they looked up, so no archive is closed here either. Instead:
//
// 1. An archive turned on that is not registered yet is registered with the game's own function.
// 2. For every key of every registered mod archive, the archive that should win is worked out
//    from the load order: archives from the other sResource*List settings keep the order the game
//    registered them in (their slot order), and the archives of sResourceArchive2List sit where
//    that list was registered, in the panel's order, without the ones turned off.
// 3. The index entry of each such key is rewritten to the winner's record from its BA2 file
//    table, or erased when only archives that are off have the key.
//
// Archives turned off stay open until the game exits. Assets that are already loaded are not
// reloaded.
namespace sf::modules {

bool ResolveAddressValue(const XScalAddressLibraryV1& library, std::uint64_t id, std::uintptr_t& address) noexcept {
    return library.resolveAddress != nullptr && library.resolveAddress(library.context, id, &address) && address != 0;
}

namespace {

using ba2::ArchiveFormat;
using ba2::ArchiveTable;
using ba2::FileKey;

constexpr std::size_t kSlotCount = 256;
constexpr std::size_t kGeneralRecordSize = 0x28;
constexpr std::size_t kGeneralNameOffset = 0x20;
constexpr std::size_t kGeneralKindOffset = 0xE;
// Below this many records a GNRL leaf is rebalanced (0x14337D710).
constexpr std::uint32_t kGeneralMinimumRecords = 0x33;
constexpr std::size_t kTextureRecordSize = 0x80;
constexpr std::size_t kTextureNameOffset = 0x78;
constexpr std::size_t kTextureChunksOffset = 0x18;
// Bytes of a chunk the game copies: offset, packed and unpacked size, first and last mip.
constexpr std::size_t kTextureChunkCopied = 0x14;
// The texture record holds four chunks; the game's registration reads more into a four-chunk
// stack buffer (0x1431EEDA0), so archives with larger textures are not registered.
constexpr std::size_t kTextureMaxChunks = 4;
constexpr std::uint32_t kTextureMinimumRecords = 0xF;
constexpr std::size_t kSlotByteOffset = 0xC;
// B-tree: root node at +8, key count at +0x18, depth at +0x1C; a node keeps its record count at
// +0xFFC with bit 31 set for a leaf.
constexpr std::size_t kTreeRootOffset = 0x8;
constexpr std::size_t kTreeKeyCountOffset = 0x18;
constexpr std::size_t kTreeDepthOffset = 0x1C;
constexpr std::size_t kNodeCountOffset = 0xFFC;
constexpr std::uint32_t kLeafFlag = 0x80000000u;
// Index writes done per frame, and under one hold of the game's index lock.
constexpr std::size_t kWritesPerFrame = 2048;
// While changes were made this session, the archive slots are compared this often so the
// order is applied again after the game registers its archives anew (it does so on a game
// reset, from the INI values it read at startup).
constexpr ULONGLONG kSlotCheckIntervalMs = 2000;

constexpr wchar_t kSavedListPath[] = L"Data\\XSCAL\\Ba2Mods.ini";

// The cursor the index functions fill: per level the node and a second pointer, the record
// index per level at +0x100 and the depth at +0x140. Zero bytes are a valid empty cursor.
struct IndexCursor final {
    struct Level final {
        std::uint8_t* node;
        void* second;
    };
    Level levels[16];
    std::uint32_t index[16];
    std::uint32_t depth;
    std::uint32_t padding;
};
static_assert(sizeof(IndexCursor) == 0x148);

struct GeneralRecord final {
    std::uint8_t bytes[kGeneralNameOffset];
    void* name;
};
static_assert(sizeof(GeneralRecord) == kGeneralRecordSize);

struct TextureRecord final {
    std::uint8_t bytes[kTextureNameOffset];
    void* name;
};
static_assert(sizeof(TextureRecord) == kTextureRecordSize);

using RegisterArchiveFn = void(__fastcall*)(const char* name, void* directory, void* visitor, void* callback);
using FindEntryFn = char(__fastcall*)(void* tree, IndexCursor* cursor, const FileKey* key);
using InsertEntryFn = char(__fastcall*)(void* tree, IndexCursor* cursor, const void* record, void* oldRecord, char found);
using RebalanceFn = void(__fastcall*)(void* tree, IndexCursor* cursor, void* node, std::uint32_t level);
using LockFn = void(__fastcall*)(void* lock);
using MakeFixedStringFn = void*(__fastcall*)(void** out, const char* text);
using ReleaseFixedStringFn = void(__fastcall*)(void** string);

struct GameFunctions final {
    std::uint8_t* const* manager{};
    std::uint8_t* const* streamer{};
    RegisterArchiveFn registerArchive{};
    FindEntryFn findGeneral{};
    InsertEntryFn insertGeneral{};
    RebalanceFn rebalanceGeneral{};
    FindEntryFn findTexture{};
    InsertEntryFn insertTexture{};
    RebalanceFn rebalanceTexture{};
    LockFn unlock{};
    MakeFixedStringFn makeFixedString{};
    ReleaseFixedStringFn releaseFixedString{};
    std::uintptr_t managerSlotNames{};
    std::uintptr_t managerIndex{};
    std::uintptr_t managerLock{};
    std::uintptr_t streamerSlotNames{};
    std::uintptr_t streamerIndex{};
    std::uintptr_t streamerSlotLock{};
    std::uintptr_t streamerIndexLock{};
};

GameFunctions game{};
bool gameResolved = false;
bool gameMissing = false;

template <class T>
[[nodiscard]] bool Resolve(const XScalAddressLibraryV1& library, std::uint64_t id, T& value) noexcept {
    std::uintptr_t address{};
    if (!ResolveAddressValue(library, id, address))
        return false;
    value = reinterpret_cast<T>(address);
    return true;
}

[[nodiscard]] bool ResolveConstant(const XScalAddressLibraryV1& library, std::uint64_t id, std::uintptr_t& value) noexcept {
    std::uint64_t constant{};
    if (library.lookupConstant == nullptr || !library.lookupConstant(library.context, id, &constant))
        return false;
    value = static_cast<std::uintptr_t>(constant);
    return true;
}

[[nodiscard]] bool ResolveGame() noexcept {
    if (gameResolved || gameMissing)
        return gameResolved;
    const XScalAddressLibraryV1* const library = plugins::AddressLibrary();
    gameResolved = library != nullptr &&
        Resolve(*library, XSCAL_ADDRESS_BA2_ARCHIVE_MANAGER, game.manager) &&
        Resolve(*library, XSCAL_ADDRESS_BA2_TEXTURE_STREAMER, game.streamer) &&
        Resolve(*library, XSCAL_ADDRESS_BA2_REGISTER_ARCHIVE, game.registerArchive) &&
        Resolve(*library, XSCAL_ADDRESS_BA2_FIND_INDEX_ENTRY, game.findGeneral) &&
        Resolve(*library, XSCAL_ADDRESS_BA2_INSERT_INDEX_ENTRY, game.insertGeneral) &&
        Resolve(*library, XSCAL_ADDRESS_BA2_REBALANCE_INDEX_NODE, game.rebalanceGeneral) &&
        Resolve(*library, XSCAL_ADDRESS_BA2_FIND_TEXTURE_ENTRY, game.findTexture) &&
        Resolve(*library, XSCAL_ADDRESS_BA2_INSERT_TEXTURE_ENTRY, game.insertTexture) &&
        Resolve(*library, XSCAL_ADDRESS_BA2_REBALANCE_TEXTURE_NODE, game.rebalanceTexture) &&
        Resolve(*library, XSCAL_ADDRESS_BA2_UNLOCK_EXCLUSIVE, game.unlock) &&
        Resolve(*library, XSCAL_ADDRESS_FAVORITES_VISIBLE_CREATE_FIXED_STRING, game.makeFixedString) &&
        Resolve(*library, XSCAL_ADDRESS_FAVORITES_VISIBLE_RELEASE_FIXED_STRING, game.releaseFixedString) &&
        ResolveConstant(*library, XSCAL_ADDRESS_BA2_MANAGER_SLOT_NAMES_OFFSET, game.managerSlotNames) &&
        ResolveConstant(*library, XSCAL_ADDRESS_BA2_MANAGER_INDEX_OFFSET, game.managerIndex) &&
        ResolveConstant(*library, XSCAL_ADDRESS_BA2_MANAGER_LOCK_OFFSET, game.managerLock) &&
        ResolveConstant(*library, XSCAL_ADDRESS_BA2_STREAMER_SLOT_NAMES_OFFSET, game.streamerSlotNames) &&
        ResolveConstant(*library, XSCAL_ADDRESS_BA2_STREAMER_INDEX_OFFSET, game.streamerIndex) &&
        ResolveConstant(*library, XSCAL_ADDRESS_BA2_STREAMER_SLOT_LOCK_OFFSET, game.streamerSlotLock) &&
        ResolveConstant(*library, XSCAL_ADDRESS_BA2_STREAMER_INDEX_LOCK_OFFSET, game.streamerIndexLock);
    gameMissing = !gameResolved;
    if (gameMissing)
        DiagnosticLog("xScal BA2 mods: no Address Library records for the archive indexes; BA2 mod changes "
                      "apply at the next start");
    return gameResolved;
}

// ---------------------------------------------------------------------------------------------
// The list the panel shows.

struct ModEntry final {
    // As written in sResourceArchive2List, with .ba2.
    std::string name;
    bool enabled{};
    // A SeventySix archive of the list. It keeps its place, stays on and is not shown.
    bool gameArchive{};
};

struct ModList final {
    bool loaded{};
    std::vector<ModEntry> entries;
    // Archives of the other [Archive] lists; the game loads them itself.
    std::vector<std::string> otherLists;
    // Archives taken out of the list with Delete: "-" lines of Ba2Mods.ini. Their files in Data
    // are not listed again.
    std::vector<std::string> removed;
    // Set by the first change of this session.
    bool changed{};
    std::string error;
};

std::mutex listMutex;
ModList modList;

[[nodiscard]] std::wstring Widen(std::string_view text) {
    if (text.empty())
        return {};
    const int length = ::MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(std::max(length, 0)), L'\0');
    if (length > 0)
        ::MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

[[nodiscard]] std::string Narrow(std::wstring_view text) {
    if (text.empty())
        return {};
    const int length = ::WideCharToMultiByte(CP_ACP, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
        nullptr, nullptr);
    std::string narrow(static_cast<std::size_t>(std::max(length, 0)), '\0');
    if (length > 0)
        ::WideCharToMultiByte(CP_ACP, 0, text.data(), static_cast<int>(text.size()), narrow.data(), length, nullptr,
            nullptr);
    return narrow;
}

[[nodiscard]] std::wstring DataFolder() {
    platform::ExecutableRelativePath path;
    if (!platform::ResolveExecutableRelativePath(L"Data\\", path))
        return {};
    return std::wstring(path.c_str(), path.length);
}

// The game names its INI files after the build: Fallout76.ini and Fallout76Custom.ini on Steam,
// Project76.ini and Project76Custom.ini on Game Pass. suffix is "" or "Custom".
[[nodiscard]] std::wstring IniFileName(std::wstring_view suffix) {
    std::wstring name = plugins::IsGamePassTarget() ? L"Project76" : L"Fallout76";
    name += suffix;
    name += L".ini";
    return name;
}

[[nodiscard]] std::string IniFileNameText(std::wstring_view suffix) {
    return Narrow(IniFileName(suffix));
}

[[nodiscard]] std::wstring GameIniFile() {
    platform::ExecutableRelativePath path;
    if (!platform::ResolveExecutableRelativePath(IniFileName(L"").c_str(), path))
        return {};
    return std::wstring(path.c_str(), path.length);
}

[[nodiscard]] std::wstring DocumentsGameFolder() {
    PWSTR documents = nullptr;
    std::wstring folder;
    if (::SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents) == S_OK)
        folder = std::wstring(documents) + L"\\My Games\\Fallout 76\\";
    ::CoTaskMemFree(documents);
    return folder;
}

[[nodiscard]] std::unique_ptr<platform::ExecutableRelativePath> ToPath(const std::wstring& text) {
    auto path = std::make_unique<platform::ExecutableRelativePath>();
    if (text.size() + 1 > path->storage.size())
        return nullptr;
    std::copy(text.begin(), text.end(), path->storage.begin());
    path->storage[text.size()] = L'\0';
    path->length = text.size();
    return path;
}

// False for a missing file as well; text is then empty.
[[nodiscard]] bool ReadTextFile(const std::wstring& file, std::string& text) {
    text.clear();
    const auto path = ToPath(file);
    return path != nullptr && platform::ReadBoundedFile(*path, 4u << 20, text);
}

[[nodiscard]] bool IsUtf16(std::string_view text) noexcept {
    return text.size() >= 2 && ((static_cast<unsigned char>(text[0]) == 0xFF && static_cast<unsigned char>(text[1]) == 0xFE) ||
        (static_cast<unsigned char>(text[0]) == 0xFE && static_cast<unsigned char>(text[1]) == 0xFF));
}

[[nodiscard]] std::vector<std::string> ListDataArchives() {
    std::vector<std::string> names;
    const std::wstring folder = DataFolder();
    if (folder.empty())
        return names;
    WIN32_FIND_DATAW file{};
    const HANDLE search = ::FindFirstFileW((folder + L"*.ba2").c_str(), &file);
    if (search == INVALID_HANDLE_VALUE)
        return names;
    do {
        if ((file.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            names.push_back(Narrow(file.cFileName));
    } while (::FindNextFileW(search, &file));
    ::FindClose(search);
    std::sort(names.begin(), names.end());
    return names;
}

[[nodiscard]] bool ContainsName(const std::vector<std::string>& names, std::string_view name) {
    return std::any_of(names.begin(), names.end(), [&](const std::string& each) { return ba2::SameArchiveName(each, name); });
}

[[nodiscard]] bool ContainsEntry(const std::vector<ModEntry>& entries, std::string_view name) {
    return std::any_of(entries.begin(), entries.end(), [&](const ModEntry& each) { return ba2::SameArchiveName(each.name, name); });
}

[[nodiscard]] bool DataFileExists(std::string_view name) {
    const DWORD attributes = ::GetFileAttributesW((DataFolder() + Widen(name)).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// The game takes sResourceArchive2List from the last INI that sets it: Fallout76Custom.ini, then
// Fallout76.ini in Documents, then Fallout76.ini next to the executable (Project76 on Game Pass).
void LoadModList(ModList& list) {
    const std::wstring documents = DocumentsGameFolder();
    std::vector<std::string> texts;
    for (const std::wstring& file : {documents.empty() ? std::wstring() : documents + IniFileName(L"Custom"),
             documents.empty() ? std::wstring() : documents + IniFileName(L""), GameIniFile()}) {
        std::string text;
        if (!file.empty())
            (void)ReadTextFile(file, text);
        texts.push_back(std::move(text));
    }

    std::vector<std::string> effective;
    for (const std::string& text : texts) {
        if (ba2::HasArchiveList(text)) {
            effective = ba2::ReadArchiveList(text);
            break;
        }
    }
    list.otherLists.clear();
    for (const std::string& text : texts) {
        for (std::string& name : ba2::ReadOtherArchiveLists(text)) {
            if (!ContainsName(list.otherLists, name))
                list.otherLists.push_back(std::move(name));
        }
    }

    list.entries.clear();
    list.removed.clear();
    for (const std::string& name : effective) {
        if (!ContainsEntry(list.entries, name))
            list.entries.push_back(ModEntry{name, true, ba2::IsGameArchive(name)});
    }

    // Archives turned off from the panel go back after the entry they followed.
    std::string saved;
    platform::ExecutableRelativePath savedPath;
    if (platform::ResolveExecutableRelativePath(kSavedListPath, savedPath))
        (void)platform::ReadBoundedFile(savedPath, 1u << 20, saved);
    std::size_t insertAt = 0;
    std::size_t start = 0;
    while (start < saved.size()) {
        std::size_t end = saved.find('\n', start);
        if (end == std::string::npos)
            end = saved.size();
        std::string_view line(saved.data() + start, end - start);
        start = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            line.remove_suffix(1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            line.remove_prefix(1);
        if (line.empty())
            continue;
        if (line.front() == '-') {
            line.remove_prefix(1);
            // A name put back into sResourceArchive2List by hand is listed again.
            if (!line.empty() && !ContainsEntry(list.entries, line) && !ContainsName(list.removed, line))
                list.removed.emplace_back(line);
            continue;
        }
        const bool off = line.front() == ';';
        if (off)
            line.remove_prefix(1);
        const auto found = std::find_if(list.entries.begin(), list.entries.end(),
            [&](const ModEntry& each) { return ba2::SameArchiveName(each.name, line); });
        if (found != list.entries.end()) {
            insertAt = static_cast<std::size_t>(found - list.entries.begin()) + 1;
            continue;
        }
        // An archive that was on but is no longer listed was removed by someone else. One that
        // is off stays listed when its file is gone, so it can be removed with Delete.
        if (!off || ba2::IsGameArchive(line) || ContainsName(list.otherLists, line))
            continue;
        list.entries.insert(list.entries.begin() + static_cast<std::ptrdiff_t>(insertAt), ModEntry{std::string(line), false, false});
        ++insertAt;
    }

    for (const std::string& name : ListDataArchives()) {
        if (!ba2::IsGameArchive(name) && !ContainsEntry(list.entries, name) && !ContainsName(list.otherLists, name) &&
            !ContainsName(list.removed, name))
            list.entries.push_back(ModEntry{name, false, false});
    }
    list.loaded = true;
}

// Writes the archives that are on to sResourceArchive2List in Fallout76Custom.ini (Project76Custom.ini
// on Game Pass), and the
// panel's whole order to Data\XSCAL\Ba2Mods.ini. Returns an error text, empty on success.
[[nodiscard]] std::string SaveModList(const ModList& list) {
    const std::wstring documents = DocumentsGameFolder();
    if (documents.empty())
        return "Could not find the Documents folder";
    const std::wstring customFile = documents + IniFileName(L"Custom");
    std::string text;
    const bool customExists = ReadTextFile(customFile, text);
    if (IsUtf16(text))
        return IniFileNameText(L"Custom") + " is saved as UTF-16";

    std::vector<std::string> names;
    for (const ModEntry& entry : list.entries) {
        if (entry.enabled)
            names.push_back(entry.name);
    }
    if (customExists) {
        // One copy of the file as it was before the first change.
        const auto backup = ToPath(customFile + L".xscal-backup");
        if (backup != nullptr && platform::QueryFilePresence(*backup) == platform::FilePresence::Missing)
            (void)platform::WriteFileAtomically(*backup, text);
    }
    const auto customPath = ToPath(customFile);
    if (customPath == nullptr || !platform::WriteFileAtomically(*customPath, ba2::ReplaceArchiveList(text, names)))
        return "Could not write " + IniFileNameText(L"Custom");

    std::string saved;
    for (const ModEntry& entry : list.entries) {
        if (entry.gameArchive)
            continue;
        if (!entry.enabled)
            saved += ';';
        saved += entry.name;
        saved += "\r\n";
    }
    for (const std::string& name : list.removed) {
        saved += '-';
        saved += name;
        saved += "\r\n";
    }
    platform::ExecutableRelativePath savedPath;
    if (!platform::ResolveExecutableRelativePath(kSavedListPath, savedPath) ||
        !platform::WriteFileAtomically(savedPath, saved))
        return "Could not write Data\\XSCAL\\Ba2Mods.ini";
    return {};
}

// Archives whose file is not in Data go to the end of the list, turned off. One that was on is
// taken out of sResourceArchive2List and the list is saved, so the INI names only archives the
// game can open. True when an archive was turned off; the caller then asks for a live change,
// which drops it from the running game when its file was removed after the start.
[[nodiscard]] bool SettleMissingArchives() {
    std::vector<bool> missing(modList.entries.size());
    std::string turnedOff;
    for (std::size_t i = 0; i < modList.entries.size(); ++i) {
        ModEntry& entry = modList.entries[i];
        missing[i] = !entry.gameArchive && !DataFileExists(entry.name);
        if (!missing[i] || !entry.enabled)
            continue;
        entry.enabled = false;
        turnedOff += turnedOff.empty() ? "" : ", ";
        turnedOff += entry.name;
    }
    // The archives that are off are not in the INI, so moving them keeps the load order.
    std::vector<ModEntry> present;
    std::vector<ModEntry> absent;
    for (std::size_t i = 0; i < modList.entries.size(); ++i)
        (missing[i] ? absent : present).push_back(std::move(modList.entries[i]));
    const bool moved = !absent.empty() &&
        std::find(missing.begin(), missing.end(), true) - missing.begin() <
            static_cast<std::ptrdiff_t>(present.size());
    for (ModEntry& entry : absent)
        present.push_back(std::move(entry));
    modList.entries = std::move(present);
    if (turnedOff.empty() && !moved)
        return false;
    modList.error = SaveModList(modList);
    if (!turnedOff.empty() && !modList.error.empty())
        DiagnosticLogFormat("xScal BA2 mods: turned off %s, not in Data; %s", turnedOff.c_str(),
            modList.error.c_str());
    return !turnedOff.empty();
}

void LoadModListIfMissing() {
    if (modList.loaded)
        return;
    LoadModList(modList);
    // The game skipped missing archives at start; nothing to change in the running game.
    (void)SettleMissingArchives();
}

// Index of the entry shown as row `row`, or entries.size().
[[nodiscard]] std::size_t EntryOfRow(const std::vector<ModEntry>& entries, std::size_t row) noexcept {
    std::size_t shown = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].gameArchive)
            continue;
        if (shown == row)
            return i;
        ++shown;
    }
    return entries.size();
}

// ---------------------------------------------------------------------------------------------
// Work shared by the presenting thread and the worker thread.

struct SlotNames final {
    std::array<FileKey, kSlotCount> general{};
    std::array<FileKey, kSlotCount> textures{};

    bool operator==(const SlotNames&) const = default;
};

struct IndexWrite final {
    ArchiveFormat format{};
    FileKey key;
    // No record: erase the key.
    bool erase{};
    // The record without its name: 0x20 bytes for GNRL, 0x78 for DX10, slot byte set.
    std::vector<std::uint8_t> bytes;
    std::string name;
};

enum class Stage {
    Idle,
    // Worker: reads the tables of the archives that are on.
    Checking,
    // Presenting thread: registers the archives that are on and not registered.
    Registering,
    // Worker: works out the index writes.
    Planning,
    // Presenting thread: applies the writes.
    Applying,
};

struct Work final {
    Stage stage{Stage::Idle};
    bool requested{};
    std::vector<ModEntry> entries;
    std::vector<std::string> otherLists;
    std::vector<std::pair<std::string, ArchiveFormat>> toRegister;
    SlotNames slots;
    std::vector<IndexWrite> writes;
    std::size_t nextWrite{};
    std::vector<std::string> problems;
    // Slots after the last change was applied, for the periodic check.
    std::optional<SlotNames> appliedSlots;
    ULONGLONG lastSlotCheck{};
};

std::mutex workMutex;
std::condition_variable workChanged;
Work work;
bool workerStarted = false;

void RequestApply() {
    std::lock_guard lock(workMutex);
    work.requested = true;
}

// ---------------------------------------------------------------------------------------------
// Worker thread: BA2 tables and the plan.

struct CachedTable final {
    std::uint64_t size{};
    std::uint64_t writeTime{};
    bool readable{};
    std::shared_ptr<const ArchiveTable> table;
};

// Tables of the list's mod archives read so far, by lower-case name.
std::map<std::string, CachedTable> tableCache;

// The records of one of the game's archives whose keys some mod archive also has. The game's
// tables are large, so only those records are kept, with their file numbers for the names.
struct FilteredTable final {
    std::uint64_t size{};
    std::uint64_t writeTime{};
    // modKeys the filter was made for.
    std::uint64_t keysStamp{};
    std::shared_ptr<const ArchiveTable> table;
    std::vector<std::uint32_t> files;
};

std::map<std::string, FilteredTable> filteredCache;

[[nodiscard]] std::string LowerName(std::string_view name) {
    std::string lower(name);
    for (char& c : lower) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return lower;
}

[[nodiscard]] bool ReadFileStamp(const std::wstring& path, std::uint64_t& size, std::uint64_t& writeTime) {
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes))
        return false;
    size = (static_cast<std::uint64_t>(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
    writeTime = (static_cast<std::uint64_t>(attributes.ftLastWriteTime.dwHighDateTime) << 32) |
        attributes.ftLastWriteTime.dwLowDateTime;
    return true;
}

[[nodiscard]] std::shared_ptr<const ArchiveTable> ReadTable(std::string_view name) {
    const std::wstring path = DataFolder() + Widen(name);
    std::uint64_t size = 0;
    std::uint64_t writeTime = 0;
    if (!ReadFileStamp(path, size, writeTime))
        return nullptr;
    CachedTable& cached = tableCache[LowerName(name)];
    if (cached.size == size && cached.writeTime == writeTime && (cached.table != nullptr || !cached.readable))
        return cached.table;
    cached = CachedTable{size, writeTime, false, nullptr};
    auto table = std::make_shared<ArchiveTable>();
    if (!ba2::ReadArchiveTable(path, *table)) {
        DiagnosticLogFormat("xScal BA2 mods: could not read the file table of %s", std::string(name).c_str());
        return nullptr;
    }
    cached.readable = true;
    cached.table = std::move(table);
    return cached.table;
}

[[nodiscard]] std::uint64_t StampKeys(const std::vector<FileKey>& keys) noexcept {
    // FNV-1a over the sorted keys.
    std::uint64_t stamp = 0xCBF29CE484222325ull;
    for (const FileKey& key : keys) {
        for (const std::uint32_t part : {key.nameHash, key.extension, key.directoryHash}) {
            stamp ^= part;
            stamp *= 0x100000001B3ull;
        }
    }
    return stamp ^ keys.size();
}

// The records of a game archive whose keys are in modKeys (sorted), with their file numbers.
[[nodiscard]] const FilteredTable* ReadFilteredTable(std::string_view name, const std::vector<FileKey>& modKeys,
    std::uint64_t keysStamp) {
    const std::wstring path = DataFolder() + Widen(name);
    std::uint64_t size = 0;
    std::uint64_t writeTime = 0;
    if (!ReadFileStamp(path, size, writeTime))
        return nullptr;
    FilteredTable& cached = filteredCache[LowerName(name)];
    if (cached.table != nullptr && cached.size == size && cached.writeTime == writeTime && cached.keysStamp == keysStamp)
        return &cached;
    cached = FilteredTable{};
    ArchiveTable whole;
    if (!ba2::ReadArchiveTable(path, whole)) {
        DiagnosticLogFormat("xScal BA2 mods: could not read the file table of %s", std::string(name).c_str());
        return nullptr;
    }
    auto subset = std::make_shared<ArchiveTable>();
    subset->format = whole.format;
    subset->nameTableOffset = whole.nameTableOffset;
    subset->starts.push_back(0);
    for (std::size_t file = 0; file < whole.keys.size(); ++file) {
        if (!std::binary_search(modKeys.begin(), modKeys.end(), whole.keys[file]))
            continue;
        subset->keys.push_back(whole.keys[file]);
        subset->records.insert(subset->records.end(), whole.record(file), whole.record(file) + whole.recordSize(file));
        subset->starts.push_back(subset->records.size());
        cached.files.push_back(static_cast<std::uint32_t>(file));
    }
    cached.size = size;
    cached.writeTime = writeTime;
    cached.keysStamp = keysStamp;
    cached.table = std::move(subset);
    return &cached;
}

[[nodiscard]] bool HasLargeTextures(const ArchiveTable& table) {
    if (table.format != ArchiveFormat::Textures)
        return false;
    for (std::size_t i = 0; i < table.keys.size(); ++i) {
        if (table.record(i)[13] > kTextureMaxChunks)
            return true;
    }
    return false;
}

// Mod archives that are on and can be registered; problems for the others. The game's own
// archives of the list are left to the game.
void CheckArchives(const std::vector<ModEntry>& entries,
    std::vector<std::pair<std::string, ArchiveFormat>>& toRegister, std::vector<std::string>& problems) {
    for (const ModEntry& entry : entries) {
        if (!entry.enabled || entry.gameArchive)
            continue;
        if (!DataFileExists(entry.name)) {
            problems.push_back(entry.name + " is not in Data");
            continue;
        }
        const std::shared_ptr<const ArchiveTable> table = ReadTable(entry.name);
        if (table == nullptr) {
            problems.push_back("Could not read " + entry.name);
            continue;
        }
        if (HasLargeTextures(*table)) {
            problems.push_back(entry.name + " has textures of more than 4 chunks");
            continue;
        }
        toRegister.emplace_back(entry.name, table->format);
    }
}

[[nodiscard]] bool IsFree(const FileKey& key) noexcept {
    return key == FileKey{};
}

struct SlotArchive final {
    std::string name;
    std::uint32_t slot{};
    bool active{};
    // Compared as a pair: archives of other lists by slot, list archives at the slot where the
    // list starts, in list order.
    std::pair<std::uint32_t, std::uint32_t> rank{};
    bool modArchive{};
    std::shared_ptr<const ArchiveTable> table;
    // For a filtered game archive, the file number of each record of table; empty when table
    // is the whole file table.
    std::vector<std::uint32_t> files;

    [[nodiscard]] std::uint32_t FileNumber(std::size_t record) const noexcept {
        return files.empty() ? static_cast<std::uint32_t>(record) : files[record];
    }
};

// Works out the index writes for one index. False with a problem when a slot holds an archive
// that cannot be named or read; nothing may be written then, because entries of that archive
// could be lost.
[[nodiscard]] bool PlanIndex(ArchiveFormat format, const std::array<FileKey, kSlotCount>& slots,
    const std::vector<ModEntry>& entries, const std::vector<std::pair<FileKey, std::string>>& names,
    std::vector<IndexWrite>& writes, std::vector<std::string>& problems) {
    std::vector<SlotArchive> archives;
    std::uint32_t listStart = kSlotCount;
    for (std::uint32_t slot = 0; slot < kSlotCount; ++slot) {
        if (IsFree(slots[slot]))
            continue;
        const auto name = std::find_if(names.begin(), names.end(),
            [&](const std::pair<FileKey, std::string>& each) { return each.first == slots[slot]; });
        if (name == names.end()) {
            problems.push_back("Could not name the game's archive in slot " + std::to_string(slot));
            DiagnosticLogFormat("xScal BA2 mods: archive slot %u of the %s index holds an archive with key "
                                "%08X %08X %08X that is in no list and not in Data", slot,
                format == ArchiveFormat::General ? "GNRL" : "DX10", slots[slot].nameHash, slots[slot].extension,
                slots[slot].directoryHash);
            return false;
        }
        SlotArchive archive;
        archive.name = name->second;
        archive.slot = slot;
        const auto entry = std::find_if(entries.begin(), entries.end(),
            [&](const ModEntry& each) { return ba2::SameArchiveName(each.name, archive.name); });
        if (entry != entries.end()) {
            archive.active = entry->enabled;
            archive.modArchive = !entry->gameArchive;
            archive.rank = {0, 1 + static_cast<std::uint32_t>(entry - entries.begin())};
            listStart = std::min(listStart, slot);
        } else {
            archive.active = true;
            archive.rank = {slot, 0};
        }
        archives.push_back(std::move(archive));
    }
    for (SlotArchive& archive : archives) {
        if (archive.rank.first == 0 && archive.rank.second != 0)
            archive.rank.first = listStart;
    }

    // Keys of the registered mod archives; only their entries can differ from what the game
    // would have built.
    std::vector<FileKey> modKeys;
    for (SlotArchive& archive : archives) {
        if (!archive.modArchive)
            continue;
        archive.table = ReadTable(archive.name);
        if (archive.table == nullptr || archive.table->format != format) {
            problems.push_back("Could not read " + archive.name);
            return false;
        }
        modKeys.insert(modKeys.end(), archive.table->keys.begin(), archive.table->keys.end());
    }
    if (modKeys.empty())
        return true;
    std::sort(modKeys.begin(), modKeys.end());
    modKeys.erase(std::unique(modKeys.begin(), modKeys.end()), modKeys.end());

    // For each mod key, the best active archive that has it: (archive, file).
    struct Winner final {
        const SlotArchive* archive{};
        std::size_t file{};
    };
    std::vector<Winner> winners(modKeys.size());
    const std::uint64_t keysStamp = StampKeys(modKeys);
    for (SlotArchive& archive : archives) {
        if (!archive.active)
            continue;
        if (archive.table == nullptr) {
            const FilteredTable* const filtered = ReadFilteredTable(archive.name, modKeys, keysStamp);
            if (filtered == nullptr || filtered->table->format != format) {
                problems.push_back("Could not read " + archive.name);
                return false;
            }
            archive.table = filtered->table;
            archive.files = filtered->files;
        }
        const ArchiveTable& table = *archive.table;
        for (std::size_t file = 0; file < table.keys.size(); ++file) {
            const auto found = std::lower_bound(modKeys.begin(), modKeys.end(), table.keys[file]);
            if (found == modKeys.end() || *found != table.keys[file])
                continue;
            Winner& winner = winners[static_cast<std::size_t>(found - modKeys.begin())];
            // Equal ranks mean the same archive; a later record of a duplicate key replaces the
            // earlier one, as in AddArchiveEntriesToIndex.
            if (winner.archive == nullptr || winner.archive->rank <= archive.rank)
                winner = Winner{&archive, file};
        }
    }

    // Names of the winning files, read per archive in file order.
    std::map<const SlotArchive*, std::vector<std::uint32_t>> wanted;
    for (const Winner& winner : winners) {
        if (winner.archive != nullptr)
            wanted[winner.archive].push_back(winner.archive->FileNumber(winner.file));
    }
    std::map<std::pair<const SlotArchive*, std::uint32_t>, std::string> fileNames;
    for (auto& [archive, files] : wanted) {
        std::sort(files.begin(), files.end());
        files.erase(std::unique(files.begin(), files.end()), files.end());
        std::vector<std::string> read;
        if (archive->table->nameTableOffset == 0 ||
            !ba2::ReadArchiveFileNames(DataFolder() + Widen(archive->name), archive->table->nameTableOffset, files, read))
            continue;
        for (std::size_t i = 0; i < files.size(); ++i)
            fileNames[{archive, files[i]}] = std::move(read[i]);
    }

    for (std::size_t i = 0; i < modKeys.size(); ++i) {
        IndexWrite write;
        write.format = format;
        write.key = modKeys[i];
        const Winner& winner = winners[i];
        if (winner.archive == nullptr) {
            write.erase = true;
            writes.push_back(std::move(write));
            continue;
        }
        const ArchiveTable& table = *winner.archive->table;
        const std::uint8_t* const record = table.record(winner.file);
        if (format == ArchiveFormat::General) {
            write.bytes.assign(record, record + kGeneralNameOffset);
        } else {
            const std::size_t chunks = record[13];
            if (chunks > kTextureMaxChunks)
                continue;
            write.bytes.assign(kTextureNameOffset, 0);
            std::memcpy(write.bytes.data(), record, ba2::kTextureHeaderSize + chunks * ba2::kTextureChunkSize);
        }
        write.bytes[kSlotByteOffset] = static_cast<std::uint8_t>(winner.archive->slot);
        const auto name = fileNames.find({winner.archive, winner.archive->FileNumber(winner.file)});
        if (name != fileNames.end())
            write.name = name->second;
        writes.push_back(std::move(write));
    }
    return true;
}

[[nodiscard]] std::vector<std::pair<FileKey, std::string>> NameSlots(const std::vector<ModEntry>& entries,
    const std::vector<std::string>& otherLists) {
    std::vector<std::pair<FileKey, std::string>> names;
    // The first entry for a key wins, as with the map this replaced.
    const auto add = [&](const std::string& name) { names.emplace_back(ba2::ComputePathKey(name), name); };
    for (const ModEntry& entry : entries)
        add(entry.name);
    for (const std::string& name : otherLists)
        add(name);
    for (const std::string& name : ListDataArchives())
        add(name);
    return names;
}

void RunWorker() {
    std::unique_lock lock(workMutex);
    for (;;) {
        workChanged.wait(lock, [] { return work.stage == Stage::Checking || work.stage == Stage::Planning; });
        if (work.stage == Stage::Checking) {
            const std::vector<ModEntry> entries = work.entries;
            lock.unlock();
            std::vector<std::pair<std::string, ArchiveFormat>> toRegister;
            std::vector<std::string> problems;
            CheckArchives(entries, toRegister, problems);
            lock.lock();
            work.toRegister = std::move(toRegister);
            work.problems.insert(work.problems.end(), problems.begin(), problems.end());
            work.stage = Stage::Registering;
            continue;
        }
        const std::vector<ModEntry> entries = work.entries;
        const std::vector<std::string> otherLists = work.otherLists;
        const SlotNames slots = work.slots;
        lock.unlock();
        std::vector<IndexWrite> writes;
        std::vector<std::string> problems;
        const std::vector<std::pair<FileKey, std::string>> names = NameSlots(entries, otherLists);
        const bool planned = PlanIndex(ArchiveFormat::General, slots.general, entries, names, writes, problems) &&
            PlanIndex(ArchiveFormat::Textures, slots.textures, entries, names, writes, problems);
        lock.lock();
        work.problems.insert(work.problems.end(), problems.begin(), problems.end());
        if (planned) {
            work.writes = std::move(writes);
            work.nextWrite = 0;
            work.stage = Stage::Applying;
        } else {
            work.writes.clear();
            work.stage = Stage::Idle;
            DiagnosticLog("xScal BA2 mods: the change was not applied to the running game; it applies at the "
                          "next start");
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Presenting thread: game calls.

[[nodiscard]] std::uint8_t* Manager() noexcept {
    return *game.manager;
}

[[nodiscard]] std::uint8_t* Streamer() noexcept {
    return *game.streamer;
}

// The exclusive acquire of the game's lock (0x142B1D110) without the wait: owner thread id
// (GetCurrentThreadId) at +0, count at +4 with readers in the low 16 bits and the exclusive
// owner's entries in the high 16 bits. False when another thread holds the lock in either mode.
// The game's acquire waits until the count is 0; on the render thread that hung the game while
// a texture reader held the slot lock during a load (RE/ba2_runtime_archives.md, "Freeze").
[[nodiscard]] bool TryLockExclusive(void* lock) noexcept {
    auto* const words = static_cast<volatile LONG*>(lock);
    const LONG thread = static_cast<LONG>(::GetCurrentThreadId());
    if (words[0] == thread) {
        ::InterlockedExchangeAdd(&words[1], 0x10000);
        return true;
    }
    if (::InterlockedCompareExchange(&words[1], 0x10000, 0) != 0)
        return false;
    words[0] = thread;
    ::MemoryBarrier();
    return true;
}

// Game locks taken with TryLockExclusive, released with the game's release in reverse order.
class HeldLocks final {
public:
    HeldLocks() = default;
    HeldLocks(const HeldLocks&) = delete;
    HeldLocks& operator=(const HeldLocks&) = delete;
    ~HeldLocks() {
        while (count_ > 0)
            game.unlock(locks_[--count_]);
    }

    // Takes every lock or none.
    [[nodiscard]] bool TryTake(std::initializer_list<void*> locks) noexcept {
        const std::size_t start = count_;
        for (void* const lock : locks) {
            if (count_ == locks_.size() || !TryLockExclusive(lock)) {
                while (count_ > start)
                    game.unlock(locks_[--count_]);
                return false;
            }
            locks_[count_++] = lock;
        }
        return true;
    }

private:
    std::array<void*, 4> locks_{};
    std::size_t count_{};
};

void CopySlotNames(SlotNames& slots) noexcept {
    std::memcpy(slots.general.data(), Manager() + game.managerSlotNames, sizeof(slots.general));
    std::memcpy(slots.textures.data(), Streamer() + game.streamerSlotNames, sizeof(slots.textures));
}

// False when the game is not ready or another thread holds one of the locks; the caller tries
// again on a later frame.
[[nodiscard]] bool ReadSlotNames(SlotNames& slots) noexcept {
    std::uint8_t* const manager = Manager();
    std::uint8_t* const streamer = Streamer();
    if (manager == nullptr || streamer == nullptr)
        return false;
    HeldLocks held;
    if (!held.TryTake({manager + game.managerLock, streamer + game.streamerSlotLock}))
        return false;
    CopySlotNames(slots);
    return true;
}

[[nodiscard]] std::uint8_t* CursorRecord(const IndexCursor& cursor, std::size_t recordSize) noexcept {
    const std::uint32_t level = cursor.depth - 1;
    return cursor.levels[level].node + std::size_t{cursor.index[level]} * recordSize;
}

[[nodiscard]] std::uint32_t& NodeCount(std::uint8_t* node) noexcept {
    return *reinterpret_cast<std::uint32_t*>(node + kNodeCountOffset);
}

// The erase of ArchiveIndexRemoveArchiveByName (0x14337D710) and
// TextureStreamerRemoveArchiveByName (0x1431EE630), which the game only runs inline after
// closing an archive: release the record's strings, move the later records down, lower the
// counts and rebalance a leaf that became too small. The cursor is the one of a find that
// returned true for this key.
void EraseFoundRecord(std::uint8_t* tree, IndexCursor& cursor, std::size_t recordSize, std::size_t nameOffset,
    std::uint32_t minimumRecords, RebalanceFn rebalance) noexcept {
    const std::uint32_t depth = cursor.depth;
    if (depth == 0 || depth != *reinterpret_cast<std::uint32_t*>(tree + kTreeDepthOffset))
        return;
    const std::uint32_t level = depth - 1;
    std::uint8_t* const node = cursor.levels[level].node;
    const std::uint32_t index = cursor.index[level];
    const std::uint32_t count = NodeCount(node) & ~kLeafFlag;
    if (index >= count)
        return;
    std::uint8_t* const record = node + std::size_t{index} * recordSize;
    game.releaseFixedString(reinterpret_cast<void**>(record + nameOffset));
    const std::uint32_t remaining = count - 1;
    if (remaining > index)
        std::memmove(record, record + recordSize, std::size_t{remaining - index} * recordSize);
    NodeCount(node) = remaining | kLeafFlag;
    --*reinterpret_cast<std::int32_t*>(tree + kTreeKeyCountOffset);
    if (remaining >= minimumRecords)
        return;
    if (level == 0) {
        if (remaining == 0) {
            NodeCount(*reinterpret_cast<std::uint8_t**>(tree + kTreeRootOffset)) = kLeafFlag;
            *reinterpret_cast<std::uint32_t*>(tree + kTreeDepthOffset) = 1;
        }
        return;
    }
    rebalance(tree, &cursor, node, depth - 2);
}

void WriteGeneralEntry(std::uint8_t* tree, const IndexWrite& write) noexcept {
    IndexCursor cursor{};
    const bool found = game.findGeneral(tree, &cursor, &write.key) != 0;
    if (found) {
        const std::uint8_t* const current = CursorRecord(cursor, kGeneralRecordSize);
        // A loose file's entry (kind 0) holds a location and a path; it is left alone.
        if (*reinterpret_cast<const std::uint16_t*>(current + kGeneralKindOffset) == 0)
            return;
        if (!write.erase && std::memcmp(current + kSlotByteOffset, write.bytes.data() + kSlotByteOffset,
                                kGeneralNameOffset - kSlotByteOffset) == 0)
            return;
    }
    if (write.erase) {
        if (found)
            EraseFoundRecord(tree, cursor, kGeneralRecordSize, kGeneralNameOffset, kGeneralMinimumRecords,
                game.rebalanceGeneral);
        return;
    }
    // A record with kind 0 would make the game read the offset as a location.
    if (*reinterpret_cast<const std::uint16_t*>(write.bytes.data() + kGeneralKindOffset) == 0)
        return;
    GeneralRecord record{};
    std::memcpy(record.bytes, write.bytes.data(), sizeof(record.bytes));
    if (!write.name.empty())
        game.makeFixedString(&record.name, write.name.c_str());
    // The replaced record is copied here; it needs an archive kind so its +0x18 is not taken
    // for a string.
    GeneralRecord replaced{};
    replaced.bytes[kGeneralKindOffset] = 0x10;
    (void)game.insertGeneral(tree, &cursor, &record, &replaced, found ? 1 : 0);
    game.releaseFixedString(&replaced.name);
    game.releaseFixedString(&record.name);
}

[[nodiscard]] bool SameTextureRecord(const std::uint8_t* current, const std::vector<std::uint8_t>& wanted) noexcept {
    if (std::memcmp(current + kSlotByteOffset, wanted.data() + kSlotByteOffset, kTextureChunksOffset - kSlotByteOffset) != 0)
        return false;
    const std::size_t chunks = std::min<std::size_t>(wanted[13], kTextureMaxChunks);
    for (std::size_t i = 0; i < chunks; ++i) {
        const std::size_t offset = kTextureChunksOffset + i * ba2::kTextureChunkSize;
        if (std::memcmp(current + offset, wanted.data() + offset, kTextureChunkCopied) != 0)
            return false;
    }
    return true;
}

void WriteTextureEntry(std::uint8_t* tree, const IndexWrite& write) noexcept {
    IndexCursor cursor{};
    const bool found = game.findTexture(tree, &cursor, &write.key) != 0;
    if (write.erase) {
        if (found)
            EraseFoundRecord(tree, cursor, kTextureRecordSize, kTextureNameOffset, kTextureMinimumRecords,
                game.rebalanceTexture);
        return;
    }
    if (found && SameTextureRecord(CursorRecord(cursor, kTextureRecordSize), write.bytes))
        return;
    TextureRecord record{};
    std::memcpy(record.bytes, write.bytes.data(), sizeof(record.bytes));
    if (!write.name.empty())
        game.makeFixedString(&record.name, write.name.c_str());
    // As InitTextureIndexRecord (0x1431EA3A0) leaves it: chunks at +0x18, no name.
    TextureRecord replaced{};
    replaced.bytes[0xE] = static_cast<std::uint8_t>(kTextureChunksOffset);
    (void)game.insertTexture(tree, &cursor, &record, &replaced, found ? 1 : 0);
    game.releaseFixedString(&replaced.name);
    game.releaseFixedString(&record.name);
}

// Applies writes from work.nextWrite on, at most kWritesPerFrame, each index under its locks.
// Stops early when a lock is held by another thread; the rest follows on a later frame.
void ApplyWrites(Work& state) noexcept {
    std::uint8_t* const manager = Manager();
    std::uint8_t* const streamer = Streamer();
    const std::size_t end = std::min(state.writes.size(), state.nextWrite + kWritesPerFrame);
    std::size_t next = state.nextWrite;
    while (next < end) {
        const ArchiveFormat format = state.writes[next].format;
        HeldLocks held;
        if (format == ArchiveFormat::General) {
            if (!held.TryTake({manager + game.managerLock}))
                break;
            for (; next < end && state.writes[next].format == format; ++next)
                WriteGeneralEntry(manager + game.managerIndex, state.writes[next]);
        } else {
            // The game takes the slot lock before the index lock.
            if (!held.TryTake({streamer + game.streamerSlotLock, streamer + game.streamerIndexLock}))
                break;
            for (; next < end && state.writes[next].format == format; ++next)
                WriteTextureEntry(streamer + game.streamerIndex, state.writes[next]);
        }
    }
    state.nextWrite = next;
}

[[nodiscard]] bool HasSlot(const std::array<FileKey, kSlotCount>& slots, const FileKey& key) {
    return std::find(slots.begin(), slots.end(), key) != slots.end();
}

[[nodiscard]] bool HasFreeSlot(const std::array<FileKey, kSlotCount>& slots) {
    return std::any_of(slots.begin(), slots.end(), [](const FileKey& key) { return IsFree(key); });
}

// Registers the archives in work.toRegister that no slot holds yet. False when a lock is held by
// another thread; the call is repeated on a later frame and skips archives already registered.
// The three locks the registration takes are held for the whole call: the game's acquires inside
// it re-enter them on this thread instead of waiting.
[[nodiscard]] bool RegisterArchives(Work& state) noexcept {
    try {
        std::uint8_t* const manager = Manager();
        std::uint8_t* const streamer = Streamer();
        if (manager == nullptr || streamer == nullptr)
            return false;
        HeldLocks held;
        if (!held.TryTake({manager + game.managerLock, streamer + game.streamerSlotLock,
                streamer + game.streamerIndexLock}))
            return false;
        SlotNames slots;
        CopySlotNames(slots);
        for (const auto& [name, format] : state.toRegister) {
            const FileKey key = ba2::ComputePathKey(name);
            if (HasSlot(slots.general, key) || HasSlot(slots.textures, key))
                continue;
            if (!HasFreeSlot(format == ArchiveFormat::Textures ? slots.textures : slots.general)) {
                state.problems.push_back("No free archive slot for " + name);
                continue;
            }
            game.registerArchive(name.c_str(), nullptr, nullptr, nullptr);
            CopySlotNames(slots);
            if (!HasSlot(slots.general, key) && !HasSlot(slots.textures, key))
                state.problems.push_back("The game did not load " + name);
        }
    } catch (...) {
    }
    return true;
}

[[nodiscard]] std::string StatusText(const Work& state) {
    if (state.stage != Stage::Idle || state.requested)
        return "Applying changes";
    if (!state.problems.empty())
        return state.problems.front();
    return {};
}

void StartWorkerIfMissing() {
    if (workerStarted)
        return;
    std::thread(RunWorker).detach();
    workerStarted = true;
}

}  // namespace

std::vector<Ba2ModRow> ListBa2Mods() {
    std::unique_lock lock(listMutex);
    LoadModListIfMissing();
    const bool turnedOff = SettleMissingArchives();
    std::vector<Ba2ModRow> rows;
    for (const ModEntry& entry : modList.entries) {
        if (entry.gameArchive)
            continue;
        std::string name = entry.name;
        constexpr std::string_view kExtension = ".ba2";
        if (name.size() > kExtension.size() && ba2::SameArchiveName(name.substr(name.size() - kExtension.size()), kExtension))
            name.resize(name.size() - kExtension.size());
        rows.push_back(Ba2ModRow{std::move(name), entry.enabled, !DataFileExists(entry.name)});
    }
    lock.unlock();
    if (turnedOff)
        RequestApply();
    return rows;
}

std::vector<std::string> ListUnlistedArchives() {
    std::vector<std::string> names = ListDataArchives();
    const std::scoped_lock lock(listMutex);
    LoadModListIfMissing();
    std::erase_if(names, [](const std::string& name) {
        return ba2::IsGameArchive(name) || ContainsEntry(modList.entries, name) ||
            ContainsName(modList.otherLists, name);
    });
    return names;
}

std::vector<std::wstring> ListLoadedModArchives() {
    const std::scoped_lock lock(listMutex);
    ModList read;
    if (!modList.loaded)
        LoadModList(read);
    const ModList& list = modList.loaded ? modList : read;
    const std::wstring folder = DataFolder();
    std::vector<std::wstring> files;
    for (const std::string& name : list.otherLists) {
        if (!ba2::IsGameArchive(name))
            files.push_back(folder + Widen(name));
    }
    for (const ModEntry& entry : list.entries) {
        if (entry.enabled && !entry.gameArchive)
            files.push_back(folder + Widen(entry.name));
    }
    return files;
}

std::string Ba2ModStatus(bool& failed) {
    failed = false;
    std::string error;
    {
        std::lock_guard lock(listMutex);
        error = modList.error;
    }
    if (!error.empty()) {
        failed = true;
        return error;
    }
    if (gameMissing)
        return "Changes apply at the next start";
    std::lock_guard lock(workMutex);
    // The stage text while a change runs; otherwise the first problem of the last change.
    failed = work.stage == Stage::Idle && !work.requested && !work.problems.empty();
    return StatusText(work);
}

bool ToggleBa2Mod(std::size_t index) noexcept {
    try {
        std::lock_guard lock(listMutex);
        LoadModListIfMissing();
        const std::size_t entry = EntryOfRow(modList.entries, index);
        if (entry >= modList.entries.size())
            return false;
        if (!modList.entries[entry].enabled && !DataFileExists(modList.entries[entry].name)) {
            modList.error = modList.entries[entry].name + " is not in Data";
            return false;
        }
        modList.entries[entry].enabled = !modList.entries[entry].enabled;
        modList.error = SaveModList(modList);
        if (!modList.error.empty()) {
            modList.entries[entry].enabled = !modList.entries[entry].enabled;
            DiagnosticLogFormat("xScal BA2 mods: %s", modList.error.c_str());
            return false;
        }
        modList.changed = true;
    } catch (...) {
        return false;
    }
    RequestApply();
    return true;
}

bool MoveBa2Mod(std::size_t index, int step) noexcept {
    try {
        std::lock_guard lock(listMutex);
        LoadModListIfMissing();
        if ((step < 0 && index == 0) || step == 0)
            return false;
        const std::size_t from = EntryOfRow(modList.entries, index);
        const std::size_t to = EntryOfRow(modList.entries, step < 0 ? index - 1 : index + 1);
        if (from >= modList.entries.size() || to >= modList.entries.size())
            return false;
        // Archives not in Data stay at the end, below the ones that are.
        if (!DataFileExists(modList.entries[from].name) || !DataFileExists(modList.entries[to].name))
            return false;
        // The game's own archives between the two rows keep their places.
        std::swap(modList.entries[from], modList.entries[to]);
        modList.error = SaveModList(modList);
        if (!modList.error.empty()) {
            std::swap(modList.entries[from], modList.entries[to]);
            DiagnosticLogFormat("xScal BA2 mods: %s", modList.error.c_str());
            return false;
        }
        modList.changed = true;
    } catch (...) {
        return false;
    }
    RequestApply();
    return true;
}

bool DeleteBa2Mod(std::size_t index) noexcept {
    bool wasOn = false;
    try {
        std::lock_guard lock(listMutex);
        LoadModListIfMissing();
        const std::size_t entry = EntryOfRow(modList.entries, index);
        if (entry >= modList.entries.size())
            return false;
        const ModEntry removed = modList.entries[entry];
        wasOn = removed.enabled;
        modList.entries.erase(modList.entries.begin() + static_cast<std::ptrdiff_t>(entry));
        // Kept in Ba2Mods.ini so the Data scan of LoadModList does not list the file again.
        const bool marked = !ContainsName(modList.removed, removed.name);
        if (marked)
            modList.removed.push_back(removed.name);
        modList.error = SaveModList(modList);
        if (!modList.error.empty()) {
            if (marked)
                modList.removed.pop_back();
            modList.entries.insert(modList.entries.begin() + static_cast<std::ptrdiff_t>(entry), removed);
            DiagnosticLogFormat("xScal BA2 mods: %s", modList.error.c_str());
            return false;
        }
        modList.changed = true;
    } catch (...) {
        return false;
    }
    if (wasOn)
        RequestApply();
    return true;
}

namespace {

// Rejects names that would break the INI list or point outside Data.
[[nodiscard]] bool UsableArchiveName(std::string_view name) noexcept {
    if (name.empty() || name.size() > 200)
        return false;
    for (const char character : name) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20 || byte == 0x7F || std::string_view(",;=\"\\/:*?<>|[]").find(character) != std::string_view::npos)
            return false;
    }
    return name.front() != '.' && name.back() != ' ' && name.back() != '.';
}

}  // namespace

bool AddBa2Mod(std::string_view text, std::size_t& row) noexcept {
    try {
        while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
            text.remove_prefix(1);
        while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
            text.remove_suffix(1);
        std::string name(text);
        constexpr std::string_view kExtension = ".ba2";
        if (name.size() <= kExtension.size() ||
            !ba2::SameArchiveName(std::string_view(name).substr(name.size() - kExtension.size()), kExtension))
            name += kExtension;
        std::lock_guard lock(listMutex);
        LoadModListIfMissing();
        if (!UsableArchiveName(name)) {
            modList.error = "Not an archive name: " + name;
            return false;
        }
        if (ba2::IsGameArchive(name)) {
            modList.error = "SeventySix archives are the game's own";
            return false;
        }
        auto found = std::find_if(modList.entries.begin(), modList.entries.end(),
            [&](const ModEntry& entry) { return ba2::SameArchiveName(entry.name, name); });
        const bool added = found == modList.entries.end();
        const auto mark = std::find_if(modList.removed.begin(), modList.removed.end(),
            [&](const std::string& each) { return ba2::SameArchiveName(each, name); });
        std::string unmarked;
        if (mark != modList.removed.end()) {
            unmarked = *mark;
            modList.removed.erase(mark);
        }
        // An archive whose file is not in Data is listed turned off.
        const bool present = DataFileExists(name);
        const bool wasOn = !added && found->enabled;
        if (added) {
            modList.entries.push_back(ModEntry{name, present, false});
            found = modList.entries.end() - 1;
        } else {
            found->enabled = present;
        }
        const std::size_t index = static_cast<std::size_t>(found - modList.entries.begin());
        modList.error = SaveModList(modList);
        if (!modList.error.empty()) {
            if (added)
                modList.entries.pop_back();
            else
                modList.entries[index].enabled = wasOn;
            if (!unmarked.empty())
                modList.removed.push_back(std::move(unmarked));
            DiagnosticLogFormat("xScal BA2 mods: %s", modList.error.c_str());
            return false;
        }
        modList.changed = true;
        row = 0;
        for (std::size_t i = 0; i < index; ++i) {
            if (!modList.entries[i].gameArchive)
                ++row;
        }
        if (!present) {
            modList.error = name + " is not in Data; listed as off";
            DiagnosticLogFormat("xScal BA2 mods: %s", modList.error.c_str());
        }
    } catch (...) {
        return false;
    }
    RequestApply();
    return true;
}

void ApplyBa2ModChanges() noexcept {
    try {
        std::unique_lock lock(workMutex);
        const bool idle = work.stage == Stage::Idle;
        if (idle && !work.requested) {
            // After a change, put the order back when the game registers its archives anew.
            if (!work.appliedSlots.has_value() || ::GetTickCount64() - work.lastSlotCheck < kSlotCheckIntervalMs)
                return;
            work.lastSlotCheck = ::GetTickCount64();
            if (!ResolveGame())
                return;
            SlotNames slots;
            if (ReadSlotNames(slots) && slots != *work.appliedSlots)
                work.requested = true;
            return;
        }
        if (!ResolveGame()) {
            work.requested = false;
            return;
        }
        switch (work.stage) {
        case Stage::Idle: {
            work.requested = false;
            lock.unlock();
            std::vector<ModEntry> entries;
            std::vector<std::string> otherLists;
            {
                std::lock_guard listLock(listMutex);
                LoadModListIfMissing();
                entries = modList.entries;
                // A removed archive the game has loaded is planned as one that is off, so its
                // files stop winning.
                for (const std::string& name : modList.removed)
                    entries.push_back(ModEntry{name, false, false});
                otherLists = modList.otherLists;
            }
            lock.lock();
            work.entries = std::move(entries);
            work.otherLists = std::move(otherLists);
            work.toRegister.clear();
            work.problems.clear();
            work.writes.clear();
            work.stage = Stage::Checking;
            StartWorkerIfMissing();
            workChanged.notify_all();
            return;
        }
        case Stage::Registering:
            if (!RegisterArchives(work) || !ReadSlotNames(work.slots))
                return;
            work.stage = Stage::Planning;
            workChanged.notify_all();
            return;
        case Stage::Applying: {
            SlotNames slots;
            if (!ReadSlotNames(slots))
                return;
            if (slots != work.slots) {
                // The game registered or dropped archives meanwhile; work out the writes again.
                work.stage = Stage::Idle;
                work.requested = true;
                return;
            }
            ApplyWrites(work);
            if (work.nextWrite < work.writes.size())
                return;
            work.writes.clear();
            work.appliedSlots = slots;
            work.lastSlotCheck = ::GetTickCount64();
            work.stage = Stage::Idle;
            return;
        }
        case Stage::Checking:
        case Stage::Planning:
            return;
        }
    } catch (...) {
    }
}

}  // namespace sf::modules
