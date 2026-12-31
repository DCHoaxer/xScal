#pragma once

#include "config/target_profile.hpp"
#include "scaleform/calling_swf.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

struct XScalCallsV1;
struct XScalScaleformValue;

namespace sf {

class FileCommandService;
class InputState;
struct ScaleformCall;
struct ScaleformResult;

namespace datamanager {
class PipBoyStatsEffectsProvider;
class PlayerMapPositionProvider;
struct PipBoyProviders;
}

using PluginScaleformDispatch = bool(*)(
    std::string_view name,
    const XScalScaleformValue* arguments,
    std::uint32_t argumentCount,
    XScalScaleformValue& result) noexcept;

class ScaleformCallbackRouter final {
public:
    static constexpr std::size_t kMaximumNameLength = 64;

    ScaleformCallbackRouter(
        FileCommandService& fileCommands,
        InputState& input,
        datamanager::PipBoyStatsEffectsProvider& statsEffects,
        datamanager::PlayerMapPositionProvider& playerMapPosition,
        datamanager::PipBoyProviders& pipBoy,
        PluginScaleformDispatch pluginDispatch = nullptr) noexcept;

    void SetTargetKind(TargetKind targetKind) noexcept;
    [[nodiscard]] bool Dispatch(
        std::string_view name,
        const ScaleformCall& call) const noexcept;
    // __SFCodeObj.callAsObject. The data calls return an object, or nothing while
    // there is no data. Every other name does what Dispatch does.
    [[nodiscard]] bool DispatchAsObject(
        std::string_view name,
        const ScaleformCall& call) const noexcept;
    // A call from a C++ plugin through xscal.calls. arguments leave out the
    // name, like the plugin callbacks get them.
    [[nodiscard]] bool DispatchNative(
        std::string_view name,
        const XScalScaleformValue* arguments,
        std::uint32_t argumentCount,
        ScaleformResult& result) const noexcept;

    [[nodiscard]] InputState& Input() const noexcept { return input_; }
    [[nodiscard]] datamanager::PipBoyStatsEffectsProvider& StatsEffects() const noexcept { return statsEffects_; }
    [[nodiscard]] datamanager::PipBoyProviders& PipBoy() const noexcept { return pipBoy_; }

private:
    FileCommandService& fileCommands_;
    InputState& input_;
    datamanager::PipBoyStatsEffectsProvider& statsEffects_;
    datamanager::PlayerMapPositionProvider& playerMapPosition_;
    datamanager::PipBoyProviders& pipBoy_;
    std::atomic<TargetKind> targetKind_{TargetKind::Steam};
    PluginScaleformDispatch pluginDispatch_;
};


[[nodiscard]] std::string_view CallNameAt(std::size_t index) noexcept;

// The cache slot for ReadGameObject, kGameObjectSlotCount for a call without one.
[[nodiscard]] std::size_t FindGameObjectSlot(std::string_view name) noexcept;

// The JSON of Game.GetTarget. The movie to look for the enemy meter in first.
void ReadTargetJson(void* movieRoot, std::string& json) noexcept;

// The JSON of Game.GetStatus and Game.GetEffects, read now. False without data.
[[nodiscard]] bool ReadStatusJson(std::string& json) noexcept;
[[nodiscard]] bool ReadEffectsJson(std::string& json) noexcept;
// Go up when the game changed them, 0 when they can't be read.
[[nodiscard]] std::uint32_t FindStatusChangeNumber() noexcept;
[[nodiscard]] std::uint32_t FindEffectsChangeNumber() noexcept;

// The router xscal.calls runs calls on; until it is set, call() returns 0.
void SetNativeCallRouter(const ScaleformCallbackRouter* router) noexcept;
[[nodiscard]] InputState* NativeCallInput() noexcept;
[[nodiscard]] std::string_view CallingMod(const void* thisObject, SwfName& name) noexcept;
// a session left open would refuse every later Input.BeginInput
void EndMovieTextInput(void* movieRoot) noexcept;
[[nodiscard]] const XScalCallsV1* NativeCallsInterface() noexcept;

}
