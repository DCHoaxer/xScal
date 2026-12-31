#include "modules/console/console_commands.hpp"

#include "api/scaleform_callbacks.hpp"
#include "api/scaleform_movie_interface.hpp"
#include "common/ascii_case.hpp"
#include "modules/console/console_print.hpp"
#include "platform/mutex_lock.hpp"
#include "xscal/movie.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <initializer_list>
#include <mutex>
#include <utility>

namespace sf::console {
namespace {

struct CommandName final {
    std::string_view name;
    CommandKind kind;
    bool needsTarget;
};

constexpr std::array kCommands{
    CommandName{"api", CommandKind::Api, false},
    CommandName{"call", CommandKind::Invoke, true},
    CommandName{"clear", CommandKind::Clear, false},
    CommandName{"get", CommandKind::Get, true},
    CommandName{"help", CommandKind::Help, false},
    CommandName{"ls", CommandKind::List, false},
    CommandName{"menus", CommandKind::Menus, false},
    CommandName{"set", CommandKind::Set, true},
    CommandName{"use", CommandKind::Use, true},
    CommandName{"xs", CommandKind::Call, true},
};

constexpr std::array<std::string_view, 10> kActingCalls{"Activity.Execute", "Perks.Equip", "Perks.Unequip",
    "Server.Join", "Server.Leave", "Team.ChangeType", "Team.Create", "Team.Join", "Team.Leave", "UI.ShowMessage"};

constexpr std::uint32_t kMostListedChildren = 200;

[[nodiscard]] bool SplitWords(std::string_view line, std::vector<Argument>& words) {
    std::size_t offset = 0;
    while ((offset = line.find_first_not_of(" \t", offset)) != std::string_view::npos) {
        Argument word;
        if (line[offset] == '"') {
            word.isQuoted = true;
            for (++offset;; ++offset) {
                if (offset >= line.size())
                    return false;
                if (line[offset] == '"')
                    break;
                if (line[offset] == '\\' && offset + 1 < line.size() &&
                    (line[offset + 1] == '"' || line[offset + 1] == '\\'))
                    ++offset;
                word.text += line[offset];
            }
            ++offset;
        } else {
            const std::size_t end = (std::min)(line.find_first_of(" \t", offset), line.size());
            word.text = line.substr(offset, end - offset);
            offset = end;
        }
        words.push_back(std::move(word));
    }
    return true;
}

[[nodiscard]] const CommandName* FindCommand(std::string_view name) noexcept {
    const auto found = std::find_if(kCommands.begin(), kCommands.end(),
        [&](const CommandName& command) { return EqualsAsciiIgnoreCase(command.name, name); });
    return found != kCommands.end() ? &*found : nullptr;
}

[[nodiscard]] bool StartsWithIgnoreCase(std::string_view text, std::string_view start) noexcept {
    return text.size() >= start.size() && EqualsAsciiIgnoreCase(text.substr(0, start.size()), start);
}

void CorrectCase(std::string& wanted) {
    std::string_view found;
    std::string_view name;
    for (std::size_t index = 0; !(name = CallNameAt(index)).empty(); ++index) {
        if (name == wanted)
            return;
        if (EqualsAsciiIgnoreCase(name, std::string_view{wanted}))
            found = name;
    }
    if (!found.empty())
        wanted = found;
}

[[nodiscard]] bool ReadDecimal(const std::string& text, double& number) noexcept {
    // strtod also reads "nan", "inf" and hex.
    if (text.find_first_not_of("0123456789+-.eE") != std::string::npos ||
        text.find_first_of("0123456789") == std::string::npos)
        return false;
    char* end = nullptr;
    number = std::strtod(text.c_str(), &end);
    return end == text.c_str() + text.size();
}

class ArgumentValues final {
public:
    [[nodiscard]] bool Add(const xscal::MovieApi& api, const Argument& argument) noexcept {
        XScalScaleformValue primitive{};
        const std::string& text = argument.text;
        int integer = 0;
        double number = 0.0;
        const char* const end = text.data() + text.size();
        const auto isWhole = [&](const std::from_chars_result& parsed) {
            return !text.empty() && parsed.ec == std::errc{} && parsed.ptr == end;
        };
        if (argument.isQuoted) {
            xscal::detail::writeStringPrimitive(text.c_str(), static_cast<std::uint32_t>(text.size()), primitive);
        } else if (text == "true" || text == "false") {
            xscal::detail::writeNumberPrimitive(text == "true", primitive);
        } else if (text == "undefined" || text == "null") {
            primitive.type = XSCAL_SCALEFORM_VALUE_UNDEFINED;
        } else if (isWhole(std::from_chars(text.data(), end, integer))) {
            xscal::detail::writeNumberPrimitive(integer, primitive);
        } else if (ReadDecimal(text, number)) {
            xscal::detail::writeNumberPrimitive(number, primitive);
        } else {
            xscal::detail::writeStringPrimitive(text.c_str(), static_cast<std::uint32_t>(text.size()), primitive);
        }
        return count_ < values_.size() && api.writePrimitive(&primitive, &values_[count_++]) != 0;
    }

