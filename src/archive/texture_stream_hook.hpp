#pragma once

#include "config/target_profile.hpp"

#include <cstdint>

namespace sf::archive {

// Replaces the inflate slot of the texture streamer's zlib stream and the two
// texture upload slots of BSShaderResourceManager, when all three hold the
// game's functions.
//
// The game unpacks a texture block from 64 KB pieces of packed data. The inflate
// replacement collects the pieces, unpacks the whole block with libdeflate on the
// last one and hands out the result in the sizes the game asks for. Blocks
// that libdeflate rejects are unpacked by the game's zlib.
[[nodiscard]] bool InstallTextureStreamHook(
    const config::TextureStreamProfile& profile,
    std::uintptr_t moduleBase) noexcept;

// The inflate replacement without the install, for tests. BeginTextureUploadForTest
// sets the calling thread's upload; null ends it.
using TextureInflate = bool (*)(void* stream);
void BeginTextureUploadForTest(const void* upload, TextureInflate gameInflate) noexcept;
[[nodiscard]] bool InflateTextureForTest(void* stream) noexcept;

}
