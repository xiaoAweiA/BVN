// Compile the exact shader sources paired with this renderer. This program
// runs only on the build machine. A shipped player needs no HLSL or compiler.
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

using Microsoft::WRL::ComPtr;

static bool emit(std::ostream& header, const wchar_t* file, const char* entry,
                 const char* profile, const char* name) {
    const D3D_SHADER_MACRO defines[] = {{"BVN_PROJECTIVE", "1"}, {nullptr, nullptr}};
    ComPtr<ID3DBlob> code, messages;
    const auto hr = D3DCompileFromFile(file, defines, nullptr, entry, profile,
        D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &messages);
    if (messages) std::fprintf(stderr, "%s\n", static_cast<const char*>(messages->GetBufferPointer()));
    if (FAILED(hr)) {
        std::fprintf(stderr, "Cannot compile %s (%s, HRESULT %08lx)\n", entry, profile, hr);
        return false;
    }
    header << "alignas(4) inline constexpr unsigned char " << name << "[] = {";
    const auto* bytes = static_cast<const unsigned char*>(code->GetBufferPointer());
    for (size_t i = 0; i < code->GetBufferSize(); ++i) {
        if (i % 24 == 0) header << "\n    ";
        header << unsigned(bytes[i]) << ',';
    }
    header << "\n};\n";
    return true;
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 4) return 2;
    std::ostringstream header;
    header << "#pragma once\nnamespace bvn::shaders {\n";
    if (!emit(header, argv[1], "main", "vs_4_0", "vertex")) return 1;
    if (!emit(header, argv[2], "main", "ps_4_0", "general")) return 1;
    for (const auto* name : {"sprite", "pixelSprite", "matrixSprite", "maskedSprite",
                             "vectorSprite", "blendSprite", "backdropSprite",
                             "pixelMaskedSprite", "pixelVectorSprite", "pixelMatrixSprite"}) {
        if (!emit(header, argv[2], name, "ps_4_0", name)) return 1;
    }
    std::ofstream out(std::filesystem::path(argv[3]), std::ios::binary);
    out << header.str() << "}\n";
    out.close();
    if (!out) std::fprintf(stderr, "Unable to write shader header\n");
    return out ? 0 : 1;
}