    // the game would read the text of a temporary after it is gone
    bool Add(const xscal::MovieApi& api, Argument&& argument) = delete;

    [[nodiscard]] const XScalMovieValue* Data() const noexcept { return values_.data(); }
    [[nodiscard]] std::uint32_t Count() const noexcept { return count_; }

private:
    std::array<XScalMovieValue, XSCAL_SCALEFORM_MOVIE_MAX_CALL_ARGUMENTS> values_{};
    std::uint32_t count_{};
};

struct CodeObject final {
    std::uintptr_t movie{};
    xscal::Ref object;
};

std::mutex codeObjectMutex;
std::array<CodeObject, 64> codeObjects;

[[nodiscard]] CodeObject* FindCodeObject(std::uintptr_t movie) noexcept {
    const auto found = std::find_if(codeObjects.begin(), codeObjects.end(),
        [&](const CodeObject& entry) { return entry.movie == movie; });
    return found != codeObjects.end() ? &*found : nullptr;
}

[[nodiscard]] xscal::Ref FindOrMakeCodeObject(const xscal::Movie& movie) noexcept {
    const std::uintptr_t identity = movie.identity();
    {
        platform::MutexLock lock{codeObjectMutex};
        if (const CodeObject* const entry = FindCodeObject(identity); entry != nullptr)
            return entry->object;
    }
    const xscal::Ref ref = movie.retain(movie.create("Object"));
    const xscal::Value object = movie.load(ref);
    if (object.isObject() && movieapi::AttachCallTo(identity, *object.raw())) {
        platform::MutexLock lock{codeObjectMutex};
        if (CodeObject* const entry = FindCodeObject(0); entry != nullptr) {
            *entry = {identity, ref};
            return ref;
        }
    }
    movie.drop(ref);
    return {};
}

void Fail(CommandResult& result, std::initializer_list<std::string_view> parts) {
    result.text.clear();
    Append(result.text, parts);
    result.isJson = false;
    result.hasFailed = true;
}

void AppendClassName(const xscal::Value& object, std::string& text) {
    const xscal::Value value = object.call("toString");
    std::string_view name;
    if (!value.read(name))
        name = "object";
    constexpr std::string_view kStart = "[object ";
    if (name.starts_with(kStart) && name.ends_with(']')) {
        name.remove_prefix(kStart.size());
        name.remove_suffix(1);
    }
    text += name.substr(0, 60);
}

void PrintDisplayObject(XScalMovie* movie, const xscal::Value& object, CommandResult& result) {
    result.isJson = true;
    result.text = "{\"class\":\"";
    AppendClassName(object, result.text);
    result.text += '"';
    for (const char* const name : {"name", "x", "y", "width", "height", "scaleX", "scaleY", "rotation", "alpha",
             "visible", "numChildren", "currentFrame", "text", "textColor"}) {
        const xscal::Value member = object.get(name);
        if (!member.valid() || member.isUndefined())
            continue;
        Append(result.text, {",\"", name, "\":"});
        AppendValue(*movie->context, *member.raw(), result.text);
    }
    result.text += '}';
}

void Print(XScalMovie* movie, const xscal::Value& value, CommandResult& result) {
    const std::uint32_t type = value.type();
    std::string_view text;
    if (type == XSCAL_MOVIE_TYPE_DISPLAY_OBJECT) {
        PrintDisplayObject(movie, value, result);
    } else if (type == XSCAL_MOVIE_TYPE_UNDEFINED) {
        result.text = "undefined";
    } else if (value.read(text)) {
        result.text = text;
        result.isJson = !text.empty() && (text.front() == '{' || text.front() == '[') && IsJson(text);
    } else {
        AppendValue(*movie->context, *value.raw(), result.text);
        result.isJson = type == XSCAL_MOVIE_TYPE_OBJECT || type == XSCAL_MOVIE_TYPE_ARRAY;
    }
}

void ListChildren(const xscal::Value& object, CommandResult& result) {
    if (object.type() != XSCAL_MOVIE_TYPE_DISPLAY_OBJECT) {
        Fail(result, {"not a display object, read it with get"});
        return;
    }
    AppendClassName(object, result.text);
    std::uint32_t count = 0;
    if (!object.get("numChildren").read(count)) {
        result.text += ", can't have children";
        return;
    }
    Append(result.text, {", ", xscal::detail::IndexName{count}.text, " children"});
    for (std::uint32_t index = 0; index < count && index < kMostListedChildren; ++index) {
        const xscal::Value child = object.call("getChildAt", index);
        const xscal::Value nameValue = child.get("name");
        std::string_view name;
        (void)nameValue.read(name);
        bool visible = true;
        (void)child.get("visible").read(visible);
        Append(result.text, {"\n  ", xscal::detail::IndexName{index}.text, "\t", name, "\t"});
        AppendClassName(child, result.text);
        if (!visible)
            result.text += "\thidden";
    }
    if (count > kMostListedChildren)
        Append(result.text, {"\n  ", xscal::detail::IndexName{count - kMostListedChildren}.text, " more"});
}

void InvokeMember(XScalMovie* movie, const xscal::Value& object, const char* name, const Argument* text,
    const Command& command, CommandResult& result) {
    const xscal::MovieApi* const api = movieapi::Interface();
    ArgumentValues arguments;
    bool added = text == nullptr || arguments.Add(*api, *text);
    for (const Argument& argument : command.arguments)
        added = added && arguments.Add(*api, argument);
    if (!added) {
        Fail(result, {"too many arguments"});
        return;
    }
    LARGE_INTEGER frequency{};
    LARGE_INTEGER before{};
    LARGE_INTEGER after{};
    ::QueryPerformanceFrequency(&frequency);
    ::QueryPerformanceCounter(&before);
    const xscal::Value value{xscal::detail::FillTag{}, api, movie, true, [&](XScalMovieValue* out) {
        return api->invokeMember(movie, object.raw(), name, arguments.Data(), arguments.Count(), out) != 0;
    }};
    ::QueryPerformanceCounter(&after);
    result.milliseconds =
        static_cast<double>(after.QuadPart - before.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart);
    if (value.valid())
        Print(movie, value, result);
    else
        Fail(result, {"the call failed"});
}

[[nodiscard]] bool IsOwnCall(std::string_view wanted) noexcept {
    std::string_view name;
    for (std::size_t index = 0; !(name = CallNameAt(index)).empty(); ++index) {
        if (name == wanted)
            return true;
    }
    return false;
}

void RunXScalCall(XScalMovie* handle, const Command& command, CommandResult& result) {
    const xscal::Movie movie{movieapi::Interface(), handle};
    const xscal::Ref ref = FindOrMakeCodeObject(movie);
    if (!ref) {
        Fail(result, {"this menu did not get the xScal object, try again or choose another with use"});
        return;
    }
    const Argument name{command.target, true};
    InvokeMember(handle, movie.load(ref), "call", &name, command, result);
    if (result.text == "undefined" && !IsOwnCall(command.target))
        result.text += "  (not a call of xScal itself; no plugin answered either)";
}

struct PathTarget final {
    XScalMovie* movie;
    const Command& command;
    const char* member;
    CommandResult& result;
};

void RunOnValue(const PathTarget& target, const xscal::Value& value) {
    const xscal::MovieApi* const api = movieapi::Interface();
    switch (target.command.kind) {
        case CommandKind::List:
            ListChildren(value, target.result);
            return;
        case CommandKind::Set: {
            ArgumentValues argument;
            if (!argument.Add(*api, target.command.arguments.front()) ||
                api->setMember(target.movie, value.raw(), target.member, argument.Data()) == 0) {
                Fail(target.result, {"could not set it"});
                return;
            }
            // read it back, a setter can say "I'm sorry Dave, I'm afraid I can't do that"
            Print(target.movie, value.get(target.member), target.result);
            return;
        }
        case CommandKind::Invoke:
            InvokeMember(target.movie, value, target.member, nullptr, target.command, target.result);
            return;
        default:
            Print(target.movie, value, target.result);
    }
}

void WalkPath(const PathTarget& target, const xscal::Value& parent, std::string_view path) {
    if (path.empty()) {
        RunOnValue(target, parent);
        return;
    }
    const std::size_t dot = path.find('.');
    const std::string_view name = path.substr(0, dot);
    const std::string_view rest = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
    std::array<char, 128> part{};
    if (name.size() >= part.size()) {
        Fail(target.result, {"a name in the path is too long"});
        return;
    }
    name.copy(part.data(), name.size());

    const char* const partName = part.data();

    const bool isContainer = parent.type() == XSCAL_MOVIE_TYPE_DISPLAY_OBJECT;
    std::uint32_t index = 0;
    const auto parsed = std::from_chars(name.data(), name.data() + name.size(), index);
    const bool isIndex = !name.empty() && parsed.ec == std::errc{} && parsed.ptr == name.data() + name.size();
    if (!isContainer || !isIndex) {
        const xscal::Value member = parent.get(partName);
        if (member.valid() && !member.isUndefined()) {
            WalkPath(target, member, rest);
            return;
        }
    }
    if (isContainer) {
        const xscal::Value child =
            isIndex ? parent.call("getChildAt", index) : parent.call("getChildByName", partName);
        if (child.isObject()) {
            WalkPath(target, child, rest);
            return;
        }
    }
    Fail(target.result, {name, " is undefined"});
}

void RunOnPath(XScalMovie* handle, const Command& command, CommandResult& result) {
    std::string_view path = command.target;
    const char* member = "";
    if (command.kind == CommandKind::Set || command.kind == CommandKind::Invoke) {
        const std::size_t dot = path.rfind('.');
        if (dot == std::string_view::npos || dot + 1 == path.size()) {
            Fail(result, {"the path needs an object and a name, such as root1.visible"});
            return;
        }
        member = command.target.c_str() + dot + 1;
        path = path.substr(0, dot);
    }
    const std::size_t dot = path.find('.');
    const std::string first{path.substr(0, dot)};
    const xscal::Movie movie{movieapi::Interface(), handle};
    const xscal::Value start = movie.get(first.c_str());
    if (!start.valid() || start.isUndefined()) {
        Fail(result, {first, " is undefined; paths start with root1"});
        return;
    }
    WalkPath({handle, command, member, result}, start,
        dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1));
}

}  // namespace

