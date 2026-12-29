// C++ SWF 容器读取：FWS / CWS / ZWS 解压 + 标签遍历 + DefineBinaryData / SymbolClass / DoABC 提取。
#include "bvn/swf_reader.hpp"
#include "bvn/swf_string.hpp"

#include <algorithm>

extern "C" {
#include "../third_party/zlib/zlib.h"
#include "../third_party/lzma/LzmaDec.h"
#include "../third_party/lzma/Types.h"
}

namespace bvn {
namespace {

static uint64_t memReadU32(const uint8_t* p) {
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24);
}
static uint16_t memReadU16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }

// ---- zlib inflate（截断/上限防护） -----------------------------------------
static bool inflateZlib(const uint8_t* src, size_t srcLen, size_t expectedLen, size_t maxOut, std::vector<uint8_t>& out, std::string& err) {
    if (expectedLen > maxOut) { err = "uncompressed size exceeds limit"; return false; }
    // Reserve a sentinel byte so incomplete input cannot mask excess output.
    out.assign(expectedLen+1, 0);
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit(&zs) != Z_OK) { err = "inflateInit failed"; return false; }
    zs.next_in = const_cast<Bytef*>(src);
    zs.avail_in = (uInt)std::min<size_t>(srcLen, 0xFFFFFFFFu);
    zs.next_out = out.data();
    zs.avail_out = (uInt)std::min<size_t>(out.size(), 0xFFFFFFFFu);
    int r = inflate(&zs, Z_FINISH);
    size_t produced = zs.total_out;
    bool missingTrailer = r == Z_BUF_ERROR && !zs.avail_in;
    inflateEnd(&zs);
    // Some exporters omit the deflate trailer. Accept only a complete SWF
    // body of the declared size. A bad checksum still fails with Z_DATA_ERROR.
    if (produced != expectedLen || (r != Z_STREAM_END && !missingTrailer)) {
        err = "zlib inflate failed";
        return false;
    }
    out.resize(produced);
    return true;
}

// ---- LZMA1 raw 解码（ISzAlloc 内存分配器） ---------------------------------
static void* szAllocFn(void*, size_t sz) { return malloc(sz); }
static void szFreeFn(void*, void* p) { free(p); }
static ISzAlloc g_alloc = { szAllocFn, szFreeFn };

static bool inflateLzma(const uint8_t* src, size_t srcLen, size_t uncompressedLen, const uint8_t props[5], size_t maxOut, std::vector<uint8_t>& out, std::string& err) {
    if (uncompressedLen == 0 || uncompressedLen > maxOut) { err = "lzma size invalid"; return false; }
    CLzmaDec st;
    LzmaDec_Construct(&st);
    SRes r = LzmaDec_Allocate(&st, props, 5, &g_alloc);
    if (r != SZ_OK) { err = "lzma alloc failed"; return false; }
    LzmaDec_Init(&st);
    out.assign(uncompressedLen, 0);
    SizeT destLen = (SizeT)uncompressedLen;
    SizeT srcLenOut = (SizeT)srcLen;
    ELzmaFinishMode finish = LZMA_FINISH_END;
    ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
    r = LzmaDec_DecodeToBuf(&st, out.data(), &destLen, src, &srcLenOut, finish, &status);
    LzmaDec_Free(&st, &g_alloc);
    if (r != SZ_OK) { err = "lzma decode failed"; return false; }
    out.resize(destLen);
    return true;
}

struct BitReader {
    const uint8_t* d; size_t n; size_t bitPos = 0;
    BitReader(const uint8_t* p, size_t len) : d(p), n(len) {}
    uint32_t readBits(int count) {
        uint32_t v = 0;
        for (int i = 0; i < count; i++) {
            size_t byte = bitPos >> 3;
            uint8_t b = byte < n ? d[byte] : 0;
            v = (v << 1) | ((b >> (7 - (bitPos & 7))) & 1);
            bitPos++;
        }
        return v;
    }
    int32_t readSigned(int count) {
        if (count == 0) return 0;
        uint32_t v = readBits(count);
        if (v & (1u << (count - 1))) v |= ~((1u << count) - 1u);
        return (int32_t)v;
    }
    void align() { bitPos = (bitPos + 7) & ~(size_t)7; }
    size_t bytePos() const { return (bitPos + 7) >> 3; }
};

struct TagHeader { int code; uint32_t len; };

