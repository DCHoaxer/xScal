#include "datamanager/ui_feed_reader.hpp"

#include "common/json.hpp"
#include "datamanager/game_read_lock.hpp"
#include "datamanager/ui_feed_map.hpp"
#include "platform/native_access.hpp"

#include <Windows.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>

namespace sf::datamanager {
namespace {

// TUIDataToFlash<T> holds its field container at +0x48, nested values at +0x20.
constexpr std::size_t kProviderContainerOffset = 0x48;
constexpr std::size_t kNestedContainerOffset = 0x20;
constexpr std::size_t kBindingsBeginOffset = 0x8;
constexpr std::size_t kBindingSize = 0x28;
constexpr std::size_t kBindingValueOffset = 0x20;

constexpr std::size_t kValueOffset = 0x18;
constexpr std::size_t kValueSize = 0x20;
constexpr std::size_t kArrayBeginOffset = 0x28;
constexpr std::size_t kArrayEndOffset = 0x30;
constexpr std::size_t kMinimumNestedSize = 0x48;

// UiFlashStructure<T>: lock, T, the bindings vector, then a LocalDataShuttle,
// which is what gets registered and points back to the structure.
constexpr std::size_t kFlashLockOffset = 0x8;
constexpr std::size_t kFlashDataOffset = 0x10;
constexpr std::size_t kShuttleSize = 0x60;
constexpr std::size_t kFlashArrayBeginOffset = 0x10;
constexpr std::size_t kFlashArrayEndOffset = 0x18;
constexpr std::size_t kFlashBooleanSize = 0x10;
constexpr std::size_t kFlashNumberSize = 0x18;
constexpr std::size_t kFlashTextSize = 0x50;
constexpr std::size_t kMaximumStructureSize = 0x10000;

// BSStringPool entry.
constexpr std::size_t kTextFlagsOffset = 0x8;
constexpr std::size_t kTextTargetOffset = 0x10;
constexpr std::size_t kTextCharactersOffset = 0x18;
constexpr std::uint32_t kTextIsLink = 1u << 14;

constexpr std::size_t kMaximumBindings = 256;
constexpr std::size_t kMaximumElements = 4096;
constexpr std::size_t kMaximumTextLength = 1024;
constexpr std::size_t kMaximumDepth = 6;
constexpr std::size_t kInitialSnapshotBytes = 4 * 1024;
constexpr std::size_t kMaximumSnapshotBytes = 4 * 1024 * 1024;
constexpr std::uint64_t kFreshMilliseconds = 50;
// Texts of unchanged elements are compared by address. A freed address can come
// back with another text, so now and then everything is read.
constexpr std::uint64_t kFullReadMilliseconds = 5000;
// How many elements of the previous read are tried. Covers a few new or removed ones.
constexpr std::size_t kElementsTried = 8;

enum class FeedValueKind : std::uint8_t {
    Missing,
    Boolean,
    Int32,
    UInt32,
    UInt64,
    Float,
    Double,
    // A string pool entry or a std::string.
    PoolText,
    StdText,
    Object,
    ObjectArray,
    ValueArray,
    // The same in the game's newer feed classes.
    FlashObject,
    FlashObjectArray,
    FlashValueArray,
};

struct ClassField final {
    char name[47];
    std::uint8_t nameLength;
    // Of the data for plain values, else of the value object.
    std::uint32_t offset;
    FeedValueKind kind;

    [[nodiscard]] std::string_view Name() const { return {name, nameLength}; }
};

struct ClassLayout final {
    std::uintptr_t vtable;
    // Only known for the newer classes.
    std::size_t size;
    std::size_t firstField;
    std::size_t fieldCount;
};

// Where each game class keeps its fields. Filled from the first object we see,
// shared by all calls. Fixed size, because it is filled inside __try.
struct ClassLayouts final {
    std::size_t classCount;
    std::size_t fieldCount;
    ClassLayout classes[128];
    ClassField fields[2048];
};

std::uintptr_t g_managerGlobal{};
std::uintptr_t g_tryAcquireReadLock{};
std::uintptr_t g_releaseReadLock{};
std::unique_ptr<ClassLayouts> g_layouts;
std::mutex g_readMutex;

enum class Op : std::uint8_t {
    BeginObject,
    EndObject,
    BeginArray,
    EndArray,
    Key,
    Null,
    Boolean,
    Int32,
    UInt32,
    UInt64,
    Float,
    Double,
    Text,
};

// Raw values of array elements, to copy the snapshot bytes of unchanged ones from
// the previous read instead of following every text.
struct ElementValues final {
    std::span<std::uint64_t> values;
    std::size_t valueCount;
    std::span<FeedElementValues> elements;
    // Also counts the elements there was no room for.
    std::size_t elementCount;

    const std::uint8_t* previousSnapshot;
    const std::uint64_t* previousValues;
    std::span<const FeedElementValues> previousElements;
    std::size_t nextPrevious;

