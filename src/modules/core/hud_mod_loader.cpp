#include "modules/core/hud_mod_loader.hpp"

#include "api/scaleform_movie_interface.hpp"
#include "modules/core/ba2_mod_list.hpp"
#include "modules/core/ba2_mod_switch.hpp"
#include "modules/core/hud_mod_list.hpp"
#include "platform/diagnostics.hpp"
#include "platform/win32_file.hpp"
#include "xscal/movie.hpp"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace sf::modules {
namespace {

constexpr std::uint64_t kLoadTimeoutMs = 30'000;

struct FoundMod final {
    std::string name;
    std::vector<std::string> menus;
};

struct Search final {
    std::vector<FoundMod> mods;
    std::string hudModLoaderIni;
    std::atomic<bool> done{};
};

std::mutex foundMutex;
std::optional<std::vector<std::string>> lastFound;

[[nodiscard]] std::wstring DataPath(const wchar_t* path) {
    platform::ExecutableRelativePath full;
    if (!platform::ResolveExecutableRelativePath(path, full))
        return {};
    return std::wstring(full.c_str(), full.length);
}

void ReadMenus(FoundMod& mod, bool found, std::string_view text) {
    mod.menus.assign(1, std::string(hudmods::kHudMenu));
    if (!found)
        return;
    if (!hudmods::ReadModMenus(text, mod.menus))
        DiagnosticLogFormat("xScal HUD mods: %s.json is not valid, the mod starts in the HUD", mod.name.c_str());
    for (const std::string& menu : mod.menus) {
        if (!hudmods::IsSupportedMenu(menu))
            DiagnosticLogFormat("xScal HUD mods: %s.json lists a menu xScal can't start mods in: %.64s",
                mod.name.c_str(), menu.c_str());
    }
}

[[nodiscard]] FoundMod* AddMod(std::vector<FoundMod>& mods, std::string_view path) {
    const std::optional<std::string_view> name = hudmods::XScalModName(path);
    if (!name || std::any_of(mods.begin(), mods.end(),
            [&](const FoundMod& each) { return hudmods::SameModName(each.name, *name); }))
        return nullptr;
    return &mods.emplace_back(FoundMod{std::string(*name), {}});
}

void AddLooseMods(std::vector<FoundMod>& mods) {
    WIN32_FIND_DATAW file{};
    const HANDLE search = ::FindFirstFileW(DataPath(L"Data\\Interface\\*.swfxl").c_str(), &file);
    if (search == INVALID_HANDLE_VALUE)
        return;
    do {
        std::string path = "interface\\";
        for (const wchar_t* letter = file.cFileName; *letter != 0; ++letter)
            path += *letter < 0x80 ? static_cast<char>(*letter) : '?';
        FoundMod* const mod = AddMod(mods, path);
        if (mod == nullptr)
            continue;
        const std::wstring json = L"Data\\Interface\\" + std::wstring(mod->name.begin(), mod->name.end()) + L".json";
        platform::ExecutableRelativePath jsonPath;
        std::string text;
        const bool found = platform::ResolveExecutableRelativePath(json.c_str(), jsonPath) &&
            platform::ReadBoundedFile(jsonPath, hudmods::kMaximumModJsonBytes, text);
        ReadMenus(*mod, found, text);
    } while (::FindNextFileW(search, &file));
    (void)::FindClose(search);
}

void AddArchivedMod(std::vector<FoundMod>& mods, const std::wstring& archive, const ba2::ArchiveTable& table,
    std::string_view path) {
    FoundMod* const mod = AddMod(mods, path);
    if (mod == nullptr)
        return;
    const auto key = std::find(table.keys.begin(), table.keys.end(),
        ba2::ComputePathKey("interface\\" + mod->name + ".json"));
    std::string text;
    if (key != table.keys.end() &&
        !ba2::ReadArchiveFile(archive, table, static_cast<std::size_t>(key - table.keys.begin()),
            hudmods::kMaximumModJsonBytes, text))
        DiagnosticLogFormat("xScal HUD mods: could not read %s.json from its archive", mod->name.c_str());
    ReadMenus(*mod, !text.empty(), text);
}

[[nodiscard]] std::vector<FoundMod> FindMods() {
    const std::uint32_t extension = ba2::ComputePathKey("a.swfxl").extension;
    std::vector<FoundMod> mods;
    for (const std::wstring& archive : ListLoadedModArchives()) {
        ba2::ArchiveTable table;
        if (!ba2::ReadArchiveTable(archive, table))
            continue;
        std::vector<std::uint32_t> files;
        for (std::size_t i = 0; i < table.keys.size(); ++i) {
            if (table.keys[i].extension == extension)
                files.push_back(static_cast<std::uint32_t>(i));
        }
        std::vector<std::string> names;
        if (!ba2::ReadArchiveFileNames(archive, table.nameTableOffset, files, names))
            DiagnosticLog("xScal HUD mods: an archive with a .swfxl file has no readable name table");
        for (const std::string& name : names)
            AddArchivedMod(mods, archive, table, name);
    }
    AddLooseMods(mods);

    std::vector<std::string> names;
    for (const FoundMod& mod : mods)
        names.push_back(mod.name);
    const std::scoped_lock lock{foundMutex};
    lastFound = std::move(names);
    return mods;
}

void RunSearch(const std::shared_ptr<Search>& search) noexcept {
    try {
        search->mods = FindMods();
        platform::ExecutableRelativePath ini;
        if (platform::ResolveExecutableRelativePath(L"Data\\hudmodloader.ini", ini))
            (void)platform::ReadBoundedFile(ini, 1u << 20, search->hudModLoaderIni);
    } catch (...) {
        search->mods.clear();
        DiagnosticLog("xScal HUD mods: the search for HUD mods failed");
    }
    search->done.store(true, std::memory_order_release);
}

// archives can change while the game runs, so every new menu searches again
[[nodiscard]] std::shared_ptr<Search> StartSearch() noexcept {
    try {
        auto search = std::make_shared<Search>();
        std::thread([search] { RunSearch(search); }).detach();
        return search;
    } catch (...) {
        DiagnosticLog("xScal HUD mods: could not start the search for HUD mods");
        return nullptr;
    }
}

class HudModLoaderPatch final : public xscal::MoviePatch {
public:
    HudModLoaderPatch(const char* swfName, std::string_view menu) : MoviePatch(swfName, wantFrames), menu_(menu) {}

