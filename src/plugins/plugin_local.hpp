#pragma once

#include "plugins/plugin_signature.hpp"

#include <Windows.h>

#include <cstdint>
#include <string>

struct IDXGISwapChain;

namespace sf::plugins {

struct PluginIdentity {
    std::wstring fileName;
    std::string name;
    // Empty for a plugin that was refused before its code ran.
    std::string id;
    std::uint32_t developerId{};
    signing::Hash fileHash{};
    signing::PluginSignature signature{};
};

}  // namespace sf::plugins

// A build with XSCAL_LOCAL_PLUGINS brings its own versions of these.
namespace sf::plugins::local {

#ifdef XSCAL_LOCAL_PLUGINS
// LoadLibraryEx for a plugin DLL. Sets the last error when it returns null.
[[nodiscard]] HMODULE Load(const wchar_t* path, const wchar_t* fileName, std::uint32_t developerId) noexcept;
// For a DLL that is freed again.
void Forget(HMODULE library) noexcept;
// Call it after the plugin's load function, with the same library.
void Add(HMODULE library, const PluginIdentity& plugin) noexcept;
// function is empty when the file itself is the problem. text reads after
// "the plugin", e.g. "imports CreateRemoteThread".
void AddRefused(const PluginIdentity& plugin, std::string function, std::string text) noexcept;
// Call it once, after the last plugin.
void Start() noexcept;
void OnPresent() noexcept;
// Before xScal hooks the swap chain.
void OnSwapChain(IDXGISwapChain* swapChain) noexcept;
#else
[[nodiscard]] inline HMODULE Load(const wchar_t* path, const wchar_t*, std::uint32_t) noexcept {
    return ::LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}
inline void Forget(HMODULE) noexcept {}
inline void Add(HMODULE, const PluginIdentity&) noexcept {}
inline void AddRefused(const PluginIdentity&, std::string, std::string) noexcept {}
inline void Start() noexcept {}
inline void OnPresent() noexcept {}
inline void OnSwapChain(IDXGISwapChain*) noexcept {}
#endif

}  // namespace sf::plugins::local
