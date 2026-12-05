#include "modules/core/perf_panel_blend.hpp"

#include "platform/diagnostics.hpp"

#include <Windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>

namespace sf::modules {
namespace {

// How much of the border covers the game behind it.
constexpr float kBorderOpacity = 0.4f;

// One triangle that covers the viewport; the viewport is the panel's rectangle.
// Texels with alpha under one half are border (see PanelPainter::Pack).
constexpr char kShaders[] = R"(
Texture2D<float4> panel : register(t0);
cbuffer Look : register(b0) {
    float2 origin;
    float borderOpacity;
    float unused;
};
float4 vertexMain(uint id : SV_VertexID) : SV_Position {
    float2 corner = float2((id << 1) & 2, id & 2);
    return float4(corner * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 pixelMain(float4 position : SV_Position) : SV_Target {
    float4 color = panel.Load(int3(int2(position.xy - origin), 0));
    return float4(color.rgb, color.a < 0.5 ? borderOpacity : 1.0);
}
)";

struct Look final {
    float originX;
    float originY;
    float borderOpacity;
    float unused;
};

template <class T>
void releaseIfSet(T*& object) noexcept {
    if (object != nullptr) {
        object->Release();
        object = nullptr;
    }
}

// d3dcompiler_47.dll ships with Windows 8.1 and later and with Wine. It is
// loaded with LoadLibrary when the panel is first drawn, not imported, so the
// game's import table is not touched.
[[nodiscard]] ID3DBlob* compile(pD3DCompile compileFunction, const char* entry, const char* target) noexcept {
    ID3DBlob* code{};
    ID3DBlob* errors{};
    const HRESULT result = compileFunction(kShaders, sizeof(kShaders) - 1, "xscal_perf_panel", nullptr,
        nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(result)) {
        DiagnosticLogFormat("xScal perf panel: could not compile %s (0x%08lX): %s", entry,
            static_cast<unsigned long>(result),
            errors != nullptr ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        releaseIfSet(code);
    }
    releaseIfSet(errors);
    return code;
}

}  // namespace

PanelBlend::~PanelBlend() {
    release();
}

void PanelBlend::release() noexcept {
    releaseIfSet(contextState_);
    releaseIfSet(vertexShader_);
    releaseIfSet(pixelShader_);
    releaseIfSet(blend_);
    releaseIfSet(rasterizer_);
    releaseIfSet(look_);
    device_ = nullptr;
}

bool PanelBlend::make(ID3D11Device* device) noexcept {
    release();
    const HMODULE compiler = ::LoadLibraryW(L"d3dcompiler_47.dll");
    const auto compileFunction = compiler != nullptr
        ? reinterpret_cast<pD3DCompile>(::GetProcAddress(compiler, "D3DCompile"))
        : nullptr;
    if (compileFunction == nullptr) {
        DiagnosticLog("xScal perf panel: d3dcompiler_47.dll is not available; the panel is drawn opaque");
        return false;
    }
    ID3DBlob* vertexCode = compile(compileFunction, "vertexMain", "vs_4_0");
    ID3DBlob* pixelCode = compile(compileFunction, "pixelMain", "ps_4_0");
    bool made = vertexCode != nullptr && pixelCode != nullptr &&
        SUCCEEDED(device->CreateVertexShader(
            vertexCode->GetBufferPointer(), vertexCode->GetBufferSize(), nullptr, &vertexShader_)) &&
        SUCCEEDED(device->CreatePixelShader(
            pixelCode->GetBufferPointer(), pixelCode->GetBufferSize(), nullptr, &pixelShader_));
    releaseIfSet(vertexCode);
    releaseIfSet(pixelCode);

    if (made) {
        D3D11_BLEND_DESC blend{};
        D3D11_RENDER_TARGET_BLEND_DESC& target = blend.RenderTarget[0];
        target.BlendEnable = TRUE;
        target.SrcBlend = D3D11_BLEND_SRC_ALPHA;
        target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        target.BlendOp = D3D11_BLEND_OP_ADD;
        // The back buffer's alpha is kept as the game left it.
        target.SrcBlendAlpha = D3D11_BLEND_ZERO;
        target.DestBlendAlpha = D3D11_BLEND_ONE;
        target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        D3D11_RASTERIZER_DESC rasterizer{};
        rasterizer.FillMode = D3D11_FILL_SOLID;
        rasterizer.CullMode = D3D11_CULL_NONE;
        rasterizer.DepthClipEnable = TRUE;
        D3D11_BUFFER_DESC look{};
        look.ByteWidth = sizeof(Look);
        look.Usage = D3D11_USAGE_DEFAULT;
        look.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        made = SUCCEEDED(device->CreateBlendState(&blend, &blend_)) &&
            SUCCEEDED(device->CreateRasterizerState(&rasterizer, &rasterizer_)) &&
            SUCCEEDED(device->CreateBuffer(&look, nullptr, &look_));
    }

    if (made) {
        ID3D11Device1* device1{};
        made = SUCCEEDED(device->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&device1)));
        if (made) {
            const D3D_FEATURE_LEVEL level = device->GetFeatureLevel();
            // A device made single-threaded only accepts a state made the same way.
            const UINT flags = (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) != 0
                ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED
                : 0;
            made = SUCCEEDED(device1->CreateDeviceContextState(
                flags, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &contextState_));
            device1->Release();
        }
        if (!made)
            DiagnosticLog("xScal perf panel: no D3D11.1 context state; the panel is drawn opaque");
    }
    if (!made) {
        release();
        return false;
    }
    device_ = device;
    return true;
}

bool PanelBlend::Draw(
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
    std::uint32_t pictureY) noexcept {
    if (unavailable_ || right <= left || bottom <= top)
        return false;
    if (device_ != device && !make(device)) {
        unavailable_ = true;
        return false;
    }
    ID3D11DeviceContext1* context1{};
    if (FAILED(context->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&context1)))) {
        unavailable_ = true;
        return false;
    }

    // Views are made for each draw: the swap chain may hand out another back
    // buffer, and the picture texture is remade when the output size changes.
    ID3D11RenderTargetView* targetView{};
    ID3D11ShaderResourceView* pictureView{};
    D3D11_RENDER_TARGET_VIEW_DESC targetDesc{};
    targetDesc.Format = format;
    targetDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    D3D11_SHADER_RESOURCE_VIEW_DESC pictureDesc{};
    pictureDesc.Format = format;
    pictureDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    pictureDesc.Texture2D.MipLevels = 1;
    const bool viewsMade = SUCCEEDED(device->CreateRenderTargetView(backBuffer, &targetDesc, &targetView)) &&
        SUCCEEDED(device->CreateShaderResourceView(picture, &pictureDesc, &pictureView));
    if (!viewsMade) {
        releaseIfSet(targetView);
        releaseIfSet(pictureView);
        context1->Release();
        DiagnosticLogFormat("xScal perf panel: could not make views for DXGI format %d; the panel is drawn opaque",
            static_cast<int>(format));
        unavailable_ = true;
        return false;
    }

    // The texel at pictureX, pictureY lands on the pixel at left, top.
    const Look look{static_cast<float>(left) - static_cast<float>(pictureX),
        static_cast<float>(top) - static_cast<float>(pictureY), kBorderOpacity, 0.0f};
    context->UpdateSubresource(look_, 0, nullptr, &look, 0, 0);

    ID3DDeviceContextState* gameState{};
    context1->SwapDeviceContextState(contextState_, &gameState);
    const D3D11_VIEWPORT viewport{static_cast<float>(left), static_cast<float>(top),
        static_cast<float>(right - left), static_cast<float>(bottom - top), 0.0f, 1.0f};
    const float blendFactor[4]{};
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vertexShader_, nullptr, 0);
    context->PSSetShader(pixelShader_, nullptr, 0);
    context->PSSetShaderResources(0, 1, &pictureView);
    context->PSSetConstantBuffers(0, 1, &look_);
    context->RSSetState(rasterizer_);
    context->RSSetViewports(1, &viewport);
    context->OMSetBlendState(blend_, blendFactor, 0xFFFFFFFF);
    context->OMSetRenderTargets(1, &targetView, nullptr);
    context->Draw(3, 0);
    // Clears only the panel's own state, so it holds no reference to the back
    // buffer or the picture until the next draw.
    context->ClearState();
    context1->SwapDeviceContextState(gameState, nullptr);
    releaseIfSet(gameState);

    targetView->Release();
    pictureView->Release();
    context1->Release();
    return true;
}

}  // namespace sf::modules