bool ParseCommand(std::string_view line, Command& command, std::string& error) {
    command = {};
    error.clear();
    std::vector<Argument> words;
    if (!SplitWords(line, words)) {
        error = "a quote is not closed";
        return false;
    }
    if (words.empty())
        return false;
    const CommandName* const name = FindCommand(words.front().text);
    if (name == nullptr) {
        Append(error, {"unknown command ", words.front().text, ", type help"});
        return false;
    }
    command.kind = name->kind;
    std::size_t next = 1;
    if (next < words.size())
        command.target = std::move(words[next++].text);
    if (command.target.empty() && name->needsTarget) {
        Append(error, {name->name, " needs a name, type help"});
        return false;
    }
    if (command.kind == CommandKind::List && command.target.empty())
        command.target = "root1";
    for (; next < words.size(); ++next) {
        Argument& word = words[next];
        if (command.kind != CommandKind::Call || word.isQuoted) {
            command.arguments.push_back(std::move(word));
        } else if (word.text == "--watch") {
            command.watch = true;
        } else if (word.text == "--raw") {
            command.raw = true;
        } else if (word.text == "--copy") {
            command.copy = true;
        } else if (word.text == "--save") {
            if (++next == words.size()) {
                error = "--save needs a file name";
                return false;
            }
            command.saveName = std::move(words[next].text);
        } else if (word.text.starts_with("--")) {
            Append(error, {"unknown option ", word.text});
            return false;
        } else if (word.text.size() > 1 && word.text.front() == '.') {
            command.field = word.text.substr(1);
        } else {
            command.arguments.push_back(std::move(word));
        }
    }
    const bool isConfirmed = command.target.ends_with('!');
    if (isConfirmed)
        command.target.pop_back();
    if (command.target.empty() && name->needsTarget) {
        Append(error, {name->name, " needs a name, type help"});
        return false;
    }
    if (command.kind == CommandKind::Call)
        CorrectCase(command.target);
    if (command.watch && (command.copy || !command.saveName.empty())) {
        error = "--watch can't be used with --copy or --save";
        return false;
    }
    if (NeedsConfirmation(command.kind, command.target)) {
        if (!isConfirmed) {
            Append(error, {command.target, " changes something in the game or overwrites a file. To run it, type ",
                command.target, "!"});
            return false;
        }
        if (command.watch) {
            Append(error, {command.target, " can't be repeated with --watch"});
            return false;
        }
    }
    if (command.kind == CommandKind::Set && command.arguments.size() != 1) {
        error = "set needs one value, texts with spaces go in quotes";
        return false;
    }
    if (command.arguments.size() >= XSCAL_SCALEFORM_MOVIE_MAX_CALL_ARGUMENTS) {
        error = "too many arguments";
        return false;
    }
    return true;
}