    // False when there is no room left.
    [[nodiscard]] bool Add(std::uint64_t value) {
        if (valueCount == values.size()) {
            return false;
        }
        values[valueCount++] = value;
        return true;
    }
};

// Writes into a buffer it doesn't own, so a fault while reading leaks nothing.
struct SnapshotWriter final {
    std::uint8_t* data;
    std::size_t capacity;
    std::size_t size;
    bool isFull;
    // A game thread is writing one of the objects.
    bool isBusy;
    std::size_t heldLockCount;
    std::uintptr_t heldLocks[kMaximumDepth * 2];
    ElementValues elementValues;

    [[nodiscard]] bool IsStopped() const { return isFull || isBusy; }

    void Append(const void* source, std::size_t length) {
        if (IsStopped()) {
            return;
        }
        if (length > capacity - size) {
            isFull = true;
            return;
        }
        std::memcpy(data + size, source, length);
        size += length;
    }
    void Add(Op op) { Append(&op, sizeof(op)); }
    template <class T>
    void Add(Op op, const T& value) {
        Add(op);
        Append(&value, sizeof(value));
    }
};

// The functions down to CopyFeeds touch game memory without checks. They only
// run inside CopyFeeds' __try and are not noexcept, so a fault gets there.

// The map is sorted by provider address. Feeds come and go with their menu, so
// a remembered provider is looked up again before use.
[[nodiscard]] bool IsRegistered(std::uintptr_t head, std::uintptr_t provider, std::string_view feed) {
    auto node = Load<std::uintptr_t>(head + kNodeParentOffset);
    for (std::size_t steps = 0; steps < 64 && !IsNil(node); ++steps) {
        const auto key = Load<std::uintptr_t>(node + kNodeProviderOffset);
        if (key == provider) {
            return LoadStdString(node + kNodeNameOffset) == feed;
        }
        node = Load<std::uintptr_t>(node + (key < provider ? kNodeRightOffset : kNodeLeftOffset));
    }
    return false;
}

void FindProviders(
    std::uintptr_t manager,
    std::span<const FeedSection> sections,
    std::uintptr_t* providers) {
    const auto head = Load<std::uintptr_t>(manager + kManagerFeedMapOffset);
    std::size_t missing = 0;
    for (std::size_t index = 0; index < sections.size(); ++index) {
        if (providers[index] == 0 || !IsRegistered(head, providers[index], sections[index].feed)) {
            providers[index] = 0;
            ++missing;
        }
    }
    auto node = Load<std::uintptr_t>(head);
    for (std::size_t steps = 0; missing != 0 && steps < kMaximumMapSteps && !IsNil(node); ++steps) {
        const auto name = LoadStdString(node + kNodeNameOffset);
        for (std::size_t index = 0; index < sections.size(); ++index) {
            if (providers[index] == 0 && name == sections[index].feed) {
                providers[index] = Load<std::uintptr_t>(node + kNodeProviderOffset);
                --missing;
            }
        }
        node = NextNode(node);
    }
}

struct ValueType final {
    FeedValueKind kind{FeedValueKind::Missing};
    std::uint32_t dataOffset{};
};

[[nodiscard]] ValueType FindValueType(std::uintptr_t value) {
    using enum FeedValueKind;
    const std::string_view name = LoadClassName(Load<std::uintptr_t>(value));
    if (name.starts_with(".?AVUiFlash")) {
        if (name == ".?AVUiFlashBool@@") return {Boolean, 0x9};
        if (name == ".?AVUiFlashInt_32@@") return {Int32, 0xC};
        if (name == ".?AVUiFlashInt_u32@@") return {UInt32, 0xC};
        if (name == ".?AVUiFlashInt_u64@@") return {UInt64, 0x10};
        if (name == ".?AVUiFlashFloat@@") return {Float, 0xC};
        if (name == ".?AVUiFlashDouble@@") return {Double, 0x10};
        if (name == ".?AVUiFlashString@@") return {StdText, 0x10};
        if (name.starts_with(".?AVUiFlashFixedString")) return {PoolText, 0x10};
        return {};
    }
    if (name.starts_with(".?AV?$UiFlashStructure@")) return {FlashObject, 0};
    if (name.starts_with(".?AV?$UiFlashArrayStructure@")) return {FlashObjectArray, 0};
    if (name.starts_with(".?AV?$UiFlashArrayType@")) return {FlashValueArray, 0};
    if (name == ".?AV?$TUIValue@_N@@") return {Boolean, kValueOffset};
    if (name == ".?AV?$TUIValue@H@@") return {Int32, kValueOffset};
    if (name == ".?AV?$TUIValue@I@@") return {UInt32, kValueOffset};
    if (name == ".?AV?$TUIValue@_K@@") return {UInt64, kValueOffset};
    if (name == ".?AV?$TUIValue@M@@") return {Float, kValueOffset};
    if (name == ".?AVStringUIValue@@" || name.starts_with(".?AV?$TUIValue@VBSFixedString"))
        return {PoolText, kValueOffset};
    if (name.starts_with(".?AV?$ArrayNestedUIValue@")) return {ObjectArray, 0};
    if (name.starts_with(".?AV?$ArrayUIValue@")) return {ValueArray, 0};
    if (name.starts_with(".?AV?$NestedUIValue@")) return {Object, 0};
    return {};
}

// The offset of the shuttle in a structure, found by its pointer back.
[[nodiscard]] std::size_t FindShuttleOffset(std::uintptr_t structure) {
    for (std::size_t offset = kFlashDataOffset; offset < kMaximumStructureSize; offset += sizeof(std::uintptr_t)) {
        if (Load<std::uintptr_t>(structure + offset + kShuttleStructureOffset) == structure) {
            return offset;
        }
    }
    return 0;
}

struct Bindings final {
    std::uintptr_t begin{};
    std::size_t count{};
    std::size_t stride{};
    // Of the structure, for the newer classes.
    std::size_t size{};
};

[[nodiscard]] Bindings FindBindings(std::uintptr_t container, bool isFlash) {
    std::uintptr_t vector = container + kBindingsBeginOffset;
    Bindings result{0, 0, isFlash ? kFlashBindingSize : kBindingSize, 0};
    if (isFlash) {
        const std::size_t shuttle = FindShuttleOffset(container);
        if (shuttle == 0) {
            return result;
        }
        vector = container + shuttle - kFlashBindingsBeforeShuttle;
        result.size = shuttle + kShuttleSize;
    }
    result.begin = Load<std::uintptr_t>(vector);
    result.count = std::min(
        (Load<std::uintptr_t>(vector + sizeof(std::uintptr_t)) - result.begin) / result.stride, kMaximumBindings);
    return result;
}

// Some feeds have the account IDs of other players. Those stay in the game.
[[nodiscard]] bool IsAccountId(std::string_view name) {
    constexpr std::string_view kAccountId = "accountid";
    return !std::ranges::search(name, kAccountId, {}, [](char letter) {
        return letter >= 'A' && letter <= 'Z' ? static_cast<char>(letter + ('a' - 'A')) : letter;
    }).empty();
}

[[nodiscard]] ClassLayout ReadLayout(std::uintptr_t container, std::uintptr_t vtable, bool isFlash) {
    ClassLayouts& layouts = *g_layouts;
    const Bindings bindings = FindBindings(container, isFlash);
    ClassLayout layout{vtable, bindings.size, layouts.fieldCount, 0};
    for (std::size_t index = 0; index < bindings.count; ++index) {
        const auto address = bindings.begin + index * bindings.stride;
        const auto name = LoadStdString(address);
        const auto value = Load<std::uintptr_t>(address + kBindingValueOffset);
        // The values are members of the container.
        if (name.empty() || name.size() > sizeof(ClassField::name) || IsAccountId(name) ||
            value <= container || value - container >= 0x100000 ||
            layout.firstField + layout.fieldCount == std::size(layouts.fields)) {
            continue;
        }
        const ValueType type = FindValueType(value);
        // LobbyMenuList has account IDs as "playerID". The game's other IDs are 32-bit.
        const bool isAccountId = type.kind == FeedValueKind::UInt64 &&
            (name.ends_with("ID") || name.ends_with("Id"));
        if (type.kind == FeedValueKind::Missing || isAccountId) {
            continue;
        }
        ClassField& field = layouts.fields[layout.firstField + layout.fieldCount++];
        std::memcpy(field.name, name.data(), name.size());
        field.nameLength = static_cast<std::uint8_t>(name.size());
        field.offset = static_cast<std::uint32_t>(value - container) + type.dataOffset;
        field.kind = type.kind;
    }
    // An object the game is still building has no fields yet.
    if (bindings.count != 0 && layouts.classCount < std::size(layouts.classes)) {
        layouts.fieldCount += layout.fieldCount;
        layouts.classes[layouts.classCount++] = layout;
    }
    return layout;
}

[[nodiscard]] ClassLayout FindLayout(std::uintptr_t container, bool isFlash) {
    const auto vtable = Load<std::uintptr_t>(container);
    for (std::size_t index = 0; index < g_layouts->classCount; ++index) {
        if (g_layouts->classes[index].vtable == vtable) {
            return g_layouts->classes[index];
        }
    }
    return ReadLayout(container, vtable, isFlash);
}

// The newer classes have a lock of their own. False when a game thread has it.
[[nodiscard]] bool HoldLock(std::uintptr_t lock, SnapshotWriter& writer) {
    if (Load<DWORD>(lock) == ::GetCurrentThreadId()) {
        writer.heldLocks[writer.heldLockCount++] = 0;
        return true;
    }
    bool acquired = false;
    if (!TryAcquireGameReadLock(g_tryAcquireReadLock, lock, acquired) || !acquired) {
        writer.isBusy = true;
        return false;
    }
    writer.heldLocks[writer.heldLockCount++] = lock;
    return true;
}

void ReleaseLastLock(SnapshotWriter& writer) {
    if (const std::uintptr_t lock = writer.heldLocks[--writer.heldLockCount]; lock != 0) {
        const GameReadLockGuard release{g_releaseReadLock, lock};
    }
}

void AddText(const char* text, std::size_t length, SnapshotWriter& writer) {
    // Don't cut a UTF-8 character in half.
    if (length > kMaximumTextLength) {
        length = kMaximumTextLength;
        while (length != 0 && (static_cast<std::uint8_t>(text[length]) & 0xC0) == 0x80) {
            --length;
        }
    }
    writer.Add(Op::Text, static_cast<std::uint16_t>(length));
    writer.Append(text, length);
}

[[nodiscard]] const char* FindPoolText(std::uintptr_t address) {
    auto entry = Load<std::uintptr_t>(address);
    for (int links = 0; entry != 0 && links < 8 &&
            (Load<std::uint32_t>(entry + kTextFlagsOffset) & kTextIsLink) != 0; ++links) {
        entry = Load<std::uintptr_t>(entry + kTextTargetOffset);
    }
    return entry != 0 ? reinterpret_cast<const char*>(entry + kTextCharactersOffset) : "";
}

void CopyPoolText(std::uintptr_t address, SnapshotWriter& writer) {
    const char* const text = FindPoolText(address);
    AddText(text, ::strnlen(text, kMaximumTextLength + 1), writer);
}

[[nodiscard]] bool IsKept(std::uintptr_t element, const ClassLayout& layout, const FeedFilter& filter) {
    const ClassField* const fields = g_layouts->fields + layout.firstField;
    for (std::size_t index = 0; index < layout.fieldCount; ++index) {
        if (fields[index].kind == FeedValueKind::PoolText && fields[index].Name() == filter.field) {
            const char* const text = FindPoolText(element + fields[index].offset);
            const std::string_view value{text, ::strnlen(text, 128)};
            return (std::ranges::find(filter.texts, value) != filter.texts.end()) == filter.keepsTexts;
        }
    }
    return true;
}

void CopyObject(
    std::uintptr_t container,
    bool isFlash,
    const FeedFilter* filter,
    std::size_t depth,
    SnapshotWriter& writer);

// False when the object has something that can change behind an unchanged value.
[[nodiscard]] bool LoadValues(
    std::uintptr_t container,
    bool isFlash,
    std::size_t depth,
    ElementValues& values) {
    const ClassLayout layout = FindLayout(container, isFlash);
    if (layout.fieldCount == 0 || depth > kMaximumDepth || !values.Add(layout.vtable)) {
        return false;
    }
    const ClassField* const fields = g_layouts->fields + layout.firstField;
    for (std::size_t index = 0; index < layout.fieldCount; ++index) {
        const std::uintptr_t value = container + fields[index].offset;
        std::uint64_t raw{};
        switch (fields[index].kind) {
            case FeedValueKind::Boolean:
                raw = Load<std::uint8_t>(value);
                break;
            case FeedValueKind::Int32:
            case FeedValueKind::UInt32:
            case FeedValueKind::Float:
                raw = Load<std::uint32_t>(value);
                break;
            case FeedValueKind::UInt64:
            case FeedValueKind::Double:
            case FeedValueKind::PoolText:
                raw = Load<std::uint64_t>(value);
                break;
            case FeedValueKind::Object:
                if (!LoadValues(value + kNestedContainerOffset, false, depth + 1, values)) {
                    return false;
                }
                continue;
            case FeedValueKind::FlashObject:
                if (!LoadValues(value, true, depth + 1, values)) {
                    return false;
                }
                continue;
            default:
                return false;
        }
        if (!values.Add(raw)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool CopyUnchangedElement(const FeedElementValues& element, SnapshotWriter& writer) {
    ElementValues& values = writer.elementValues;
    const std::size_t count = element.valuesEnd - element.valuesBegin;
    const std::size_t end = std::min(values.nextPrevious + kElementsTried, values.previousElements.size());
    for (std::size_t index = values.nextPrevious; index < end; ++index) {
        const FeedElementValues& old = values.previousElements[index];
        if (old.valuesEnd - old.valuesBegin == count &&
            std::memcmp(values.previousValues + old.valuesBegin, values.values.data() + element.valuesBegin,
                count * sizeof(std::uint64_t)) == 0) {
            writer.Append(values.previousSnapshot + old.bytesBegin, old.bytesEnd - old.bytesBegin);
            values.nextPrevious = index + 1;
            return true;
        }
    }
    return false;
}

void CopyElement(std::uintptr_t container, bool isFlash, std::size_t depth, SnapshotWriter& writer) {
    ElementValues& values = writer.elementValues;
    FeedElementValues element{values.valueCount, 0, writer.size, 0};
    // depth is 1 for the elements of an array right below a section.
    if (depth != 1 || !LoadValues(container, isFlash, depth, values)) {
        values.valueCount = element.valuesBegin;
        CopyObject(container, isFlash, nullptr, depth, writer);
        return;
    }
    element.valuesEnd = values.valueCount;
    if (!CopyUnchangedElement(element, writer)) {
        CopyObject(container, isFlash, nullptr, depth, writer);
    }
    element.bytesEnd = writer.size;
    if (values.elementCount < values.elements.size()) {
        values.elements[values.elementCount] = element;
    }
    ++values.elementCount;
}

// value is the data itself for plain kinds. The filter is for the elements of
// this array.
void CopyValue(
    std::uintptr_t value,
    FeedValueKind kind,
    const FeedFilter* filter,
    std::size_t depth,
    SnapshotWriter& writer) {
    switch (kind) {
        case FeedValueKind::Boolean:
            writer.Add(Op::Boolean, Load<std::uint8_t>(value));
            return;
        case FeedValueKind::Int32:
            writer.Add(Op::Int32, Load<std::int32_t>(value));
            return;
        case FeedValueKind::UInt32:
            writer.Add(Op::UInt32, Load<std::uint32_t>(value));
            return;
        case FeedValueKind::UInt64:
            writer.Add(Op::UInt64, Load<std::uint64_t>(value));
            return;
        case FeedValueKind::Float:
            writer.Add(Op::Float, Load<float>(value));
            return;
        case FeedValueKind::Double:
            writer.Add(Op::Double, Load<double>(value));
            return;
        case FeedValueKind::PoolText:
            CopyPoolText(value, writer);
            return;
        case FeedValueKind::StdText: {
            const std::string_view text = LoadStdString(value, 0x10000);
            AddText(text.data(), text.size(), writer);
            return;
        }
        case FeedValueKind::Object:
        case FeedValueKind::FlashObject:
            if (depth < kMaximumDepth) {
                const bool isFlash = kind == FeedValueKind::FlashObject;
                CopyObject(isFlash ? value : value + kNestedContainerOffset, isFlash, nullptr, depth + 1, writer);
                return;
            }
            break;
        case FeedValueKind::FlashObjectArray: {
            if (depth >= kMaximumDepth || !HoldLock(value + kFlashLockOffset, writer)) {
                break;
            }
            auto element = Load<std::uintptr_t>(value + kFlashArrayBeginOffset);
            const auto end = Load<std::uintptr_t>(value + kFlashArrayEndOffset);
            writer.Add(Op::BeginArray);
            for (std::size_t index = 0; element != 0 && element < end && index < kMaximumElements &&
                    !writer.IsStopped(); ++index) {
                const ClassLayout layout = FindLayout(element, true);
                if (layout.size == 0) {
                    break;
                }
                if (filter == nullptr || IsKept(element, layout, *filter)) {
                    // CopyObject(element, true, nullptr, depth + 1, writer);
                    CopyElement(element, true, depth + 1, writer);
                }
                element += layout.size;
            }
            writer.Add(Op::EndArray);
            ReleaseLastLock(writer);
            return;
        }
        case FeedValueKind::FlashValueArray: {
            const auto begin = Load<std::uintptr_t>(value + kFlashArrayBeginOffset);
            const auto end = Load<std::uintptr_t>(value + kFlashArrayEndOffset);
            writer.Add(Op::BeginArray);
            if (begin != 0 && end > begin) {
                const ValueType type = FindValueType(begin);
                const std::size_t size = type.kind == FeedValueKind::Boolean ? kFlashBooleanSize
                    : type.kind == FeedValueKind::StdText ? kFlashTextSize : kFlashNumberSize;
                const std::size_t count = std::min((end - begin) / size, kMaximumElements);
                for (std::size_t index = 0; index < count && !writer.IsStopped(); ++index) {
                    CopyValue(begin + index * size + type.dataOffset, type.kind, nullptr, depth, writer);
                }
            }
            writer.Add(Op::EndArray);
            return;
        }
        case FeedValueKind::ObjectArray:
        case FeedValueKind::ValueArray: {
            const auto begin = Load<std::uintptr_t>(value + kArrayBeginOffset);
            const auto end = Load<std::uintptr_t>(value + kArrayEndOffset);
            writer.Add(Op::BeginArray);
            const bool isObjects = kind == FeedValueKind::ObjectArray;
            if (begin != 0 && end > begin && (!isObjects || depth < kMaximumDepth)) {
                std::size_t stride = kValueSize;
                ValueType elementType{FeedValueKind::Object, 0};
                if (isObjects) {
                    // The next element starts where both vtables of the first one repeat.
                    const auto first = Load<std::uintptr_t>(begin);
                    const auto second = Load<std::uintptr_t>(begin + kNestedContainerOffset);
                    stride = kMinimumNestedSize;
                    while (begin + stride + kNestedContainerOffset < end &&
                        (Load<std::uintptr_t>(begin + stride) != first ||
                            Load<std::uintptr_t>(begin + stride + kNestedContainerOffset) != second)) {
                        stride += sizeof(std::uintptr_t);
                    }
                    if (begin + stride + kNestedContainerOffset >= end) {
                        stride = end - begin;
                    }
                } else {
                    elementType = FindValueType(begin);
                }
                const std::size_t count = std::min((end - begin) / stride, kMaximumElements);
                for (std::size_t index = 0; index < count && !writer.IsStopped(); ++index) {
                    // CopyValue(
                    //     begin + index * stride + elementType.dataOffset, elementType.kind, nullptr, depth, writer);
                    if (isObjects) {
                        CopyElement(begin + index * stride + kNestedContainerOffset, false, depth + 1, writer);
                    } else {
                        CopyValue(
                            begin + index * stride + elementType.dataOffset, elementType.kind, nullptr, depth, writer);
                    }
                }
            }
            writer.Add(Op::EndArray);
            return;
        }
        default:
            break;
    }
    writer.Add(Op::Null);
}

void CopyObject(
    std::uintptr_t container,
    bool isFlash,
    const FeedFilter* filter,
    std::size_t depth,
    SnapshotWriter& writer) {
    const ClassLayout layout = FindLayout(container, isFlash);
    writer.Add(Op::BeginObject);
    for (std::size_t index = 0; index < layout.fieldCount && !writer.IsStopped(); ++index) {
        const ClassField* const field = g_layouts->fields + layout.firstField + index;
        writer.Add(Op::Key, field);
        CopyValue(container + field->offset, field->kind,
            filter != nullptr && filter->array == field->Name() ? filter : nullptr, depth, writer);
    }
    writer.Add(Op::EndObject);
}

// The structure behind a registered shuttle, 0 for the older classes.
[[nodiscard]] std::uintptr_t FindFlashStructure(std::uintptr_t provider) {
    return IsShuttle(provider)
        ? Load<std::uintptr_t>(provider + kShuttleStructureOffset)
        : 0;
}

[[gnu::noinline]] void CopySections(
    std::uintptr_t manager,
    std::span<const FeedSection> sections,
    std::uintptr_t* providers,
    SnapshotWriter& writer) {
    FindProviders(manager, sections, providers);
    for (std::size_t index = 0; index < sections.size(); ++index) {
        if (providers[index] == 0) {
            writer.Add(Op::Null);
        } else if (const auto structure = FindFlashStructure(providers[index]); structure == 0) {
            CopyObject(providers[index] + kProviderContainerOffset, false, sections[index].filter, 0, writer);
        } else if (HoldLock(structure + kFlashLockOffset, writer)) {
            CopyObject(structure, true, sections[index].filter, 0, writer);
            ReleaseLastLock(writer);
        }
    }
}

[[nodiscard]] bool CopyFeeds(
    std::uintptr_t manager,
    std::span<const FeedSection> sections,
    std::uintptr_t* providers,
    SnapshotWriter& writer) noexcept {
    __try {
        CopySections(manager, sections, providers, writer);
        return true;
    } __except (platform::MemoryAccessExceptionFilter(GetExceptionCode())) {
        while (writer.heldLockCount != 0) {
            ReleaseLastLock(writer);
        }
        return false;
    }
}

// Runs copy while the game can't write the feeds. The game sends change events
// to ActionScript with the lock held, so our own thread may already have it.
template <class Copy>
[[nodiscard]] bool CopyWithReadLock(std::uintptr_t manager, Copy copy) noexcept {
    const std::uintptr_t lock = manager + kManagerLockOffset;
    DWORD writerThread{};
    if (platform::TryCopyBytes(reinterpret_cast<const void*>(lock), &writerThread, sizeof(writerThread)) &&
        writerThread == ::GetCurrentThreadId()) {
        return copy();
    }
    bool acquired = false;
    if (!TryAcquireGameReadLock(g_tryAcquireReadLock, lock, acquired) || !acquired) {
        return false;
    }
    const GameReadLockGuard guard{g_releaseReadLock, lock};
    return copy();
}

class SnapshotReader final {
public:
    explicit SnapshotReader(std::span<const std::uint8_t> bytes) noexcept : bytes_(bytes) {}

    template <class T>
    [[nodiscard]] T Take() noexcept {
        T value{};
        std::memcpy(&value, bytes_.data() + position_, sizeof(value));
        position_ += sizeof(value);
        return value;
    }
    [[nodiscard]] std::string_view TakeText(std::size_t length) noexcept {
        const auto* const text = reinterpret_cast<const char*>(bytes_.data() + position_);
        position_ += length;
        return {text, length};
    }
    [[nodiscard]] bool IsDone() const noexcept { return position_ >= bytes_.size(); }
    [[nodiscard]] std::size_t Position() const noexcept { return position_; }
    // Skips these bytes when they are next. No element starts like a whole other one.
    [[nodiscard]] bool Skip(std::span<const std::uint8_t> expected) noexcept {
        if (expected.size() > bytes_.size() - position_ ||
            std::memcmp(bytes_.data() + position_, expected.data(), expected.size()) != 0) {
            return false;
        }
        position_ += expected.size();
        return true;
    }

private:
    std::span<const std::uint8_t> bytes_;
    std::size_t position_{};
};

void AppendNumber(std::string& json, std::uint64_t value) {
    json.append(std::to_string(value));
}

// The JSON of the previous read, to copy the elements that did not change from.
struct PreviousJson final {
    std::span<const std::uint8_t> snapshot;
    std::string_view json;
    std::span<const FeedElement> elements;
};

void WriteJson(
    std::span<const std::uint8_t> snapshot,
    std::span<const FeedSection> sections,
    const PreviousJson& previous,
    std::vector<FeedElement>& elements,
    std::string& json) {
    SnapshotReader reader{snapshot};
    // Elements of the arrays right below a section are at this depth.
    constexpr std::size_t kElementDepth = 2;
    std::size_t nextPrevious = 0;
    FeedElement element;
    elements.clear();
    std::size_t section = 0;
    std::size_t depth = 0;
    bool needsComma = false;
    json.assign("{");
    while (!reader.IsDone()) {
        if (depth == kElementDepth) {
            element.bytesBegin = reader.Position();
            element.jsonBegin = json.size() + (needsComma ? 1 : 0);
            bool isCopied = false;
            const std::size_t end = std::min(nextPrevious + kElementsTried, previous.elements.size());
            for (std::size_t index = nextPrevious; index < end && !isCopied; ++index) {
                const FeedElement& old = previous.elements[index];
                if (reader.Skip(previous.snapshot.subspan(old.bytesBegin, old.bytesEnd - old.bytesBegin))) {
                    if (needsComma) {
                        json.push_back(',');
                    }
                    json.append(previous.json.substr(old.jsonBegin, old.jsonEnd - old.jsonBegin));
                    needsComma = true;
                    nextPrevious = index + 1;
                    isCopied = true;
                }
            }
            if (isCopied) {
                element.bytesEnd = reader.Position();
                element.jsonEnd = json.size();
                elements.push_back(element);
                continue;
            }
        }
        const Op op = reader.Take<Op>();
        if (op == Op::EndObject || op == Op::EndArray) {
            json.push_back(op == Op::EndObject ? '}' : ']');
            needsComma = true;
            --depth;
            if (op == Op::EndObject && depth == kElementDepth) {
                element.bytesEnd = reader.Position();
                element.jsonEnd = json.size();
                elements.push_back(element);
            }
            continue;
        }
        if (needsComma) {
            json.push_back(',');
        }
        needsComma = true;
        if (depth == 0 && section < sections.size()) {
            json::AppendString(sections[section++].key, json);
            json.push_back(':');
        }
        switch (op) {
            case Op::Key:
                json::AppendString(reader.Take<const ClassField*>()->Name(), json);
                json.push_back(':');
                needsComma = false;
                break;
            case Op::BeginObject:
            case Op::BeginArray:
                json.push_back(op == Op::BeginObject ? '{' : '[');
                needsComma = false;
                ++depth;
                break;
            case Op::Boolean:
                json.append(reader.Take<std::uint8_t>() != 0 ? "true" : "false");
                break;
            case Op::Int32:
                json.append(std::to_string(reader.Take<std::int32_t>()));
                break;
            case Op::UInt32:
                AppendNumber(json, reader.Take<std::uint32_t>());
                break;
            case Op::UInt64:
                AppendNumber(json, reader.Take<std::uint64_t>());
                break;
            case Op::Float:
                if (!json::AppendFloat(reader.Take<float>(), json)) {
                    json.append("null");
                }
                break;
            case Op::Double:
                if (!json::AppendDouble(reader.Take<double>(), json)) {
                    json.append("null");
                }
                break;
            case Op::Text: {
                const std::string_view text = reader.TakeText(reader.Take<std::uint16_t>());
                json::AppendString(json::IsValidUtf8(text) ? text : std::string_view{}, json);
                break;
            }
            default:
                json.append("null");
                break;
        }
    }
    json.push_back('}');
}

}  // namespace

void ConfigureUiFeeds(const config::UiFeedProfile& profile, std::uintptr_t moduleBase) noexcept {
    g_layouts.reset(new (std::nothrow) ClassLayouts{});
    const bool hasAddresses = moduleBase != 0 && profile.managerGlobal != 0 &&
        profile.tryAcquireReadLock != 0 && profile.releaseReadLock != 0 && g_layouts != nullptr;
    g_managerGlobal = hasAddresses ? moduleBase + profile.managerGlobal : 0;
    g_tryAcquireReadLock = hasAddresses ? moduleBase + profile.tryAcquireReadLock : 0;
    g_releaseReadLock = hasAddresses ? moduleBase + profile.releaseReadLock : 0;
}

void UiFeedCall::KeepElementValues(std::size_t elementCount) {
    values_.swap(lastValues_);
    elementValues_.swap(lastElementValues_);
    lastElementCount_ = std::min(elementCount, lastElementValues_.size());
    if (elementValues_.size() < elementCount) {
        elementValues_.resize(elementCount);
    }
}

FeedReadStatus UiFeedCall::Update() {
    const std::uint64_t now = ::GetTickCount64();
    if (hasJson_ && now - readTick_ < kFreshMilliseconds) {
        return FeedReadStatus::Delivered;
    }
    std::uintptr_t manager{};
    if (!platform::TryCopyBytes(reinterpret_cast<const void*>(g_managerGlobal), &manager, sizeof(manager)) ||
        manager == 0) {
        return FeedReadStatus::Pending;
    }
    if (snapshot_.empty()) {
        snapshot_.resize(kInitialSnapshotBytes);
    }
    const bool isFullRead = !hasJson_ || now - fullReadTick_ >= kFullReadMilliseconds;
    const std::size_t previousElementCount = isFullRead ? 0 : lastElementCount_;
    SnapshotWriter writer{};
    for (;;) {
        // The values of an object need less room than its snapshot bytes.
        if (values_.size() < snapshot_.size() / sizeof(std::uint64_t)) {
            values_.resize(snapshot_.size() / sizeof(std::uint64_t));
        }
        writer = {snapshot_.data(), snapshot_.size()};
        writer.elementValues = {
            .values = values_,
            .elements = elementValues_,
            .previousSnapshot = lastSnapshot_.data(),
            .previousValues = lastValues_.data(),
            .previousElements = {lastElementValues_.data(), previousElementCount},
        };
        bool hasFaulted = false;
        const bool copied = CopyWithReadLock(manager, [&]() noexcept {
            hasFaulted = !CopyFeeds(manager, sections_, providers_.data(), writer);
            return !hasFaulted && !writer.isBusy;
        });
        if (hasFaulted) {
            hasJson_ = false;
            providers_ = {};
            return FeedReadStatus::Pending;
        }
        if (!copied) {
            // The game is writing, the last result will do for this call.
            return hasJson_ ? FeedReadStatus::Delivered : FeedReadStatus::Pending;
        }
        if (!writer.isFull) {
            break;
        }
        if (snapshot_.size() >= kMaximumSnapshotBytes) {
            return FeedReadStatus::Pending;
        }
        snapshot_.resize(snapshot_.size() * 2);
    }
    if (std::ranges::all_of(providers_, [](std::uintptr_t provider) { return provider == 0; })) {
        hasJson_ = false;
        return FeedReadStatus::Pending;
    }
    if (!hasJson_ || writer.size != lastSize_ ||
        std::memcmp(snapshot_.data(), lastSnapshot_.data(), writer.size) != 0) {
        const PreviousJson previous = hasJson_
            ? PreviousJson{{lastSnapshot_.data(), lastSize_}, json_, elements_}
            : PreviousJson{};
        hasJson_ = false;
        WriteJson({snapshot_.data(), writer.size}, sections_, previous, lastElements_, lastJson_);
        json_.swap(lastJson_);
        elements_.swap(lastElements_);
        snapshot_.swap(lastSnapshot_);
        lastSize_ = writer.size;
        hasJson_ = true;
        ++revision_;
    }
    KeepElementValues(writer.elementValues.elementCount);
    if (isFullRead) {
        fullReadTick_ = now;
    }
    readTick_ = now;
    return FeedReadStatus::Delivered;
}

FeedReadStatus UiFeedCall::Read(std::string& json) noexcept {
    std::uint64_t revision{};
    return ReadIfChanged(json, revision);
}

FeedReadStatus UiFeedCall::ReadIfChanged(std::string& json, std::uint64_t& revision) noexcept {
    if (g_managerGlobal == 0) {
        return FeedReadStatus::Unavailable;
    }
    try {
        const std::scoped_lock lock{g_readMutex};
        const FeedReadStatus status = Update();
        if (status == FeedReadStatus::Delivered && revision != revision_) {
            json = json_;
            revision = revision_;
        }
        return status;
    } catch (...) {
        return FeedReadStatus::Pending;
    }
}

}  // namespace sf::datamanager
