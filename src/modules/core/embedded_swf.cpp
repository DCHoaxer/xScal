#include "modules/core/embedded_swf.hpp"

#include <cstddef>
#include <cstdint>
#include <utility>

namespace sf::modules {
namespace {

bool WriteSwfBytesAsInts(const xscal::Value& bytes, std::span<const unsigned char> swf) {
    if (!AppendBytes(bytes, swf)) {
        return false;
    }
    const std::size_t size = swf.size();
    std::uint32_t length = 0;
    std::uint32_t firstByte = 0;
    if (!bytes.set("position", 0) ||
        !bytes.call("readUnsignedByte").read(firstByte) ||
        firstByte != swf[0] ||
        !bytes.get("length").read(length) || length != size) {
        return false;
    }
    return bytes.set("position", static_cast<std::uint32_t>(size));
}

// Every call into the movie costs a frame-time slice, and a SWF is thousands of bytes. Four bytes
// go in per writeInt call with big-endian order, which is the AS3 default. If the movie's ByteArray
// rejects a call or the first byte does not read back as written, the array is emptied and filled
// with one writeByte call per byte.
bool WriteSwfBytes(const xscal::Value& bytes, std::span<const unsigned char> swf) {
    if (WriteSwfBytesAsInts(bytes, swf)) {
        return true;
    }
    if (!bytes.set("length", 0) || !bytes.set("position", 0)) {
        return false;
    }
    for (const unsigned char byte : swf) {
        if (!bytes.call("writeByte", static_cast<int>(byte)).valid()) {
            return false;
        }
    }
    return true;
}

}  // namespace

bool AppendBytes(const xscal::Value& bytes, std::span<const unsigned char> data) {
    if (!bytes.set("endian", static_cast<const char*>("bigEndian"))) {
        return false;
    }
    const std::size_t size = data.size();
    std::size_t offset = 0;
    for (; offset + 4 <= size; offset += 4) {
        const std::uint32_t word = (static_cast<std::uint32_t>(data[offset]) << 24) |
            (static_cast<std::uint32_t>(data[offset + 1]) << 16) |
            (static_cast<std::uint32_t>(data[offset + 2]) << 8) |
            static_cast<std::uint32_t>(data[offset + 3]);
        if (!bytes.call("writeInt", static_cast<std::int32_t>(word)).valid()) {
            return false;
        }
    }
    for (; offset < size; ++offset) {
        if (!bytes.call("writeByte", static_cast<int>(data[offset])).valid()) {
            return false;
        }
    }
    return true;
}

bool StartEmbeddedSwfLoad(
    xscal::Movie& movie,
    std::span<const unsigned char> swf,
    xscal::Ref& loaderRef) {
    loaderRef = {};
    if (swf.empty()) {
        return false;
    }
    xscal::Value root = movie.get("root1");
    xscal::Value loader = movie.create("flash.display.Loader");
    xscal::Value bytes = movie.create("flash.utils.ByteArray");
    xscal::Value context = movie.create("flash.system.LoaderContext");
    xscal::Value domain = movie.get("root1.loaderInfo.applicationDomain");
    if (!root.isObject() || !loader.isObject() || !bytes.isObject() ||
        !context.isObject() || !domain.isObject()) {
        return false;
    }
    if (!WriteSwfBytes(bytes, swf)) {
        return false;
    }
    // Flash refuses loadBytes of a SWF with code unless allowCodeImport is set; Scaleform may not
    // have the property, so a failed set does not stop the load.
    (void)context.set("allowCodeImport", true);
    // SWFs that use the game's classes need the game's domain.
    if (!context.set("applicationDomain", domain)) {
        return false;
    }
    // loadBytes runs last: a loader that started loading is never left behind when a later step
    // fails, because the caller would then create another one on the next attempt.
    xscal::Ref ref = movie.retain(std::move(loader));
    if (!ref) {
        return false;
    }
    xscal::Value retained = movie.load(ref);
    if (!root.call("addChild", retained).valid()) {
        movie.drop(ref);
        return false;
    }
    if (!retained.call("loadBytes", bytes, context).valid()) {
        (void)root.call("removeChild", retained);
        movie.drop(ref);
        return false;
    }
    loaderRef = ref;
    return true;
}

}  // namespace sf::modules