    void onLoad(xscal::Movie& movie) override {
        clear();
        movieIdentity_ = movie.identity();
        search_ = StartSearch();
    }

    void onUnload(xscal::Movie& movie) override {
        if (movie.identity() != movieIdentity_)
            return;
        for (Mod& mod : mods_)
            movie.drop(mod.loader);
        movie.drop(codeObject_);
        clear();
    }

    void onFrame(xscal::Movie& movie) override {
        if (movieIdentity_ == 0 || movie.identity() != movieIdentity_)
            return;
        if (search_ != nullptr) {
            if (search_->done.load(std::memory_order_acquire))
                startLoads(movie);
            return;
        }
        // one mod per frame, else it's one long freeze and we get the blame
        for (std::size_t i = 0; i < mods_.size(); ++i) {
            if (addToMenu(movie, mods_[i])) {
                mods_.erase(mods_.begin() + static_cast<std::ptrdiff_t>(i));
                return;
            }
        }
    }

private:
    struct Mod final {
        std::string name;
        xscal::Ref loader;
        std::uint64_t startedAt{};
    };

    void clear() {
        movieIdentity_ = 0;
        search_.reset();
        mods_.clear();
        codeObject_ = {};
        codeObjectReady_ = false;
    }

    void startLoads(xscal::Movie& movie) {
        const xscal::Value domain = movie.get("root1.loaderInfo.applicationDomain");
        if (!domain.isObject())
            return;
        const std::shared_ptr<Search> search = std::move(search_);
        search_.reset();
        try {
            std::vector<std::string> names;
            for (const FoundMod& mod : search->mods) {
                if (std::any_of(mod.menus.begin(), mod.menus.end(),
                        [&](const std::string& menu) { return hudmods::SameModName(menu, menu_); }))
                    names.push_back(mod.name);
            }
            for (std::string& name : hudmods::ModsToStart(names, search->hudModLoaderIni)) {
                xscal::Value loader = movie.create("flash.display.Loader");
                const xscal::Value request = movie.create("flash.net.URLRequest");
                // the menu's own domain, so the mod finds the game's classes
                const xscal::Value context = movie.create("flash.system.LoaderContext");
                if (!loader.isObject() || !request.isObject() || !request.set("url", (name + ".swfxl").c_str()) ||
                    !context.isObject() || !context.set("applicationDomain", domain) ||
                    !loader.call("load", request, context).valid()) {
                    DiagnosticLogFormat("xScal HUD mods: could not load %s.swfxl", name.c_str());
                    continue;
                }
                const xscal::Ref ref = movie.retain(std::move(loader));
                if (ref)
                    mods_.push_back(Mod{std::move(name), ref, ::GetTickCount64()});
            }
        } catch (...) {
            DiagnosticLog("xScal HUD mods: out of memory while loading HUD mods");
        }
    }

