#include "modules/core/dev_watermark.hpp"

#include "modules/core/game_font.hpp"
#include "modules/core/perf_panel_blend.hpp"
#include "platform/diagnostics.hpp"

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <vector>

namespace sf::modules {
namespace {

constexpr char kText[] = "DEVELOPMENT BUILD";
constexpr float kOpacity = 0.35f;
// Both are percent of the screen height, so it looks the same at 1080p and 4K.
constexpr std::uint32_t kTextHeightPercent = 5;
constexpr std::uint32_t kMarginPercent = 2;
constexpr std::uint32_t kSmallestText = 16;

struct Watermark final {
    GameFont font;
    bool fontTried{};
    PanelBlend blend;
    ID3D11Device* device{};
    ID3D11Texture2D* texture{};
    std::uint32_t outputWidth{};
    std::uint32_t outputHeight{};
    std::uint32_t width{};
    std::uint32_t height{};
    bool blendFailed{};

    void releaseTexture() noexcept {
        if (texture != nullptr)
            texture->Release();
        texture = nullptr;
        device = nullptr;
    }
};

// Never freed, same as the panel: the game can still present while the
// process shuts down.
Watermark* watermark{};

void loadFontIfMissing(Watermark& w) noexcept {
    if (w.fontTried)
        return;
    w.fontTried = true;
    const GameFontLibrary library = ReadGameFontLibrary();
    if (!w.font.LoadFromSwf(library.swf, library.boldName.c_str()) &&
        !w.font.LoadFromSwf(library.swf, library.regularName.c_str())) {
        DiagnosticLogFormat("xScal dev watermark: game font not loaded (library %zu bytes)",
            library.swf.size());
    }
}

// Redone only when the screen size or the device changes.
[[nodiscard]] bool makeTextureIfMissing(
    Watermark& w, ID3D11Device* device, std::uint32_t outputWidth, std::uint32_t outputHeight) noexcept {
    if (w.texture != nullptr && w.device == device && w.outputWidth == outputWidth &&
        w.outputHeight == outputHeight)
        return true;
    w.releaseTexture();
    w.outputWidth = outputWidth;
    w.outputHeight = outputHeight;
    loadFontIfMissing(w);
    if (!w.font.IsLoaded())
        return false;

    const std::uint32_t px = (std::max)(kSmallestText, outputHeight * kTextHeightPercent / 100);
    const int textWidth = w.font.TextWidth(kText, px);
    const int lineHeight = w.font.Ascent(px) + w.font.Descent(px);
    if (textWidth <= 0 || lineHeight <= 0)
        return false;
    // A couple of spare pixels so the last letter's anti-aliasing isn't cut off.
    w.width = static_cast<std::uint32_t>(textWidth) + 2;
    w.height = static_cast<std::uint32_t>(lineHeight);

    // White on black, so any color channel ends up being the text coverage,
    // which then goes into alpha.
    const std::size_t pixelCount = static_cast<std::size_t>(w.width) * w.height;
    std::vector<std::uint8_t> bgra(pixelCount * 4, 0);
    w.font.Draw(bgra, w.width, w.height, static_cast<std::size_t>(w.width) * 4, 0, 0, kText, px,
        0xFF, 0xFF, 0xFF);
    std::vector<std::uint8_t> rgba(pixelCount * 4, 0xFF);
    for (std::size_t i = 0; i < pixelCount; ++i)
        rgba[i * 4 + 3] = bgra[i * 4 + 2];

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w.width;
    desc.Height = w.height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA data{rgba.data(), w.width * 4, 0};
    if (FAILED(device->CreateTexture2D(&desc, &data, &w.texture))) {
        w.texture = nullptr;
        return false;
    }
    w.device = device;
    return true;
}

void drawOnto(Watermark& w, ID3D11Texture2D* backBuffer, ID3D11Device* device,
    ID3D11DeviceContext* context) noexcept {
    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1)
        return;
    if (!makeTextureIfMissing(w, device, desc.Width, desc.Height))
        return;
    const std::uint32_t margin = desc.Height * kMarginPercent / 100;
    if (w.width + margin > desc.Width || w.height + margin > desc.Height)
        return;
    const std::uint32_t right = desc.Width - margin;
    const std::uint32_t bottom = desc.Height - margin;
    if (w.blend.DrawWithAlpha(device, context, backBuffer, desc.Format, w.texture,
            right - w.width, bottom - w.height, right, bottom, kOpacity))
        return;
    // Copying it in opaque would just paint a black box over the game, so
    // we'd rather show nothing and say so once in the log.
    if (!w.blendFailed) {
        w.blendFailed = true;
        DiagnosticLogFormat("xScal dev watermark: could not blend onto DXGI format %d; not drawn",
            static_cast<int>(desc.Format));
    }
}

}  // namespace

void DrawDevWatermark(IDXGISwapChain* swapChain) noexcept {
    if (swapChain == nullptr)
        return;
    if (watermark == nullptr) {
        watermark = new (std::nothrow) Watermark{};
        if (watermark == nullptr)
            return;
    }
    if (watermark->blendFailed)
        return;
    ID3D11Texture2D* backBuffer{};
    if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuffer))))
        return;
    // Same deal as the panel: draw with whichever device owns the back buffer,
    // a graphics provider may have handed the game a different one.
    ID3D11Device* owner{};
    backBuffer->GetDevice(&owner);
    if (owner != nullptr) {
        ID3D11DeviceContext* ownerContext{};
        owner->GetImmediateContext(&ownerContext);
        if (ownerContext != nullptr) {
            drawOnto(*watermark, backBuffer, owner, ownerContext);
            ownerContext->Release();
        }
        owner->Release();
    }
    backBuffer->Release();
}

}  // namespace sf::modules