bool NeedsConfirmation(CommandKind kind, std::string_view target) noexcept {
    if (kind == CommandKind::Invoke || kind == CommandKind::Set)
        return ContainsIgnoreCase(target, "BGSCodeObj");
    return kind == CommandKind::Call && (target.starts_with("write") ||
        std::find(kActingCalls.begin(), kActingCalls.end(), target) != kActingCalls.end());
}

bool ContainsIgnoreCase(std::string_view text, std::string_view part) noexcept {
    for (std::size_t offset = 0; offset + part.size() <= text.size(); ++offset) {
        if (EqualsAsciiIgnoreCase(text.substr(offset, part.size()), part))
            return true;
    }
    return false;
}

std::string CompleteLine(std::string_view line, std::string& matches) {
    matches.clear();
    const std::size_t space = line.find_last_of(' ');
    const std::string_view word = space == std::string_view::npos ? line : line.substr(space + 1);
    const bool isCall = space != std::string_view::npos && EqualsAsciiIgnoreCase(line.substr(0, space), std::string_view{"xs"});
    std::string completed{line};
    if (space != std::string_view::npos && !isCall)
        return completed;
    std::string_view shared;
    std::size_t count = 0;
    for (std::size_t index = 0;; ++index) {
        const std::string_view name = isCall ? CallNameAt(index)
            : index < kCommands.size() ? kCommands[index].name : std::string_view{};
        if (name.empty())
            break;
        if (!StartsWithIgnoreCase(name, word))
            continue;
        if (count++ == 0)
            shared = name;
        std::size_t length = 0;
        while (length < shared.size() && length < name.size() && shared[length] == name[length])
            ++length;
        shared = shared.substr(0, length);
        Append(matches, {matches.empty() ? "" : "   ", name});
    }
    if (count != 0 && shared.size() >= word.size()) {
        completed.resize(line.size() - word.size());
        completed += shared;
    }
    if (count == 1) {
        completed += ' ';
        matches.clear();
    }
    return completed;
}

