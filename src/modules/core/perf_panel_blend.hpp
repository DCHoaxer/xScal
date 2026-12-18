#pragma once

#include <d3d11.h>
#include <dxgiformat.h>

#include <cstdint>

namespace sf::modules {

// Draws the panel picture onto the back buffer with a see-through border. The
// picture marks border pixels with alpha 0 (see PanelPainter::Pack); they are
// drawn at kBorderOpacity and every other pixel is drawn opaque.
//
// The draw is recorded on the panel's own deferred context and run on the
// game's immediate context with ExecuteCommandList, which puts the game's
// bindings back afterward. The game crashed on the panel's first draw on
// native D3D11 with FrameGen, which replaces the immediate context's vtable,
// while the draw swapped that context's state with SwapDeviceContextState and
// cleared it with ClearState. The deferred context does neither.
class PanelBlend final {
public:
    PanelBlend() = default;
    ~PanelBlend();
    PanelBlend(const PanelBlend&) = delete;
    PanelBlend& operator=(const PanelBlend&) = delete;

    // Draws the picture's texels starting at pictureX, pictureY into the
    // rectangle left, top, right, bottom of the back buffer. False when the
    // shaders or a deferred context are not available; the caller then copies
    // the picture without blending.
    [[nodiscard]] bool Draw(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        ID3D11Texture2D* backBuffer,
        ID3D11Texture2D* picture,
        DXGI_FORMAT format,
        std::uint32_t left,
        std::uint32_t top,
        std::uint32_t right,
        std::uint32_t bottom,
        std::uint32_t pictureX,
        std::uint32_t pictureY) noexcept;

    // For pictures with real per-pixel alpha (text coverage), like the dev
    // watermark. The picture is always R8G8B8A8_UNORM and its alpha gets
    // multiplied by opacity. No opaque fallback here: false means nothing
    // was drawn.
    [[nodiscard]] bool DrawWithAlpha(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        ID3D11Texture2D* backBuffer,
        DXGI_FORMAT backBufferFormat,
        ID3D11Texture2D* picture,
        std::uint32_t left,
        std::uint32_t top,
        std::uint32_t right,
        std::uint32_t bottom,
        float opacity) noexcept;

private:
    // alphaScale 0 is the panel look (border or opaque), anything above 0
    // uses the picture's own alpha times alphaScale.
    [[nodiscard]] bool draw(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        ID3D11Texture2D* backBuffer,
        DXGI_FORMAT backBufferFormat,
        ID3D11Texture2D* picture,
        DXGI_FORMAT pictureFormat,
        std::uint32_t left,
        std::uint32_t top,
        std::uint32_t right,
        std::uint32_t bottom,
        std::uint32_t pictureX,
        std::uint32_t pictureY,
        float alphaScale) noexcept;
    [[nodiscard]] bool make(ID3D11Device* device) noexcept;
    void release() noexcept;

    ID3D11Device* device_{};
    ID3D11DeviceContext* deferred_{};
    ID3D11VertexShader* vertexShader_{};
    ID3D11PixelShader* pixelShader_{};
    ID3D11BlendState* blend_{};
    ID3D11RasterizerState* rasterizer_{};
    ID3D11Buffer* look_{};
    bool unavailable_{};
};

}  // namespace sf::modules
