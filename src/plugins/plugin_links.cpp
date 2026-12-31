#include "plugins/plugin_links.hpp"

#include "platform/diagnostics.hpp"
#include "plugins/plugin_info.hpp"

#include <Windows.h>
#include <intrin.h>
#include <objbase.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace sf::plugins {
namespace {

constexpr std::string_view kScheme = "https://";
constexpr std::size_t kMaximumLinkLength = 2048;
constexpr std::size_t kMaximumShownLength = 300;

struct LinkQuestion {
    std::string url;
    std::string host;
    std::string plugin;
    XScalLinkAnswerFn answered;
    void* userData;
};

// One question at a time, so a plugin cannot cover the game with them.
volatile LONG questionOpen{};

std::string PluginName(const void* codeAddress) {
    HMODULE library{};
    if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(codeAddress), &library)) return "A plugin";
    PluginInfo info;
    std::span<const std::uint8_t> picture;
    std::span<const std::uint8_t> music;
    if (ReadPluginInfo(library, info, picture, music) == nullptr) return info.name;
    char path[MAX_PATH]{};
    const DWORD length = ::GetModuleFileNameA(library, path, MAX_PATH);
    const std::string_view text{path, length};
    return std::string{text.substr(text.find_last_of('\\') + 1)};
}

std::wstring Widen(std::string_view text) {
    const int size = static_cast<int>(text.size());
    const int length = ::MultiByteToWideChar(CP_UTF8, 0, text.data(), size, nullptr, 0);
    std::wstring wide(static_cast<std::size_t>((std::max)(length, 0)), L'\0');
    (void)::MultiByteToWideChar(CP_UTF8, 0, text.data(), size, wide.data(), length);
    return wide;
}

[[nodiscard]] bool AskAndOpen(const LinkQuestion& question) {
    std::string shown = question.url.substr(0, kMaximumShownLength);
    if (shown.size() < question.url.size()) shown += "...";
    const std::wstring text = Widen(question.plugin + " wants to open a page on " + question.host +
        " in your browser.\n\n" + shown + "\n\nOpen it?");
    // No is the default, because a key pressed for the game would answer the box.
    if (::MessageBoxW(nullptr, text.c_str(), L"xScal",
            MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) != IDYES) return false;
    return OpenInBrowser(Widen(question.url).c_str());
}

DWORD WINAPI AskPlayer(LPVOID parameter) noexcept {
    const std::unique_ptr<LinkQuestion> question{static_cast<LinkQuestion*>(parameter)};
    bool opened = false;
    try {
        opened = AskAndOpen(*question);
    } catch (...) {
    }
    ::InterlockedExchange(&questionOpen, 0);
    if (question->answered != nullptr) question->answered(question->userData, opened ? 1 : 0);
    return 0;
}

int32_t __cdecl OpenLink(
    void*, const char* url, XScalLinkAnswerFn answered, void* userData) noexcept {
    if (url == nullptr) return 0;
    std::string_view host;
    if (!IsLinkAllowed({url, ::strnlen(url, kMaximumLinkLength + 1)}, host)) return 0;
    if (::InterlockedCompareExchange(&questionOpen, 1, 0) != 0) return 0;
    HANDLE thread{};
    try {
        auto question = std::make_unique<LinkQuestion>(LinkQuestion{
            url, std::string{host}, PluginName(_ReturnAddress()), answered, userData});
        thread = ::CreateThread(nullptr, 0, &AskPlayer, question.get(), 0, nullptr);
        if (thread != nullptr) (void)question.release();
    } catch (...) {
    }
    if (thread == nullptr) {
        ::InterlockedExchange(&questionOpen, 0);
        return 0;
    }
    (void)::CloseHandle(thread);
    return 1;
}

constexpr XScalLinksV1 kLinks{sizeof(XScalLinksV1), XSCAL_LINKS_API_VERSION, nullptr, &OpenLink};

}  // namespace

bool IsLinkAllowed(std::string_view url, std::string_view& host) noexcept {
    if (url.size() > kMaximumLinkLength || url.size() <= kScheme.size() ||
        ::_strnicmp(url.data(), kScheme.data(), kScheme.size()) != 0) return false;
    if (!std::all_of(url.begin(), url.end(), [](char letter) {
            return letter > 0x20 && letter < 0x7F && letter != '"' && letter != '\\' && letter != '<' && letter != '>';
        })) return false;
    const std::string_view rest = url.substr(kScheme.size());
    host = rest.substr(0, rest.find_first_of("/?#"));
    // "https://known.site@other.site" opens other.site.
    return !host.empty() && host.find('@') == std::string_view::npos;
}

bool OpenInBrowser(const wchar_t* url) noexcept {
    const HRESULT com = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const auto result = reinterpret_cast<INT_PTR>(
        ::ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL));
    if (SUCCEEDED(com)) ::CoUninitialize();
    // ShellExecute reports success with a value above 32.
    if (result <= 32)
        DiagnosticLogFormatImmediate("xScal: could not open %ls (%d)", url, static_cast<int>(result));
    return result > 32;
}

const XScalLinksV1* LinksInterface() noexcept {
    return &kLinks;
}

}  // namespace sf::plugins
