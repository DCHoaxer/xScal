#pragma once

#include "config/target_profile.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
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
    // A call from a C++ plugin through xscal.calls. arguments leave out the
    // name, like the plugin callbacks get them.
    [[nodiscard]] bool DispatchNative(
        std::string_view name,
        const XScalScaleformValue* arguments,
        std::uint32_t argumentCount,
        ScaleformResult& result) const noexcept;

private:
    FileCommandService& fileCommands_;
    InputState& input_;
    datamanager::PipBoyStatsEffectsProvider& statsEffects_;
    datamanager::PlayerMapPositionProvider& playerMapPosition_;
    datamanager::PipBoyProviders& pipBoy_;
    std::atomic<TargetKind> targetKind_{TargetKind::Steam};
    PluginScaleformDispatch pluginDispatch_;
};


// The router xscal.calls runs calls on; until it is set, call() returns 0.
void SetNativeCallRouter(const ScaleformCallbackRouter* router) noexcept;
[[nodiscard]] const XScalCallsV1* NativeCallsInterface() noexcept;

}