// 遍历标签流，返回 payload 起始偏移
static bool walkTags(const std::vector<uint8_t>& body, SwfModuleInfo& info, std::string& err) {
    if (body.size() < 8) { err = "swf body too small"; return false; }
    BitReader br(body.data(), body.size());
    int nbits = (int)br.readBits(5);
    if (nbits > 31) { err = "bad rect bits"; return false; }
    int xmin = br.readSigned(nbits), xmax = br.readSigned(nbits);
    int ymin = br.readSigned(nbits), ymax = br.readSigned(nbits);
    br.align();
    info.stageWidth = (int)((xmax - xmin) / 20.0 + 0.5);
    info.stageHeight = (int)((ymax - ymin) / 20.0 + 0.5);
    size_t pos = br.bytePos();
    if (pos + 4 > body.size()) { err = "truncated swf header"; return false; }
    uint16_t fr = memReadU16(body.data() + pos);
    info.frameRate = (fr >> 8) + (fr & 0xFF) / 256.0;
    info.frameCount = memReadU16(body.data() + pos + 2);
    pos += 4;
    int frame = 1;
    int guard = 0;
    while (pos + 2 <= body.size()) {
        if (++guard > 2000000) { err = "too many tags"; return false; }
        uint32_t th = memReadU16(body.data() + pos); pos += 2;
        int code = (int)(th >> 6);
        uint32_t len = th & 0x3F;
        if (len == 0x3F) {
            if (pos + 4 > body.size()) { err = "truncated long tag"; return false; }
            len = (uint32_t)memReadU32(body.data() + pos); pos += 4;
        }
        if (pos + len > body.size()) { err = "tag overruns buffer"; return false; }
        SwfTagInfo ti; ti.code = code; ti.offset = (uint32_t)pos; ti.length = len;
        info.tags.push_back(ti);
        const uint8_t* pay = body.data() + pos;
        if (code == 1) ++frame;
        if (code == 87) { // DefineBinaryData: u16 id, u32 reserved, data
            if (len >= 6) {
                SwfBinaryData bd;
                bd.id = memReadU16(pay);
                bd.data.assign(pay + 6, pay + len);
                info.binaryData.push_back(std::move(bd));
            }
        } else if (code == 76) { // SymbolClass
            if (len >= 2) {
                int n = memReadU16(pay);
                size_t q = 2;
                for (int i = 0; i < n && q + 2 <= len; i++) {
                    int cid = memReadU16(pay + q); q += 2;
                    std::string nm = swfCString(pay, len, q);
                    if (cid == 0) info.documentClass = nm;
                    else info.symbolClasses.push_back({ cid, nm, frame });
                }
            }
        } else if (code == 72) { // DoABCDefine has neither flags nor a name.
            info.abcFlags.push_back(0);
            info.abcBlocks.emplace_back("", std::vector<uint8_t>(pay, pay + len));
        } else if (code == 82) { // DoABC: u32 flags + name cstr + abc
            if (len >= 5) {
                size_t q = 4;
                std::string nm = swfCString(pay, len, q);
                info.abcFlags.push_back(uint32_t(memReadU32(pay)));
                info.abcBlocks.emplace_back(nm, std::vector<uint8_t>(pay + q, pay + len));
            }
        } else if (code == 0) {
            break;
        }
        pos += len;
    }
    return true;
}

} // namespace

bool decompressSwf(const uint8_t* data, size_t size, int* versionOut, std::string* compressionOut,
                   std::vector<uint8_t>& bodyOut, std::string* errOut, size_t maxUncompressed) {
    std::string err;
    if (!data || size < 8) { if (errOut) *errOut = "swf too small"; return false; }
    if (data[0] != 'F' && data[0] != 'C' && data[0] != 'Z') { if (errOut) *errOut = "not a SWF (bad signature)"; return false; }
    if (data[1] != 'W' || data[2] != 'S') { if (errOut) *errOut = "not a SWF (bad signature)"; return false; }
    if (versionOut) *versionOut = data[3];
    if (data[0] == 'F') {
        if (compressionOut) *compressionOut = "FWS";
        bodyOut.assign(data + 8, data + size);
        return true;
    } else if (data[0] == 'C') {
        if (compressionOut) *compressionOut = "CWS";
        size_t ulen = (size_t)memReadU32(data + 4);
        if (ulen <= 8) { if (errOut) *errOut = "invalid CWS length"; return false; }
        if (!inflateZlib(data + 8, size - 8, ulen - 8, maxUncompressed, bodyOut, err)) { if (errOut) *errOut = err; return false; }
        return true;
    } else {
        if (compressionOut) *compressionOut = "ZWS";
        if (size < 17) { if (errOut) *errOut = "truncated ZWS header"; return false; }
        size_t ulen = (size_t)memReadU32(data + 4);
        size_t clen = (size_t)memReadU32(data + 8);
        if (clen == 0 || 17 + clen > size) clen = size - 17;
        if (!inflateLzma(data + 17, clen, ulen, data + 12, maxUncompressed, bodyOut, err)) { if (errOut) *errOut = err; return false; }
        return true;
    }
}

bool parseSwfModule(const uint8_t* data, size_t size, SwfModuleInfo& info, size_t maxUncompressed) {
    std::vector<uint8_t> body;
    return parseSwfModule(data, size, info, body, maxUncompressed);
}

bool parseSwfModule(const uint8_t* data, size_t size, SwfModuleInfo& info, std::vector<uint8_t>& body,
                    size_t maxUncompressed) {
    info = SwfModuleInfo{};
    std::string err;
    if (!decompressSwf(data, size, &info.version, &info.compression, body, &err, maxUncompressed)) {
        info.error = err;
        return false;
    }
    info.uncompressedSize = (uint32_t)body.size();
    if (!walkTags(body, info, err)) { info.error = err; return false; }
    info.ok = true;
    return true;
}

} // namespace bvn
