#pragma once

#include <d3d11.h>
#include <dxgiformat.h>

#include <cstdint>

struct ID3D11Device1;
struct ID3DDeviceContextState;

namespace sf::modules {

// Draws the panel picture onto the back buffer with a see-through border. The
// picture marks border pixels with alpha 0 (see PanelPainter::Pack); they are
// drawn at kBorderOpacity and every other pixel is drawn opaque.
//
// The draw runs in its own device context state, switched in with
// ID3D11DeviceContext1::SwapDeviceContextState, so none of the game's bindings
// have to be saved and restored one by one.
class PanelBlend final {
public:
    PanelBlend() = default;
    ~PanelBlend();
    PanelBlend(const PanelBlend&) = delete;
    PanelBlend& operator=(const PanelBlend&) = delete;

    // Draws the picture's texels starting at pictureX, pictureY into the
    // rectangle left, top, right, bottom of the back buffer. False when the
    // shaders or the D3D11.1 interfaces are not available; the caller then
    // copies the picture without blending.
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

private:
    [[nodiscard]] bool make(ID3D11Device* device) noexcept;
    void release() noexcept;

    ID3D11Device* device_{};
    ID3DDeviceContextState* contextState_{};
    ID3D11VertexShader* vertexShader_{};
    ID3D11PixelShader* pixelShader_{};
    ID3D11BlendState* blend_{};
    ID3D11RasterizerState* rasterizer_{};
    ID3D11Buffer* look_{};
    bool unavailable_{};
};

}  // namespace sf::modules
