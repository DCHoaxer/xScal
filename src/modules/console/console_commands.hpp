#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct XScalMovie;

namespace sf::console {

enum class CommandKind { Help, Api, Menus, Use, Clear, Call, List, Get, Set, Invoke };

struct Argument final {
    std::string text;
    bool isQuoted{};
};

struct Command final {
    CommandKind kind{CommandKind::Help};
    std::string target;
    std::vector<Argument> arguments;
    std::string field;
    std::string saveName;
    bool watch{};
    bool raw{};
    bool copy{};
};

struct CommandResult final {
    std::string text;
    bool isJson{};
    bool hasFailed{};
    double milliseconds{};
};

[[nodiscard]] bool ParseCommand(std::string_view line, Command& command, std::string& error);

// need a ! after the name, they act in the live game or overwrite files
[[nodiscard]] bool NeedsConfirmation(CommandKind kind, std::string_view target) noexcept;

[[nodiscard]] std::string CompleteLine(std::string_view line, std::string& matches);

[[nodiscard]] bool ContainsIgnoreCase(std::string_view text, std::string_view part) noexcept;

[[nodiscard]] std::string_view HelpText() noexcept;

void RunInMovie(XScalMovie* movie, const Command& command, CommandResult& result);

void ForgetMovie(std::uintptr_t identity) noexcept;

}  // namespace sf::console
