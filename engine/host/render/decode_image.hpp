// Shared CPU decode for synchronous and background GPU uploads. WIC owns
// no display-list state. Callers provide a factory local to their COM thread.
#pragma once
#include <wincodec.h>
#include <wrl/client.h>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace bvn {
inline bool decodePrgba(IWICImagingFactory* fac, const std::string& path,
                        const std::vector<uint8_t>* encoded, UINT& w, UINT& h,
                        std::vector<uint8_t>& px, size_t limit = 256u << 20) {
    using Microsoft::WRL::ComPtr;
    if (!fac) return false;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> dec;
    if (encoded) {
        if (encoded->empty() || encoded->size() > UINT32_MAX || FAILED(fac->CreateStream(&stream)) ||
            FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(encoded->data()), DWORD(encoded->size()))) ||
            FAILED(fac->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)))
            return false;
    } else {
        auto wp = std::filesystem::u8path(path);
        if (FAILED(fac->CreateDecoderFromFilename(wp.c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnDemand, &dec))) return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(dec->GetFrame(0, &frame)) || FAILED(fac->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPRGBA, WICBitmapDitherTypeNone,
                                nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
    if (FAILED(conv->GetSize(&w, &h)) || !w || !h || w > 16384 || h > 16384 ||
        uint64_t(w) * h > 64ull * 1024 * 1024) return false;
    if (uint64_t(w) * h * 4 > limit) return false;
    px.resize(size_t(w) * h * 4);
    if (FAILED(conv->CopyPixels(nullptr, w * 4, (UINT)px.size(), px.data()))) return false;
    return true;
}
} // namespace bvn