    [[nodiscard]] bool prepareCodeObject(xscal::Movie& movie) {
        if (codeObjectReady_)
            return true;
        if (!codeObject_)
            codeObject_ = movie.retain(movie.create("Object"));
        const xscal::Value object = movie.load(codeObject_);
        // another thread may be attaching, try again next frame
        codeObjectReady_ = object.isObject() && movieapi::AttachCallTo(movieIdentity_, *object.raw());
        return codeObjectReady_;
    }

    [[nodiscard]] bool addToMenu(xscal::Movie& movie, Mod& mod) {
        const xscal::Value loader = movie.load(mod.loader);
        const xscal::Value content = loader.get("content");
        const std::uint64_t loadMs = ::GetTickCount64() - mod.startedAt;
        if (!content.isObject() || !prepareCodeObject(movie)) {
            if (loadMs < kLoadTimeoutMs)
                return false;
            DiagnosticLogFormat("xScal HUD mods: %s.swfxl did not load", mod.name.c_str());
            movie.drop(mod.loader);
            return true;
        }
        // mods look for it when added to the stage, so set it first
        const bool given = content.set("__SFCodeObj", movie.load(codeObject_));
        const std::uint64_t before = ::GetTickCount64();
        const bool added = movie.get("root1").call("addChild", loader).valid();
        DiagnosticLogFormat("xScal HUD mods: %s %s %s, loaded in %llu ms, started in %llu ms%s", mod.name.c_str(),
            added ? "started in" : "could not be added to", menu_.data(), static_cast<unsigned long long>(loadMs),
            static_cast<unsigned long long>(::GetTickCount64() - before),
            given ? "" : "; it has no public __SFCodeObj variable");
        movie.drop(mod.loader);
        return true;
    }

    std::string_view menu_;
    std::uintptr_t movieIdentity_{};
    std::shared_ptr<Search> search_;
    std::vector<Mod> mods_;
    xscal::Ref codeObject_;
    bool codeObjectReady_{};
};

HudModLoaderPatch hudPatch{"HUDMenu.swf", hudmods::kHudMenu};
HudModLoaderPatch mainMenuPatch{"seventysixmenu.swf", hudmods::kMainMenu};

}  // namespace

std::vector<std::string> XScalHudMods() {
    {
        const std::scoped_lock lock{foundMutex};
        if (lastFound)
            return *lastFound;
    }
    std::vector<std::string> names;
    for (const FoundMod& mod : FindMods())
        names.push_back(mod.name);
    return names;
}

void InstallHudModLoader() noexcept {
    (void)hudPatch.install(movieapi::Interface());
    (void)mainMenuPatch.install(movieapi::Interface());
}

}  // namespace sf::modules
