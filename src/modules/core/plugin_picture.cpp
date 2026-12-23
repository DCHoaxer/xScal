#include "modules/core/plugin_picture.hpp"

#include <Windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstddef>

namespace sf::modules {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kWidth = 320;
constexpr UINT kHeight = 180;
constexpr std::size_t kPixelBytes = static_cast<std::size_t>(kWidth) * kHeight * 4;

// Pixels as B, G, R, A. Transparent areas become black.
bool DecodePng(std::span<const std::uint8_t> png, std::vector<unsigned char>& pixels) {
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> converter;
    ComPtr<IWICBitmapScaler> scaler;
    UINT width = 0;
    UINT height = 0;
    if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(png.data()), static_cast<DWORD>(png.size()))) ||
        FAILED(factory->CreateDecoderFromStream(
            stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) ||
        FAILED(frame->GetSize(&width, &height)) || width == 0 || height == 0 ||
        FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)) ||
        FAILED(factory->CreateBitmapScaler(&scaler))) {
        return false;
    }
    // Scaled until the picture covers 320x180, then the middle is copied out. Wine has no
    // IWICBitmapClipper to crop first.
    UINT scaledWidth = kWidth;
    UINT scaledHeight = kHeight;
    if (width * kHeight >= height * kWidth) {
        scaledWidth = (std::max)(kWidth, width * kHeight / height);
    } else {
        scaledHeight = (std::max)(kHeight, height * kWidth / width);
    }
    const WICRect middle{static_cast<INT>((scaledWidth - kWidth) / 2),
        static_cast<INT>((scaledHeight - kHeight) / 2), static_cast<INT>(kWidth), static_cast<INT>(kHeight)};
    pixels.resize(kPixelBytes);
    return SUCCEEDED(scaler->Initialize(
               converter.Get(), scaledWidth, scaledHeight, WICBitmapInterpolationModeFant)) &&
        SUCCEEDED(scaler->CopyPixels(&middle, kWidth * 4, static_cast<UINT>(pixels.size()), pixels.data()));
}

void AppendUi16(std::vector<unsigned char>& out, std::uint32_t value) {
    out.push_back(static_cast<unsigned char>(value));
    out.push_back(static_cast<unsigned char>(value >> 8));
}

void AppendUi32(std::vector<unsigned char>& out, std::uint32_t value) {
    AppendUi16(out, value & 0xFFFF);
    AppendUi16(out, value >> 16);
}

// zlib stream of stored blocks. xScal has no compressor, and the SWF never leaves the process.
void AppendStoredZlib(std::vector<unsigned char>& out, const std::vector<unsigned char>& data) {
    constexpr std::size_t kMaximumBlock = 0xFFFF;
    out.insert(out.end(), {0x78, 0x01});
    for (std::size_t offset = 0; offset < data.size();) {
        const std::size_t size = (std::min)(kMaximumBlock, data.size() - offset);
        out.push_back(offset + size == data.size() ? 1 : 0);
        AppendUi16(out, static_cast<std::uint32_t>(size));
        AppendUi16(out, static_cast<std::uint32_t>(~size & 0xFFFF));
        out.insert(out.end(), data.begin() + static_cast<std::ptrdiff_t>(offset),
            data.begin() + static_cast<std::ptrdiff_t>(offset + size));
        offset += size;
    }
    std::uint32_t low = 1;
    std::uint32_t high = 0;
    for (const unsigned char byte : data) {
        low = (low + byte) % 65521;
        high = (high + low) % 65521;
    }
    // Adler-32, big-endian.
    out.insert(out.end(), {static_cast<unsigned char>(high >> 8), static_cast<unsigned char>(high),
        static_cast<unsigned char>(low >> 8), static_cast<unsigned char>(low)});
}

