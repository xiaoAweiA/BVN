// C++ 侧 SWF 容器读取（FWS / CWS / ZWS）与 DefineBinaryData、SymbolClass、DoABC 提取。
// 供 ModuleManager 使用：真实 SWF 字节 -> 解压 -> 标签遍历 -> 类清单/AOT 清单关联。
// 压缩实现：
//   FWS 直通；CWS 用 zlib inflate；ZWS 用 LZMA1 raw 解码（参考 avmplus other-licenses/lzma 算法移植，
//   自包含最小实现，带长度上限防护，不引入外部依赖）。
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <map>

namespace bvn {

struct SwfTagInfo {
    int code = 0;
    uint32_t offset = 0;   // payload offset in uncompressed body
    uint32_t length = 0;
};

struct SwfBinaryData {
    int id = 0;
    std::vector<uint8_t> data;
};

struct SwfSymbolClass {
    int id = 0;
    std::string name;
    int frame = 1; // one-based root frame containing this SymbolClass tag
};

struct SwfModuleInfo {
    int version = 0;
    std::string compression;    // FWS/CWS/ZWS
    uint32_t uncompressedSize = 0;
    int stageWidth = 0, stageHeight = 0;   // pixels（取整）
    double frameRate = 0.0;
    int frameCount = 0;
    std::vector<SwfTagInfo> tags;
    std::vector<SwfBinaryData> binaryData;     // DefineBinaryData (tag 87)
    std::vector<SwfSymbolClass> symbolClasses; // SymbolClass (tag 76)
    std::string documentClass;                 // SymbolClass id 0
    std::vector<uint32_t> abcFlags; // DoABC bit 0 selects lazy initialization.
    std::vector<std::pair<std::string, std::vector<uint8_t>>> abcBlocks; // DoABC name -> payload
    std::string error;
    bool ok = false;
};

// 解析 SWF 字节（支持 FWS/CWS/ZWS）。所有长度均有上限检查，失败时 info.ok=false 且 info.error 给出原因。
bool parseSwfModule(const uint8_t* data, size_t size, SwfModuleInfo& info, size_t maxUncompressed = 256u * 1024u * 1024u);
bool parseSwfModule(const uint8_t* data, size_t size, SwfModuleInfo& info, std::vector<uint8_t>& body,
                    size_t maxUncompressed = 256u * 1024u * 1024u);

// 解压 SWF 到未压缩 body（签名/版本单独返回；FWS/CWS/ZWS 均支持）。
bool decompressSwf(const uint8_t* data, size_t size, int* versionOut, std::string* compressionOut,
                   std::vector<uint8_t>& bodyOut, std::string* err = nullptr,
                   size_t maxUncompressed = 256u * 1024u * 1024u);

} // namespace bvn
