#pragma once

#include "common/json.hpp"
#include "scaleform/json_as3_value.hpp"
#include "scaleform/scaleform_layout.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace sf {

inline constexpr json::ParseOptions kGameJsonOptions{
    json::NumberSyntax::Any,
    layout::kMaxReturnStringLength,
    json::kMaximumParserDepth,
    false,
};

// Walks JSON text. Only finds where values end, json::ParseDocument checks them.
class JsonTextReader final {
public:
    explicit JsonTextReader(std::string_view text) noexcept : text_{text} {}

    [[nodiscard]] std::size_t Offset() const noexcept { return offset_; }
    [[nodiscard]] std::string_view TextFrom(std::size_t start) const noexcept {
        return text_.substr(start, offset_ - start);
    }
    [[nodiscard]] char Peek() noexcept {
        while (offset_ < text_.size() && (text_[offset_] == ' ' || text_[offset_] == '\n' ||
                text_[offset_] == '\r' || text_[offset_] == '\t')) {
            ++offset_;
        }
        return offset_ < text_.size() ? text_[offset_] : '\0';
    }
    [[nodiscard]] bool Skip(char expected) noexcept {
        const bool matches = Peek() == expected;
        offset_ += matches ? 1 : 0;
        return matches;
    }
    [[nodiscard]] bool Skip(std::string_view expected) noexcept {
        const bool matches = text_.substr(offset_).starts_with(expected);
        offset_ += matches ? expected.size() : 0;
        return matches;
    }

    // Reads "name": without decoding escapes.
    [[nodiscard]] bool ReadName(std::string_view& name) noexcept {
        (void)Peek();
        const std::size_t start = offset_;
        if (!SkipString()) {
            return false;
        }
        name = text_.substr(start + 1, offset_ - start - 2);
        return Skip(':');
    }

    [[nodiscard]] bool SkipValue() noexcept {
        (void)Peek();
        std::size_t depth{};
        while (offset_ < text_.size()) {
            const char character = text_[offset_];
            if (character == '"') {
                if (!SkipString()) {
                    return false;
                }
                if (depth == 0) {
                    return true;
                }
                continue;
            }
            if (character == '{' || character == '[') {
                ++depth;
            } else if (character == '}' || character == ']') {
                if (depth == 0) {
                    return true;
                }
                if (--depth == 0) {
                    ++offset_;
                    return true;
                }
            } else if (depth == 0 && (character == ',' || character == ' ' || character == '\n' ||
                           character == '\r' || character == '\t')) {
                return true;
            }
            ++offset_;
        }
        return depth == 0;
    }

private:
    [[nodiscard]] bool SkipString() noexcept {
        if (offset_ >= text_.size() || text_[offset_] != '"') {
            return false;
        }
        // Local copies, the compiler reloads the members for every character.
        const char* const text = text_.data();
        const std::size_t size = text_.size();
        std::size_t offset = offset_ + 1;
        while (offset < size && text[offset] != '"') {
            offset += text[offset] == '\\' ? 2 : 1;
        }
        offset_ = (std::min)(offset + 1, size);
        return offset < size;
    }

    std::string_view text_;
    std::size_t offset_{};
};

// The objects and arrays in a JSON text and what is in them, up to a depth.
struct JsonOutline final {
    struct Node final {
        std::string_view name;
        // Empty for plain values.
        std::string_view container;
        std::vector<Node> children;
    };
    static constexpr std::size_t kMaximumDepth = 8;

    [[nodiscard]] static bool Read(JsonTextReader& reader, Node& node, std::size_t depth = 0) {
        const char open = reader.Peek();
        const std::size_t start = reader.Offset();
        if ((open != '{' && open != '[') || depth == kMaximumDepth) {
            return reader.SkipValue();
        }
        const char close = open == '{' ? '}' : ']';
        (void)reader.Skip(open);
        while (!reader.Skip(close)) {
            if (!node.children.empty() && !reader.Skip(',')) {
                return false;
            }
            Node& child = node.children.emplace_back();
            if ((open == '{' && !reader.ReadName(child.name)) || !Read(reader, child, depth + 1)) {
                return false;
            }
        }
        node.container = reader.TextFrom(start);
        return true;
    }
};

