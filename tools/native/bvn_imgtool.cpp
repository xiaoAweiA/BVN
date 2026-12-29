// 导入期图像工具：用 WIC 解码 JPEG 为 RGBA 原始文件（给 gfx 烘焙流程用）。
// 用法： bvn_imgtool decode-jpeg <in.jpg> <out.rgba> [alpha.bin]
// 输出文件格式： "BVNRGBA1" + u32 w + u32 h + RGBA8 像素（w*h*4）
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdint>
#include <vector>
#include <algorithm>
#include <cstdlib>
#include <string>

using Microsoft::WRL::ComPtr;

static bool decode(const std::wstring& path, std::vector<uint8_t>& rgba, int& w, int& h) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> fac;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac)))) return false;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(fac->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) return false;
    ComPtr<IWICBitmapFrameDecode> fr;
    if (FAILED(dec->GetFrame(0, &fr))) return false;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(fac->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(fr.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
    UINT uw = 0, uh = 0;
    if (FAILED(conv->GetSize(&uw,&uh)) || !uw || !uh || uint64_t(uw)*uh>(1u<<28)) return false;
    w = (int)uw; h = (int)uh;
    rgba.resize((size_t)w * h * 4);
    return SUCCEEDED(conv->CopyPixels(nullptr, uw * 4, (UINT)rgba.size(), rgba.data()));
}

// Compare final stage RGB values. The opaque stage has no alpha metric.
static int compare(const wchar_t* first,const wchar_t* second) {
    std::vector<uint8_t> a,b;
    int w=0,h=0,bw=0,bh=0;
    if (!decode(first,a,w,h) || !decode(second,b,bw,bh) || bw!=w || bh!=h) {
        fprintf(stderr,"cannot compare images of unknown or unequal dimensions\n");
        return 1;
    }
    uint64_t absolute=0,over16=0;
    int peak=0;
    for (size_t i=0;i<a.size();i+=4) {
        int local=0;
        for (size_t j=i;j<i+3;++j) {
            int delta=std::abs(int(a[j])-int(b[j]));
            absolute+=delta;
            local=std::max(local,delta);
        }
        peak=std::max(peak,local);
        over16+=(local>16);
    }
    double pixels=double(w)*h;
    printf("{\"width\":%d,\"height\":%d,\"mae_rgb\":%.8f,\"fraction_over_16\":%.8f,\"max_channel\":%d}\n",
           w,h,absolute/(pixels*3.),over16/pixels,peak);
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc==4 && std::wstring(argv[1])==L"compare") return compare(argv[2],argv[3]);
    if (argc < 4 || std::wstring(argv[1]) != L"decode-jpeg") {
        fprintf(stderr, "usage: bvn_imgtool compare <reference.png> <output.png>\n");
        fprintf(stderr, "usage: bvn_imgtool decode-jpeg <in.jpg> <out.rgba> [alpha.bin]\n");
        return 2;
    }
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (!decode(argv[2], rgba, w, h)) {
        fprintf(stderr, "decode failed\n");
        return 1;
    }
    if (argc >= 5) {
        FILE* af = _wfopen(argv[4], L"rb");
        if (af) {
            fseek(af, 0, SEEK_END);
            long n = ftell(af);
            fseek(af, 0, SEEK_SET);
            if (n >= (long)w * h) {
                std::vector<uint8_t> al(w * h);
                fread(al.data(), 1, w * h, af);
                for (int i = 0; i < w * h; ++i) rgba[i * 4 + 3] = al[i];
            }
            fclose(af);
        }
    }
    FILE* f = _wfopen(argv[3], L"wb");
    if (!f) { fprintf(stderr, "cannot write %ls\n", argv[3]); return 1; }
    fwrite("BVNRGBA1", 1, 8, f);
    uint32_t ww = (uint32_t)w, hh = (uint32_t)h;
    fwrite(&ww, 4, 1, f);
    fwrite(&hh, 4, 1, f);
    fwrite(rgba.data(), 1, rgba.size(), f);
    fclose(f);
    return 0;
}
