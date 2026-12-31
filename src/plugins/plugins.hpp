#pragma once

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

struct XScalPluginOptionV2;
struct XScalScaleformValue;
struct XScalAddressLibraryV1;
struct XScalScaleformMovieV1;
struct XScalScaleformMovieV2;

namespace sf {
enum class TargetKind;
struct MovieRootContext;
}

namespace sf::plugins {

// Set after host validation, before plugin descriptors are published.
void SetTargetKind(TargetKind kind) noexcept;
void SetAddressLibrary(
    const XScalAddressLibraryV1* addressLibrary) noexcept;
// The library passed to SetAddressLibrary, null before that.
[[nodiscard]] const XScalAddressLibraryV1* AddressLibrary() noexcept;
// Published only after the MovieRoot hook is installed.
void SetScaleformMovieInterface(
    const XScalScaleformMovieV2* movieInterface,
    const XScalScaleformMovieV1* movieInterfaceV1) noexcept;

// Called from DLL_PROCESS_ATTACH. Only scans filenames and patches named imports;
// plugin code is loaded later, on a normal call outside the loader lock.
void InstallCreationHooks(
    HMODULE executable, bool (*initializeHost)() noexcept = nullptr) noexcept;

// Called from DLL_PROCESS_ATTACH after the plugin loading thread was created.
// Replaces the executable's _initterm_e import so the first call on this
// thread waits until Load() has finished, at most 30 seconds. The CRT startup
// of Fallout76.exe calls it once, before any static initializer.
void InstallStartupWait(HMODULE executable) noexcept;

// Called by the initialization worker and creation hooks; completes only once.
// Accepted DLLs and their callbacks remain resident until process exit.
void Load() noexcept;

// Adds a plugin from Plugins.GetList to disabled.txt. It stays loaded until the
// game closes. False when the file could not be written.
[[nodiscard]] bool TurnOffPlugin(const wchar_t* fileName) noexcept;

// xScal stops calling this plugin until the game closes. Its own threads and
// hooks go on. Call it from one thread at a time.
void CutOffPlugin(HMODULE library) noexcept;

[[nodiscard]] std::size_t ModuleCount() noexcept;
// Name of the active module at this position, or nullptr past the last one.
[[nodiscard]] const char* ActiveModuleName(std::size_t index) noexcept;
// Display name of the game store build set by SetTargetKind.
[[nodiscard]] const char* PlatformName() noexcept;
// True when SetTargetKind was given the Game Pass build.
[[nodiscard]] bool IsGamePassTarget() noexcept;
// Options of the active module whose ID is moduleId, as version 2 options.
// Empty when the module is not loaded or lists no options.
[[nodiscard]] std::vector<XScalPluginOptionV2> ReadModuleOptions(std::string_view moduleId);
// Passes value to an option of the active module whose ID is moduleId: 0 or 1
// for a toggle, the choice index, or the number. True when the module applied it.
[[nodiscard]] bool SetModuleOption(
    std::string_view moduleId, std::string_view optionId, double value) noexcept;
// An export of the active module whose ID is moduleId, or null.
[[nodiscard]] FARPROC FindModuleExport(std::string_view moduleId, const char* name) noexcept;
// PNG file of a plugin from Plugins.GetList, named by its "file" value. Empty
// when it has none. The bytes stay valid until process exit.
[[nodiscard]] std::span<const std::uint8_t> PluginPicture(std::string_view fileName) noexcept;
// The .xwm file or game track name (see FindGameTrack) of a loaded plugin, found the same way.
[[nodiscard]] std::span<const std::uint8_t> PluginMusic(std::string_view fileName) noexcept;
[[nodiscard]] bool DispatchScaleform(
    std::string_view name,
    const XScalScaleformValue* arguments,
    std::uint32_t argumentCount,
    XScalScaleformValue& result) noexcept;
}