// WriteJsonAsAs3Value that takes what didn't change from oldValue.
// Writer also needs GetMember, false for plain values.
template <class Writer>
[[nodiscard]] bool WriteChangedJson(
    Writer& writer,
    JsonTextReader& reader,
    const JsonOutline::Node& old,
    typename Writer::Value& oldValue,
    typename Writer::Value& out) {
    // Covers a few new, removed or moved items.
    constexpr std::size_t kItemsTried = 8;
    const char open = reader.Peek();
    if ((open != '{' && open != '[') || old.container.empty() || old.container.front() != open) {
        return false;
    }
    const bool isArray = open == '[';
    const std::size_t oldCount = old.children.size();
    if (!(isArray ? writer.Array(out) : writer.Object(out))) {
        return false;
    }
    (void)reader.Skip(open);

    typename Writer::Value value{};
    typename Writer::Value oldChild{};
    const auto writeChildren = [&]() -> bool {
        std::string name;
        std::size_t expected{};
        for (std::size_t index = 0; !reader.Skip(isArray ? ']' : '}'); ++index) {
            std::string_view memberName;
            // An escaped name would need decoding. None of the game's names has one.
            if ((index != 0 && !reader.Skip(',')) || (!isArray && !reader.ReadName(memberName)) ||
                memberName.find('\\') != std::string_view::npos) {
                return false;
            }
            (void)reader.Peek();
            std::size_t found = oldCount;
            bool isSame = false;
            for (std::size_t tried = 0; tried < std::min(kItemsTried, oldCount) && !isSame; ++tried) {
                const std::size_t candidate = (expected + tried) % oldCount;
                const JsonOutline::Node& child = old.children[candidate];
                if (!isArray && child.name != memberName) {
                    continue;
                }
                isSame = !child.container.empty() && reader.Skip(child.container);
                if (isSame || !isArray || tried == 0) {
                    found = candidate;
                }
                if (!isArray) {
                    break;
                }
            }
            expected = found < oldCount ? found + 1 : expected;

            name = isArray ? std::to_string(index) : std::string{memberName};
            bool isWritten = false;
            if (found < oldCount && !old.children[found].container.empty()) {
                const std::string oldName = isArray ? std::to_string(found) : name;
                const char next = isSame ? '\0' : reader.Peek();
                if (!isSame && next != old.children[found].container.front()) {
                    // Not an object or array any more.
                } else if (!writer.GetMember(oldValue, oldName.c_str(), oldChild)) {
                    if (isSame) {
                        return false;
                    }
                } else if (isSame) {
                    isWritten = writer.SetMember(out, name.c_str(), oldChild);
                    writer.Release(oldChild);
                    if (!isWritten) {
                        return false;
                    }
                } else {
                    isWritten = WriteChangedJson(writer, reader, old.children[found], oldChild, value) &&
                        writer.SetMember(out, name.c_str(), value);
                    writer.Release(oldChild);
                    writer.Release(value);
                    if (!isWritten) {
                        return false;
                    }
                }
            }
            if (isWritten) {
                continue;
            }
            const std::size_t start = reader.Offset();
            json::Document document;
            isWritten = reader.SkipValue() &&
                json::ParseDocument(reader.TextFrom(start), kGameJsonOptions, document) &&
                WriteJsonAsAs3Value(writer, document.Root(), value) &&
                writer.SetMember(out, name.c_str(), value);
            writer.Release(value);
            if (!isWritten) {
                return false;
            }
        }
        return true;
    };
    try {
        if (writeChildren()) {
            return true;
        }
    } catch (...) {
        writer.Release(oldChild);
        writer.Release(value);
        writer.Release(out);
        throw;
    }
    writer.Release(out);
    return false;
}

// Builds text from the object oldValue, which was built from oldText.
template <class Writer>
[[nodiscard]] bool WriteChangedJson(
    Writer& writer,
    std::string_view text,
    std::string_view oldText,
    typename Writer::Value& oldValue,
    typename Writer::Value& out) {
    JsonTextReader oldReader{oldText};
    JsonOutline::Node old;
    JsonTextReader reader{text};
    if (!JsonOutline::Read(oldReader, old) || !WriteChangedJson(writer, reader, old, oldValue, out)) {
        return false;
    }
    if (reader.Peek() == '\0' && reader.Offset() == text.size()) {
        return true;
    }
    writer.Release(out);
    return false;
}

// Where an array item is in a JSON text.
struct JsonItem final {
    std::size_t start{};
    std::size_t length{};
};