std::vector<unsigned char> MakeSwf(const std::vector<unsigned char>& bgra) {
    // Everything but the pixels is the same for every picture. Lengths are in twips, 20 per pixel.
    constexpr unsigned char kHeader[] = {
        'F', 'W', 'S', 10, 0, 0, 0, 0,                   // version 10; the file length is set below
        0x70, 0x00, 0x0C, 0x80, 0x00, 0x00, 0x70, 0x80,  // RECT 0..6400, 0..3600
        0x00, 0x01, 0x01, 0x00,                          // 1 frame per second, 1 frame
        0x44, 0x11, 0x08, 0x00, 0x00, 0x00,              // FileAttributes: ActionScript 3
        0x3F, 0x09,                                      // DefineBitsLossless2, long length
    };
    constexpr unsigned char kFooter[] = {
        // DefineShape3, 37 bytes: character 2, a 320x180 rectangle filled with bitmap 1.
        0x25, 0x08,
        0x02, 0x00, 0x70, 0x00, 0x0C, 0x80, 0x00, 0x00, 0x70, 0x80, 0x01, 0x41, 0x01,
        0x00, 0xD9, 0x40, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x10, 0x0C, 0x27, 0xB5,
        0xC2, 0x1E, 0x0C, 0x80, 0x76, 0xC7, 0xC3, 0xC2, 0x70, 0x00, 0x00,
        0x85, 0x06, 0x02, 0x01, 0x00, 0x02, 0x00,        // PlaceObject2: character 2 at depth 1
        0x40, 0x00, 0x00, 0x00,                          // ShowFrame, End
    };
    std::vector<unsigned char> argb(bgra.size());
    for (std::size_t i = 0; i < bgra.size(); i += 4) {
        argb[i] = 0xFF;
        argb[i + 1] = bgra[i + 2];
        argb[i + 2] = bgra[i + 1];
        argb[i + 3] = bgra[i];
    }
    std::vector<unsigned char> bitmap;
    bitmap.reserve(argb.size() + 64);
    AppendUi16(bitmap, 1);  // character ID
    bitmap.push_back(5);    // 32-bit ARGB
    AppendUi16(bitmap, kWidth);
    AppendUi16(bitmap, kHeight);
    AppendStoredZlib(bitmap, argb);

    std::vector<unsigned char> swf(std::begin(kHeader), std::end(kHeader));
    swf.reserve(bitmap.size() + 128);
    AppendUi32(swf, static_cast<std::uint32_t>(bitmap.size()));
    swf.insert(swf.end(), bitmap.begin(), bitmap.end());
    swf.insert(swf.end(), std::begin(kFooter), std::end(kFooter));
    const auto size = static_cast<std::uint32_t>(swf.size());
    for (std::size_t i = 0; i < 4; ++i) {
        swf[4 + i] = static_cast<unsigned char>(size >> (8 * i));
    }
    return swf;
}

DWORD WINAPI ConvertPicture(void* parameter) {
    const std::unique_ptr<std::shared_ptr<PictureConversion>> owner{
        static_cast<std::shared_ptr<PictureConversion>*>(parameter)};
    PictureConversion& conversion = **owner;
    // COM is initialized on this thread so the game's threads keep their apartment.
    if (SUCCEEDED(::CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
        try {
            std::vector<unsigned char> pixels;
            if (DecodePng(conversion.png, pixels)) {
                conversion.swf = MakeSwf(pixels);
            }
        } catch (...) {
            conversion.swf.clear();
        }
        ::CoUninitialize();
    }
    conversion.done.store(true, std::memory_order_release);
    return 0;
}

}  // namespace

std::shared_ptr<PictureConversion> StartPictureConversion(std::span<const std::uint8_t> png) {
    if (png.empty()) {
        return nullptr;
    }
    auto conversion = std::make_shared<PictureConversion>();
    conversion->png = png;
    auto owner = std::make_unique<std::shared_ptr<PictureConversion>>(conversion);
    const HANDLE thread = ::CreateThread(nullptr, 0, &ConvertPicture, owner.get(), 0, nullptr);
    if (!thread) {
        return nullptr;
    }
    (void)owner.release();
    (void)::CloseHandle(thread);
    return conversion;
}

}  // namespace sf::modules
