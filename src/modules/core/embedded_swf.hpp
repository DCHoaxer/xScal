#pragma once

#include "xscal/movie.hpp"

#include <span>

namespace sf::modules {

// Starts loading a SWF built into the DLL as a child of root1, in the movie's
// own application domain. On success loaderRef holds the retained Loader; its
// "content" becomes the SWF's document object once Flash has finished loading.
// Returns false and leaves loaderRef empty when any step fails, so the caller
// can try again on a later frame.
[[nodiscard]] bool StartEmbeddedSwfLoad(
    xscal::Movie& movie,
    std::span<const unsigned char> swf,
    xscal::Ref& loaderRef);

// Writes data at the position of a flash.utils.ByteArray. data.size() has to be
// a multiple of 4 in every call but the last one.
[[nodiscard]] bool AppendBytes(const xscal::Value& bytes, std::span<const unsigned char> data);

}  // namespace sf::modules
