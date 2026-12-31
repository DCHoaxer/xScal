#include "modules/core/magic_update_jobs.hpp"

#include "platform/diagnostics.hpp"
#include "platform/native_access.hpp"

#include <Windows.h>

namespace sf::modules {
namespace {

std::uintptr_t settingAddress{};

[[nodiscard]] bool isWritable(std::uintptr_t address) noexcept
{
    MEMORY_BASIC_INFORMATION memory{};
    return VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) != 0 &&
        memory.State == MEM_COMMIT &&
        (memory.Protect == PAGE_READWRITE || memory.Protect == PAGE_WRITECOPY);
}

}

void SetMagicUpdateSetting(std::uintptr_t valueAddress) noexcept
{
    settingAddress = valueAddress;
}

void TurnOnMagicUpdateJobs() noexcept
{
    if (settingAddress == 0)
        return;
    std::uint8_t value = 0;
    if (!platform::TryCopyBytes(reinterpret_cast<const void*>(settingAddress), &value, sizeof(value)) ||
        value > 1 || !isWritable(settingAddress)) {
        DiagnosticLog("xScal MagicUpdate: unexpected bJobifyMagicUpdate value; left alone");
        return;
    }
    *reinterpret_cast<volatile std::uint8_t*>(settingAddress) = 1;
    DiagnosticLogFormat("xScal MagicUpdate: bJobifyMagicUpdate %u -> 1", static_cast<unsigned>(value));
}

}  // namespace sf::modules