std::string_view HelpText() noexcept {
    return "xs Game.GetTarget\tcalls xScal and prints the JSON; add arguments after the name\n"
           "    .health\tprints one field\n"
           "    --watch\trepeats the call 4 times a second until the next command\n"
           "    --raw --copy --save name\tunformatted, to the clipboard, to Data\\XSCAL\\Console\\name.json\n"
           "api text\tlists the xScal calls with that text in the name; Tab completes names\n"
           "menus\tlists the running menus\n"
           "use HUDMenu\tpicks the menu the commands below work on\n"
           "ls root1.Menu_mc\tlists the children; numbers work in paths too, such as root1.0\n"
           "get root1.x\tprints a value\n"
           "set root1.alpha 0.5\tchanges a value\n"
           "call root1.stop\tcalls a function; add arguments after the path\n"
           "clear\tempties the console";
}

void RunInMovie(XScalMovie* movie, const Command& command, CommandResult& result) {
    if (command.kind == CommandKind::Call)
        RunXScalCall(movie, command, result);
    else
        RunOnPath(movie, command, result);
}

void ForgetMovie(std::uintptr_t identity) noexcept {
    platform::MutexLock lock{codeObjectMutex};
    if (CodeObject* const entry = FindCodeObject(identity); entry != nullptr)
        *entry = {};
}

}  // namespace sf::console