// Finds the array items of a JSON text that were not in the text before it.
class NewJsonItems final {
public:
    // Items are the objects in each array that is not in another array.
    // oldItems is what an earlier call with oldText left in items.
    [[nodiscard]] bool Read(
        std::string_view text,
        std::string_view oldText,
        const std::vector<JsonItem>& oldItems) {
        oldText_ = oldText;
        oldItems_ = &oldItems;
        JsonTextReader reader{text};
        return ReadValue(reader);
    }

    std::vector<JsonItem> items;

    struct NewItem final {
        // Member names down to the array.
        std::vector<std::string_view> path;
        std::uint32_t index{};
    };
    std::vector<NewItem> newItems;

private:
    [[nodiscard]] std::string_view OldText(std::size_t index) const noexcept {
        return oldText_.substr((*oldItems_)[index].start, (*oldItems_)[index].length);
    }

    // Skips the item when it is near its old place.
    [[nodiscard]] bool SkipOldItem(JsonTextReader& reader) noexcept {
        constexpr std::size_t kItemsTried = 8;
        const std::size_t end = (std::min)(expected_ + kItemsTried, oldItems_->size());
        for (std::size_t index = expected_; index < end; ++index) {
            if (reader.Skip(OldText(index))) {
                expected_ = index + 1;
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool IsOldItem(std::string_view item) {
        // Going through all of them is faster while only a few changed.
        constexpr std::size_t kSearches = 16;
        if (searches_ < kSearches) {
            ++searches_;
            for (std::size_t index = 0; index < oldItems_->size(); ++index) {
                if (OldText(index) == item) {
                    return true;
                }
            }
            return false;
        }
        if (oldTexts_.empty()) {
            for (std::size_t index = 0; index < oldItems_->size(); ++index) {
                oldTexts_.insert(OldText(index));
            }
        }
        return oldTexts_.contains(item);
    }

    [[nodiscard]] bool ReadValue(JsonTextReader& reader) {
        if (reader.Skip('[')) {
            for (std::uint32_t index = 0; !reader.Skip(']'); ++index) {
                if (index != 0 && !reader.Skip(',')) {
                    return false;
                }
                const bool isObject = reader.Peek() == '{';
                const std::size_t start = reader.Offset();
                if (isObject && SkipOldItem(reader)) {
                    items.push_back({start, reader.Offset() - start});
                    continue;
                }
                if (!reader.SkipValue()) {
                    return false;
                }
                if (isObject) {
                    items.push_back({start, reader.Offset() - start});
                    if (!IsOldItem(reader.TextFrom(start))) {
                        newItems.push_back({path_, index});
                        // Changed in place, most likely.
                        ++expected_;
                    }
                }
            }
            return true;
        }
        if (path_.size() == JsonOutline::kMaximumDepth || !reader.Skip('{')) {
            return reader.SkipValue();
        }
        for (bool isFirst = true; !reader.Skip('}'); isFirst = false) {
            std::string_view name;
            if ((!isFirst && !reader.Skip(',')) || !reader.ReadName(name)) {
                return false;
            }
            path_.push_back(name);
            if (!ReadValue(reader)) {
                return false;
            }
            path_.pop_back();
        }
        return true;
    }

    std::string_view oldText_;
    const std::vector<JsonItem>* oldItems_{};
    std::size_t expected_{};
    std::size_t searches_{};
    std::unordered_set<std::string_view> oldTexts_;
    std::vector<std::string_view> path_;
};

// Fills the array out with those items of object, which was built from the same text.
template <class Writer>
[[nodiscard]] bool WriteNewItems(
    Writer& writer,
    const std::vector<NewJsonItems::NewItem>& newItems,
    typename Writer::Value& object,
    typename Writer::Value& out) {
    if (!writer.Array(out)) {
        return false;
    }
    std::uint32_t count = 0;
    for (const auto& item : newItems) {
        typename Writer::Value container{};
        typename Writer::Value child{};
        bool isWritten = true;
        for (std::size_t depth = 0; depth <= item.path.size() && isWritten; ++depth) {
            const std::string name = depth < item.path.size()
                ? std::string{item.path[depth]} : std::to_string(item.index);
            isWritten = writer.GetMember(depth == 0 ? object : container, name.c_str(), child);
            writer.Release(container);
            writer.Move(container, child);
        }
        isWritten = isWritten && writer.SetElement(out, count++, container);
        writer.Release(container);
        if (!isWritten) {
            writer.Release(out);
            return false;
        }
    }
    return true;
}

}  // namespace sf
