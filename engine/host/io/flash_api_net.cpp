// 第六轮：网络/本地文件加载（URLLoader/URLRequest/IOErrorEvent/ProgressEvent）+ 真实 XML/XMLList（E4X 子集）
// 只允许访问本地授权资源目录（reference/OpenBleachVsNaruto/swf_output、swf_source/assets 等），不访问网络。
#include "flash/flash_api.hpp"
#include "bvn/as3_reflection.hpp"
#include "flash_io.hpp"
#include "flash_json.hpp"
#include "flash_loader_info.hpp"
#include "local_asset_path.hpp"
#include "flash/flash_datetime_regex.hpp"
#include "mods/mod_assets.hpp"
#include "drawing/flash_filters.hpp"
#include "drawing/flash_pixels.hpp"
#include "render/image_read_ahead.hpp"
#include <windows.h>
#include <filesystem>
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace bvn {

void flashApiAppendBytes(uint64_t obj, const uint8_t* p, size_t n);

static uint64_t nArg(int argc, uint64_t* argv, int i) { return (argv && i < argc) ? argv[i] : as3rt_undefined(); }
static std::string nStr(int argc, uint64_t* argv, int i) { return as3rt_to_string(nArg(argc, argv, i)); }

// ---- 本地资源根目录（授权本地文件；缺失保持失败，不访问网络） ----
static const std::vector<std::string>& assetRoots() {
    if (FlashApi::active && !FlashApi::active->applicationRoots.empty())
        return FlashApi::active->applicationRoots;
    static const std::vector<std::string> defaults = {
    "reference/swf_output_344/extracted/swf_output/",
    "reference/OpenBleachVsNaruto/swf_output/",
    "reference/OpenBleachVsNaruto/swf_source/",
    };
    return defaults;
}

template<class Buffer>
static bool readBinaryFile(const std::string& path,Buffer& out) {
    std::ifstream file(std::filesystem::u8path(path),std::ios::binary|std::ios::ate);
    if (!file) return false;
    auto length=file.tellg();
    if (length<0 || length>std::streamoff(256u*1024u*1024u)) return false;
    out.resize(size_t(length));
    return bool(file.seekg(0).read(reinterpret_cast<char*>(out.data()),length));
}

// File.applicationDirectory and the URL loaders must see exactly the same
// imported files. Only the converted config lives in our local profile.
static std::string importedPath(std::string rel) {
    const auto& mod=modProfile();
    if (!mod) return {};
    std::replace(rel.begin(),rel.end(),'\\','/');
    for (const auto& root:assetRoots()) if (rel.rfind(root,0)==0) {
        rel.erase(0,root.size());
        break;
    }
    return mod.asset(rel);
}

template<class Buffer>
static bool readLocalInto(const std::string& url,Buffer& out) {
    if (FlashApi::active && !FlashApi::active->applicationRoots.empty()) {
        auto path=desktopAssetPath(url);
        if (path.empty()) return false;
        try {
            for (const auto& root:assetRoots())
                if (readBinaryFile(root+path,out)) return true;
        } catch (const std::filesystem::filesystem_error&) {
            // Invalid UTF-8 in a URL is a load error, not a fatal player error.
        }
        return false;
    }
    std::string rel=url;
    auto p=rel.find("://");
    if (p!=std::string::npos) rel=rel.substr(p+3);
    while (!rel.empty() && (rel.front()=='/' || rel.front()=='\\')) rel.erase(rel.begin());
    if (auto path=importedPath(rel); !path.empty()) return readBinaryFile(path,out);
    if (rel.find("..")!=std::string::npos || rel.find(':')!=std::string::npos) return false;
    for (const auto& r:assetRoots()) {
        if (readBinaryFile(rel.rfind(r,0)==0?rel:r+rel,out)) return true;
    }
    return false;
}

bool readLocalAsset(const std::string& url,std::string& out) {
    return readLocalInto(url,out);
}

// Loader.load(URLRequest|String)：本地文件读取（授权资源根目录内），按 LoaderContext/currentDomain 选择域，
// 走与 loadBytes 相同的真实 SWF → SHA-256 → AOT sidecar 流程；成功/失败在 tick 内派发。
uint64_t FlashApi::loaderLoadHost(uint64_t self, int argc, uint64_t* argv) {
    if (as3rt_tag_of(self) != 7) return as3rt_undefined();
    uint64_t req = nArg(argc, argv, 0);
    std::string url;
    if (as3rt_tag_of(req) == 7) url = as3rt_to_string(as3rt_get_prop(req, "url"));
    else url = as3rt_to_string(req);
    if (getenv("BVN_RT_DBG")) fprintf(stderr, "[net] loaderLoadHost self=%llx argc=%d reqtag=%d url=[%s]%c", (unsigned long long)self, argc, as3rt_tag_of(req), url.c_str(), 10);
    uint64_t ctx = nArg(argc, argv, 1);
    PendingLoad load;
    load.useContext(ctx);
    if (as3rt_tag_of(as3rt_get_prop(self,"content"))==7) as3rt_call_method(self,"unload",{});
    auto ticket=beginResourceRequest(self);
    std::vector<uint8_t> data;
    auto* api=FlashApi::active;
    bool ok=(api && api->imageReadAhead && api->imageReadAhead->take(url,data)) || readLocalInto(url,data);
    as3rt_set_prop(self,"__requestURL",as3rt_make_string(url));
    std::string field = as3rt_to_string(as3rt_get_prop(self, "__embedField"));
    if (!ok) {
        FlashApi* a = FlashApi::active;
        if (a) {
            // 记录失败日志，tick 里派发 ioError（无 COMPLETE）
            a->urlLoadErrors.push_back({self, url, "cannot load local asset: " + url, ticket});
        }
        return as3rt_undefined();
    }
    // Do not duplicate a compressed image just to inspect its signature.
    if (isLoaderImage(data.data(),data.size())) {
        if (api) api->pendingBitmapLoads.push_back({self,load.domainId,url,
            std::make_shared<const std::vector<uint8_t>>(std::move(data)),ticket});
        return as3rt_undefined();
    }
    if (api) {
        load.loaderAtom=self;
        load.embedField=std::move(field);
        load.inlineBytes=std::move(data);
        load.ticket=ticket;
        load.readyTick=api->tickCount+1;
        api->enqueueLoad(std::move(load));
    }
    return as3rt_undefined();
}

// ---- 位图资源加载（Loader.load PNG/JPEG → content Bitmap）----
void FlashApi::processPendingBitmapLoads() {
    std::vector<PendingBitmapLoad> list;
    list.swap(pendingBitmapLoads);
    for (auto& bl : list) {
        if (!bl.bytes) continue;
        const auto& encoded=*bl.bytes;
        uint64_t loader = bl.loaderAtom;
        if (!reportLoaderProgress(dl_,loader,bl.ticket,encoded.size())) continue;
        uint64_t info = as3rt_get_prop(loader, "contentLoaderInfo");
        uint64_t bmp = as3rt_new_object("Bitmap");
        uint64_t bmd = as3rt_new_object("BitmapData");
        as3rt_copy_class_methods(bmd, as3rt_class_get("BitmapData"));
        as3rt_copy_class_methods(bmp, as3rt_class_get("Bitmap"));
        dl_.attachObject(bmp, 0, nullptr, 0);
        if (auto* n=dl_.node(bmp)) n->isBitmap=true;
        // 解析 PNG IHDR 宽高（若有）
        int w = 0, h = 0;
        if (encoded.size() >= 24 && encoded[0] == 0x89) {
            w = (encoded[16] << 24) | (encoded[17] << 16) | (encoded[18] << 8) | encoded[19];
            h = (encoded[20] << 24) | (encoded[21] << 16) | (encoded[22] << 8) | encoded[23];
        }
        if (encoded.size() >= 4 && encoded[0] == 0xff) {
            auto b = jpegImageBounds(encoded.data(), encoded.size());
            w = int(b.width()); h = int(b.height());
        }
        if (encoded.size()>=10 && encoded.front()=='G') {
            const auto* b=encoded.data();
            w=b[6]+256*b[7]; h=b[8]+256*b[9];
        }
        if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || uint64_t(w)*h > 64u*1024*1024) {
            if (!dl_.hasEventListener(info,"ioError")) loadErrors.push_back("invalid bitmap dimensions: "+bl.url);
            dispatchIoError(dl_,info,2124,"invalid bitmap dimensions");
            continue;
        }
        {
            uint64_t args[] = {as3rt_int(w),as3rt_int(h),as3rt_boolv(true),as3rt_int(0)};
            as3rt_call_ctor(bmd, as3rt_class_get("BitmapData"), 4, args);
            auto& surface = dl_.surfaces[bmd];
            surface.width = float(w); surface.height = float(h);
            DlLeaf image;
            image.image = bl.bytes;
            image.imageKey = "loader:" + bl.url;
            // Hints observe only a completed, validated image load. Queue
            // the same immutable bytes as the real BitmapData surface.
            if (!earlyImageKeys.empty() && earlyImageKeys.erase(image.imageKey)) {
                const size_t bytes=size_t(w)*h*4;
                if (bytes<=earlyImageBudget && bytes<=(24u<<20)) {
                    battleImageHints.push_back(image.imageKey);
                    earlyImageBudget-=bytes;
                }
            }
            image.imageWidth = surface.width; image.imageHeight = surface.height;
            surface.layers.push_back(std::move(image));
        }
        as3rt_set_prop(bmd, "__pngFile", as3rt_make_string(bl.url));
        as3rt_set_prop(bmp, "bitmapData", bmd);
        as3rt_set_prop(bmp, "pixelSnapping", as3rt_make_string("auto"));
        as3rt_set_prop(bmp, "smoothing", as3rt_boolv(false));
        as3rt_set_prop(bmp, "width", as3rt_int(w)); as3rt_set_prop(bmp, "height", as3rt_int(h));
        as3rt_set_prop(bmp, "__pngFile", as3rt_make_string(bl.url));
        if (as3rt_tag_of(info)==7) {
            setLoaderMetadata(info,bl.domainId,bl.url,encoded.size(),w,h,0,0,
                              encoded.front()==0xff ? "image/jpeg" :
                              encoded.front()=='G' ? "image/gif" : "image/png");
            as3rt_set_prop(bmp,"__loaderInfo",info);
            as3rt_set_prop(info,"content",bmp);
            dl_.markDocument(bmp);
        }
        as3rt_set_prop(loader, "content", bmp);
        as3rt_set_prop(loader, "__content", bmp);
        if (dl_.node(loader)) dl_.addChild(loader,bmp);
        dispatch(info, "init");
        if (!currentResourceRequest(loader,bl.ticket) || as3rt_get_prop(loader,"content") != bmp) continue;
        DlEvent ev; ev.type = "complete"; ev.target = info ? info : loader; ev.currentTarget = ev.target;
        dl_.dispatchEvent(ev.target, ev);
    }
}

// ---- XML / XMLList（E4X 子集：tag 属性、@attr、children()、toString()、for each 迭代） ----
struct XmlNode {
    std::string tag;                 // 元素名；文本节点 tag == ""
    std::vector<std::pair<std::string,std::string>> attrs; // original attribute order
    bool cdata=false, hasNamespaces=false;
    mutable uint64_t instance=0; // grouped and ordered selections refer to the same XML
    std::string text;                // 节点自身文本（拼接）
    std::vector<XmlNode*> children;  // 元素子节点
    XmlNode* parent = nullptr;
    ~XmlNode() { for (auto* child : children) delete child; }
};

static void skipXmlWs(const std::string& s, size_t& p) {
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) p++;
}
static std::string decodeXmlEntities(const std::string& t) {
    std::string out; out.reserve(t.size());
    for (size_t i = 0; i < t.size(); i++) {
        if (t[i] == '&') {
            size_t semi = t.find(';', i);
            if (semi != std::string::npos) {
                std::string ent = t.substr(i + 1, semi - i - 1);
                if (ent == "amp") out += '&';
                else if (ent == "lt") out += '<';
                else if (ent == "gt") out += '>';
                else if (ent == "quot") out += '"';
                else if (ent == "apos") out += '\'';
                else if (!ent.empty() && ent[0] == '#') {
                    int code = (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')) ? (int)strtol(ent.c_str() + 2, nullptr, 16) : atoi(ent.c_str() + 1);
                    if (code<=0 || code>0x10ffff || (code>=0xd800 && code<=0xdfff)) code=0xfffd;
                    if (code>=0x10000) {
                        out+=char(0xf0 | (code>>18)); out+=char(0x80 | ((code>>12)&63));
                        out+=char(0x80 | ((code>>6)&63)); out+=char(0x80 | (code&63));
                    }
                    else if (code < 0x80) out += (char)code;
                    else if (code < 0x800) { out += (char)(0xC0 | (code >> 6)); out += (char)(0x80 | (code & 0x3F)); }
                    else { out += (char)(0xE0 | (code >> 12)); out += (char)(0x80 | ((code >> 6) & 0x3F)); out += (char)(0x80 | (code & 0x3F)); }
                } else out += t.substr(i, semi - i + 1);
                i = semi;
                continue;
            }
        }
        out += t[i];
    }
    return out;
}
static std::string encodeXmlEntities(const std::string& t, bool attribute=false) {
    std::string out;
    for (char c : t) {
        if (c == '&') out += "&amp;"; else if (c == '<') out += "&lt;"; else if (!attribute && c == '>') out += "&gt;";
        else if (attribute && c == '"') out += "&quot;";
        else if (attribute && c == '\t') out += "&#x9;";
        else if (attribute && c == '\r') out += "&#xD;";
        else if (attribute && c == '\n') out += "&#xA;";
        else out += c;
    }
    return out;
}

static void xmlTextNode(XmlNode* parent, std::string value, bool cdata=false) {
    if (!cdata) {
        auto first=value.find_first_not_of(" \t\r\n");
        if (first==std::string::npos) return;
        value=value.substr(first,value.find_last_not_of(" \t\r\n")-first+1);
    }
    parent->text+=value;
    auto* text=new XmlNode();
    text->parent=parent;
    text->text=std::move(value);
    text->cdata=cdata;
    parent->children.push_back(text);
}

static bool namespaceDecl(const std::string& name) {
    return name=="xmlns" || name.rfind("xmlns:",0)==0;
}
static std::string elementUri(const XmlNode& node) {
    if (!node.hasNamespaces || node.tag.empty()) return {};
    const auto colon=node.tag.find(':');
    const std::string key=colon==std::string::npos ? "xmlns" : "xmlns:"+node.tag.substr(0,colon);
    for (auto p=&node; p; p=p->parent)
        for (const auto& [k,v]:p->attrs)
            if (k==key) return v;
    return {};
}
static std::string serializeXml(const XmlNode& node, unsigned depth=0) {
    if (node.tag.empty()) return node.cdata ? "<![CDATA["+node.text+"]]>" : encodeXmlEntities(node.text);
    std::string out="<"+node.tag;
    auto attr=[&](const std::string& name,const std::string& value) {
        if (!depth && name=="xmlns" && value.empty()) return;
        out+=" "+name+"=\""+encodeXmlEntities(value,true)+"\"";
    };
    for (auto& [name,value]:node.attrs) attr(name,value);
    // A selected subtree includes its in-scope namespace declarations.
    if (!depth && node.parent && node.parent->hasNamespaces) {
        std::map<std::string,bool> declared;
        for (auto p=&node; p; p=p->parent)
            for (const auto& [k,v]:p->attrs)
                if (namespaceDecl(k) && declared.emplace(k,true).second && p!=&node) attr(k,v);
    }
    if (node.children.empty()) return out+"/>";
    out+='>';
    const bool block=node.children.size()>1 || !node.children.front()->tag.empty();
    for (auto* child:node.children) {
        if (block) { out+='\n'; out.append(2*(depth+1),' '); }
        out+=serializeXml(*child,depth+1);
    }
    if (block) { out+='\n'; out.append(2*depth,' '); }
    return out+"</"+node.tag+">";
}

static XmlNode* parseXmlElement(const std::string& s, size_t& p, XmlNode* parent, int depth=0) {
    if (depth>128) { p=s.size(); return nullptr; }
    // 已定位在 '<' 且非 </、<!、<?
    p++; // '<'
    size_t start = p;
    while (p < s.size() && s[p] != ' ' && s[p] != '>' && s[p] != '/' && s[p] != '\t' && s[p] != '\n' && s[p] != '\r') p++;
    XmlNode* node = new XmlNode();
    node->tag = s.substr(start, p - start);
    node->parent = parent;
    node->hasNamespaces=parent && parent->hasNamespaces;
    // 属性
    while (p < s.size()) {
        skipXmlWs(s, p);
        if (p >= s.size()) break;
        if (s[p] == '>') { p++; break; }
        if (s[p] == '/' && p + 1 < s.size() && s[p + 1] == '>') { p += 2; return node; }
        size_t as = p;
        while (p < s.size() && s[p] != '=' && s[p] != ' ' && s[p] != '>' && s[p] != '/') p++;
        if (p == as) { ++p; continue; }
        std::string an = s.substr(as, p - as);
        if (namespaceDecl(an)) node->hasNamespaces=true;
        skipXmlWs(s, p);
        if (p < s.size() && s[p] == '=') {
            p++;
            skipXmlWs(s, p);
            if (p < s.size() && (s[p] == '"' || s[p] == '\'')) {
                char q = s[p++];
                size_t vs = p;
                while (p < s.size() && s[p] != q) p++;
                node->attrs.emplace_back(an,decodeXmlEntities(s.substr(vs,p-vs)));
                if (p < s.size()) p++;
            }
        } else {
            node->attrs.emplace_back(an,"");
        }
    }
    // 子节点 / 文本
    while (p < s.size()) {
        if (s[p] == '<') {
            if (p + 1 < s.size() && s[p + 1] == '/') {
                // 结束标签
                size_t e = s.find('>', p);
                p = (e == std::string::npos) ? s.size() : e + 1;
                return node;
            }
            if (s.compare(p,9,"<![CDATA[")==0) {
                const auto e=s.find("]]>",p+9);
                xmlTextNode(node,s.substr(p+9,e==s.npos ? e : e-p-9),true);
                p=e==s.npos ? s.size() : e+3;
                continue;
            }
            if (p + 3 < s.size() && s.substr(p, 4) == "<!--") { size_t e = s.find("-->", p); p = (e == std::string::npos) ? s.size() : e + 3; continue; }
            if (p + 1 < s.size() && (s[p + 1] == '?' || s[p + 1] == '!')) { size_t e = s.find('>', p); p = (e == std::string::npos) ? s.size() : e + 1; continue; }
            if (auto* ch=parseXmlElement(s,p,node,depth+1)) node->children.push_back(ch);
        } else {
            size_t ts = p;
            while (p < s.size() && s[p] != '<') p++;
            std::string raw = s.substr(ts, p - ts);
            xmlTextNode(node,decodeXmlEntities(raw));
        }
    }
    return node;
}

// 把 XmlNode 树转换为运行时 XML/XMLList 对象图
static uint64_t buildXmlRuntime(const XmlNode* node, uint64_t target=0);

static void setXmlListProps(uint64_t listObj, const std::vector<const XmlNode*>& items) {
    as3rt_set_prop(listObj, "length", as3rt_int((int)items.size()));
    for (size_t i = 0; i < items.size(); i++) {
        uint64_t itemObj = buildXmlRuntime(items[i]);
        as3rt_set_prop(listObj, "@item" + std::to_string(i), itemObj);  // 私有存放，避免与数字键冲突
        as3rt_set_prop(listObj,std::to_string(i),itemObj);
    }
    // 列表级属性（取首项，满足 xml.bgm.@rate 单元素场景）
    if (!items.empty()) {
        for (auto& kv : items[0]->attrs) if (!namespaceDecl(kv.first)) as3rt_set_prop(listObj, "@" + kv.first, as3rt_make_string(kv.second));
        // 单元素文本内容：列表级 "text" = 首项文本（xml.pages.page.file 的 convert_s）
        if (!items[0]->text.empty()) as3rt_set_prop(listObj, "text", as3rt_make_string(items[0]->text));
    }
}

using XmlSelection=std::vector<const XmlNode*>;

// During construction every child already owns its final XML handle.
// Project directly from the parser's ordered children. Constructor calls
// on existing XML/Lists use live VM properties, including scripted edits.
static void xmlListForward(uint64_t listObj,int depth,const XmlSelection* parsed=nullptr) {
    if (depth>8) return;
    struct Group {
        std::vector<uint64_t> items;
        XmlSelection nodes;
    };
    std::map<std::string,Group> children;
    std::map<std::string,std::string> attributes;
    auto skip=[](const std::string& k) {
        return k.empty() || k=="tag" || k=="text" || k.rfind("__",0)==0;
    };
    if (parsed) {
        for (const auto* item:*parsed) {
            for (auto& [key,value]:item->attrs)
                if (!namespaceDecl(key)) attributes.try_emplace("@"+key,value);
            for (auto* child:item->children) {
                if (skip(child->tag) || !elementUri(*child).empty()) continue;
                auto& group=children[child->tag];
                group.items.push_back(child->instance);
                group.nodes.push_back(child);
            }
        }
    } else {
        const int n=int(as3rt_to_number(as3rt_get_own_prop(listObj,"length")));
        for (int i=0;i<n;++i) {
            const auto item=as3rt_get_prop(listObj,std::to_string(i));
            if (as3rt_tag_of(item)!=7) continue;
            for (auto& key:as3rt_object_keys(item)) {
                if (skip(key)) continue;
                if (key[0]=='@') {
                    if (!attributes.count(key)) attributes[key]=as3rt_to_string(as3rt_get_prop(item,key));
                    continue;
                }
                const auto value=as3rt_get_prop(item,key);
                if (as3rt_tag_of(value)==7 && as3rt_object_class_name(value)=="XMLList") {
                    const int count=int(as3rt_to_number(as3rt_get_prop(value,"length")));
                    for (int j=0;j<count;++j)
                        children[key].items.push_back(as3rt_get_prop(value,std::to_string(j)));
                } else children[key].items.push_back(value);
            }
        }
    }
    for (auto& [key,group]:children) {
        const auto existing=as3rt_get_prop(listObj,key);
        if (as3rt_tag_of(existing)!=5 && as3rt_object_keys(existing).size()<=1) continue;
        if (as3rt_tag_of(existing)==7 && as3rt_object_class_name(existing)=="XMLList") {
            const int start=int(as3rt_to_number(as3rt_get_prop(existing,"length")));
            as3rt_set_prop(existing,"length",as3rt_int(start+int(group.items.size())));
            for (size_t i=0;i<group.items.size();++i)
                as3rt_set_prop(existing,std::to_string(start+int(i)),group.items[i]);
            xmlListForward(existing,depth+1);
            continue;
        }
        const auto sub=as3rt_new_object("XMLList");
        as3rt_set_prop(sub,"length",as3rt_int(int(group.items.size())));
        for (size_t i=0;i<group.items.size();++i)
            as3rt_set_prop(sub,std::to_string(i),group.items[i]);
        as3rt_set_prop(sub,"__isProjection",as3rt_boolv(true));
        // Attribute shorthand on a projected list takes its first item.
        auto alias=[&](const std::string& name,uint64_t value) {
            as3rt_set_prop(sub,name,value);
            as3rt_set_prop(sub,name.substr(1),value);
        };
        if (parsed) {
            for (auto& [name,value]:group.nodes.front()->attrs)
                if (!namespaceDecl(name)) alias("@"+name,as3rt_make_string(value));
        } else if (as3rt_tag_of(group.items.front())==7) {
            for (const auto& name:as3rt_object_keys(group.items.front()))
                if (!name.empty() && name[0]=='@') alias(name,as3rt_get_prop(group.items.front(),name));
        }
        as3rt_set_prop(listObj,key,sub);
        xmlListForward(sub,depth+1,parsed ? &group.nodes : nullptr);
    }
    for (const auto& [key,value]:attributes)
        if (as3rt_tag_of(as3rt_get_prop(listObj,key))==5)
            as3rt_set_prop(listObj,key,as3rt_make_string(value));
}

static uint64_t buildXmlRuntime(const XmlNode* node, uint64_t target) {
    if (!node) return as3rt_undefined();
    if (node->instance) return node->instance;
    const auto o=target ? target : as3rt_new_object("XML");
    node->instance=o;
    as3rt_set_prop(o,"tag",as3rt_make_string(node->tag));
    as3rt_set_prop(o,"text",as3rt_make_string(node->text));
    as3rt_set_prop(o,"__markup",as3rt_make_string(serializeXml(*node)));
    const auto uri=elementUri(*node);
    if (!uri.empty()) as3rt_set_prop(o,"__uri",as3rt_make_string(uri));
    for (auto p=node; p && p->hasNamespaces; p=p->parent)
        for (auto& [k,v]:p->attrs)
            if (namespaceDecl(k) && as3rt_tag_of(as3rt_get_own_prop(o,"__"+k))==5)
                as3rt_set_prop(o,"__"+k,as3rt_make_string(v));
    std::string attributeOrder;
    for (auto& [name,value]:node->attrs) {
        if (namespaceDecl(name)) continue;
        if (!attributeOrder.empty()) attributeOrder+='\t';
        attributeOrder+=name;
        as3rt_set_prop(o,"@"+name,as3rt_make_string(value));
    }
    if (!attributeOrder.empty()) as3rt_set_prop(o,"__attributeOrder",as3rt_make_string(attributeOrder));
    std::map<std::string,std::vector<const XmlNode*>> groups;
    bool complex=false;
    for (auto* c:node->children) if (!c->tag.empty()) {
        complex=true;
        if (elementUri(*c).empty()) groups[c->tag].push_back(c);
    }
    as3rt_set_prop(o,"__complex",as3rt_boolv(complex));
    for (auto& [tag,elements]:groups) {
        auto list=as3rt_new_object("XMLList");
        setXmlListProps(list,elements);
        as3rt_set_prop(o,tag,list);
        xmlListForward(list,0,&elements);
    }
    if (!node->tag.empty()) {
        auto children=as3rt_new_object("XMLList");
        setXmlListProps(children,{node->children.begin(),node->children.end()});
        as3rt_set_prop(o,"__childrenList",children);
    }
    return o;
}

// Reflection returns E4X nodes. In particular, the values produced by
// "for each (var field:XML in describeType(obj).variable)" are XML atoms,
// even when the caller only reads @name and discards the rest.
uint64_t FlashApi::describeTypeHost(uint64_t, int argc, uint64_t* argv) {
    if (!active || argc < 1) return as3rt_undefined();
    const bool isClass = as3rt_tag_of(argv[0])==10;
    auto append=[](XmlNode& parent,const char* tag) -> XmlNode& {
        auto* node=new XmlNode;
        parent.children.push_back(node);
        node->parent=&parent;
        node->tag=tag;
        return *node;
    };
    auto addFields=[&](XmlNode& parent,bool statics) {
        auto vars=as3rt_describe_variables(argv[0],statics);
        for (const auto& [name,kind]:vars) {
            auto& field=append(parent,"variable");
            field.attrs.emplace_back("name",name);
            field.attrs.emplace_back("type",kind);
        }
        return vars.size();
    };
    if (as3rt_tag_of(argv[0])==5) {
        as3rt_raise_error("TypeError","Error #1010: A term is undefined and has no properties.");
        return as3rt_undefined();
    }
    auto reflection=as3rt_reflect(argv[0]);
    using Decl=ReflectionMember;
    auto emit=[&](XmlNode& parent,const TypeReflection::Member& member) {
        auto& d=member.declaration;
        auto key=d.kind==Decl::Constant?"constant":d.kind==Decl::Method?"method":
                 d.kind==Decl::Constructor?"constructor":"accessor";
        auto& node=append(parent,key);
        if (d.kind!=Decl::Constructor) node.attrs.emplace_back("name",d.name);
        if (d.kind==Decl::Getter || d.kind==Decl::Setter)
            node.attrs.emplace_back("access",member.readWrite?"readwrite":d.kind==Decl::Getter?"readonly":"writeonly");
        if (d.kind!=Decl::Constructor && d.kind!=Decl::Method) node.attrs.emplace_back("type",d.type);
        if (d.kind!=Decl::Constant && d.kind!=Decl::Constructor) node.attrs.emplace_back("declaredBy",member.owner);
        if (d.kind==Decl::Method) node.attrs.emplace_back("returnType",d.type);
        for (size_t i=0;i<d.parameters.size();++i) {
            auto& p=append(node,"parameter");
            p.attrs.emplace_back("index",std::to_string(i+1));
            p.attrs.emplace_back("type",d.parameters[i]);
            p.attrs.emplace_back("optional",i>=d.required?"true":"false");
        }
        for (auto& data:d.metadata) {
            auto& meta=append(node,"metadata");
            meta.attrs.emplace_back("name",data.name);
            for (auto& kv:data.args) {
                auto& arg=append(meta,"arg");
                arg.attrs.emplace_back("key",kv.first);
                arg.attrs.emplace_back("value",kv.second);
            }
        }
    };
    auto members=[&](XmlNode& target,bool statics) {
        auto& list=statics?reflection.statics:reflection.instance;
        if (statics) {
            append(target,"extendsClass").attrs.emplace_back("type","Class");
            append(target,"extendsClass").attrs.emplace_back("type","Object");
        } else {
            for (auto& base:reflection.bases) append(target,"extendsClass").attrs.emplace_back("type",base);
            for (auto& iface:reflection.interfaces) append(target,"implementsInterface").attrs.emplace_back("type",iface);
        }
        for (auto& m:list) if (m.declaration.kind==Decl::Constructor) emit(target,m);
        for (auto& m:list) if (m.declaration.kind==Decl::Constant) emit(target,m);
        auto count=addFields(target,statics);
        if (statics) {
            auto& prototype=append(target,"accessor");
            prototype.attrs={{"name","prototype"},{"access","readonly"},{"type","*"},{"declaredBy","Class"}};
        }
        for (auto& m:list)
            if (m.declaration.kind==Decl::Getter || m.declaration.kind==Decl::Setter) emit(target,m);
        for (auto& m:list) if (m.declaration.kind==Decl::Method) emit(target,m);
        return count;
    };
    XmlNode type;
    type.tag = "type";
    auto typeName=as3rt_qualified_name(argv[0]);
    type.attrs.emplace_back("name",typeName);
    auto base=isClass?"Class":as3rt_qualified_name(argv[0],true);
    if (!base.empty()) type.attrs.emplace_back("base",base);
    type.attrs.emplace_back("isDynamic",isClass || reflection.dynamic?"true":"false");
    type.attrs.emplace_back("isFinal",isClass || reflection.finalType?"true":"false");
    type.attrs.emplace_back("isStatic",isClass?"true":"false");
    auto count=members(type,isClass);
    if (isClass) {
        auto& factory=append(type,"factory");
        factory.attrs.emplace_back("type",typeName);
        members(factory,false);
    }
    auto xml = buildXmlRuntime(&type, 0);
    for (const char* key : {"variable", "accessor", "method"}) {
        if (as3rt_tag_of(as3rt_get_own_prop(xml, key)) != 5) continue;
        auto empty = as3rt_new_object("XMLList");
        setXmlListProps(empty, {});
        as3rt_set_prop(xml, key, empty);
    }
    active->callLog.push_back("describeType vars=" + std::to_string(count));
    return xml;
}

uint64_t FlashApi::xmlCtorHost(uint64_t self, int argc, uint64_t* argv) {
    if (as3rt_tag_of(self) != 7) return as3rt_undefined();
    std::string raw;
    if (argc>=1 && as3rt_tag_of(argv[0])!=5 && as3rt_tag_of(argv[0])!=4) {
        // XML(existingXML) may receive a simple element whose String value
        // alone loses the element name and all attributes.
        auto v=argv[0];
        if (as3rt_tag_of(v)==7 && as3rt_object_class_name(v)=="XMLList" &&
            as3rt_to_number(as3rt_get_own_prop(v,"length"))==1) v=as3rt_get_prop(v,"0");
        const auto markup=as3rt_tag_of(v)==7 && as3rt_object_class_name(v)=="XML"
            ? as3rt_get_own_prop(v,"__markup") : as3rt_undefined();
        raw=as3rt_to_string(as3rt_tag_of(markup)==6 ? markup : v);
    }
    size_t p = 0;
    // 跳过 BOM / XML 声明 / 注释
    if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB && (unsigned char)raw[2] == 0xBF) p = 3;
    skipXmlWs(raw, p);
    while (p + 1 < raw.size() && raw[p] == '<' && (raw[p + 1] == '?' || raw[p + 1] == '!')) {
        if (raw.compare(p, 4, "<!--") == 0) { size_t e = raw.find("-->", p); p = (e == std::string::npos) ? raw.size() : e + 3; }
        else { size_t e = raw.find('>', p); p = (e == std::string::npos) ? raw.size() : e + 1; }
        skipXmlWs(raw, p);
    }
    if (p < raw.size() && raw[p] == '<' && p + 1 < raw.size() && raw[p + 1] != '?' && raw[p + 1] != '!') {
        std::unique_ptr<XmlNode> root(parseXmlElement(raw, p, nullptr));
        if (!root) return as3rt_undefined();
        buildXmlRuntime(root.get(),self);
    } else {
        XmlNode text;
        text.text=decodeXmlEntities(raw);
        buildXmlRuntime(&text,self);
    }
    return as3rt_undefined();
}
uint64_t FlashApi::xmlChildren(uint64_t self, int, uint64_t*) {
    uint64_t cl = as3rt_get_prop(self, "__childrenList");
    if (as3rt_tag_of(cl) == 7) return cl;
    // E4X XMLList.children() concatenates the children of every selected
    // element, in document order. Reuse the XML handles, including empty cells.
    auto result = as3rt_new_object("XMLList");
    int count = 0;
    if (as3rt_object_class_name(self) == "XMLList") {
        int size = (int)as3rt_to_number(as3rt_get_own_prop(self, "length"));
        for (int i = 0; i < size; ++i) {
            auto item = as3rt_get_prop(self, std::to_string(i));
            auto children = as3rt_get_prop(item, "__childrenList");
            if (as3rt_tag_of(children) != 7) continue;
            int length = (int)as3rt_to_number(as3rt_get_own_prop(children, "length"));
            for (int j = 0; j < length; ++j) {
                auto child = as3rt_get_prop(children, std::to_string(j));
                as3rt_set_prop(result, std::to_string(count++), child);
            }
        }
        as3rt_set_prop(self, "__childrenList", result);
    }
    as3rt_set_prop(result, "length", as3rt_int(count));
    return result;
}
static uint64_t xmlNamespaceCtor(uint64_t self,int argc,uint64_t* argv) {
    const auto uri=argc ? as3rt_to_string(argv[argc>1 ? 1 : 0]) : std::string();
    const auto prefix=argc>1 ? as3rt_make_string(as3rt_to_string(argv[0]))
        : (uri.empty() ? as3rt_make_string("") : as3rt_undefined());
    as3rt_set_prop(self,"uri",as3rt_make_string(uri));
    as3rt_set_prop(self,"prefix",prefix);
    return as3rt_undefined();
}
static uint64_t xmlNamespace(uint64_t self,int argc,uint64_t* argv) {
    auto tag=as3rt_to_string(as3rt_get_own_prop(self,"tag"));
    if (tag.empty()) return as3rt_null();
    const auto colon=tag.find(':');
    auto prefix=colon==std::string::npos ? std::string() : tag.substr(0,colon);
    auto uri=as3rt_get_own_prop(self,"__uri");
    if (argc) {
        prefix=as3rt_to_string(argv[0]);
        uri=as3rt_get_own_prop(self,prefix.empty() ? "__xmlns" : "__xmlns:"+prefix);
        if (!prefix.empty() && as3rt_tag_of(uri)!=6) return as3rt_undefined();
    }
    if (as3rt_tag_of(uri)!=6) uri=as3rt_make_string("");
    return as3rt_instance_new(as3rt_class_get("Namespace"),{as3rt_make_string(prefix),uri});
}
static uint64_t xmlListCtor(uint64_t self, int argc, uint64_t* argv) {
    const auto src=argc ? argv[0] : as3rt_undefined();
    const auto cls=as3rt_tag_of(src)==7 ? as3rt_object_class_name(src) : std::string();
    if (cls=="XML" || cls=="XMLList") {
        int count=cls=="XML" ? 1 : int(as3rt_to_number(as3rt_get_own_prop(src,"length")));
        as3rt_set_prop(self,"length",as3rt_int(count));
        for (int i=0; i<count; ++i) {
            const auto name=std::to_string(i);
            as3rt_set_prop(self,name,cls=="XML" ? src : as3rt_get_prop(src,name));
        }
    } else {
        auto text=as3rt_tag_of(src)==4 || as3rt_tag_of(src)==5 ? std::string() : as3rt_to_string(src);
        if (text.empty()) {
            as3rt_set_prop(self,"length",as3rt_int(0));
            return as3rt_undefined();
        }
        // An XMLList may contain several top-level elements.
        size_t pos=0;
        std::unique_ptr<XmlNode> root(parseXmlElement("<list>"+text+"</list>",pos,nullptr));
        if (!root) return as3rt_undefined();
        const XmlSelection elements(root->children.begin(),root->children.end());
        setXmlListProps(self,elements);
        xmlListForward(self,0,&elements);
        return as3rt_undefined();
    }
    xmlListForward(self,0);
    return as3rt_undefined();
}
extern "C" uint64_t bvnrt_get_descendants(uint64_t,uint64_t,uint64_t,int32_t);
static uint64_t xmlDescendants(uint64_t self,int argc,uint64_t* argv) {
    if (argc>1) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch on descendants().");
        return as3rt_undefined();
    }
    const auto key=argc ? argv[0] : as3rt_make_string("*");
    const bool any=as3rt_tag_of(key)==6 && as3rt_to_string(key)=="*";
    return bvnrt_get_descendants(self,key,as3rt_undefined(),any?2:0);
}
static uint64_t xmlAttribute(uint64_t self,int argc,uint64_t* argv) {
    if (argc!=1) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch on attribute().");
        return as3rt_undefined();
    }
    return bvnrt_get_descendants(self,argv[0],as3rt_undefined(),9);
}
static uint64_t xmlAttributes(uint64_t self,int argc,uint64_t*) {
    if (argc!=0) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch on attributes().");
        return as3rt_undefined();
    }
    return bvnrt_get_descendants(self,as3rt_make_string("*"),as3rt_undefined(),11);
}
static uint64_t xmlListLength(uint64_t self, int, uint64_t*) {
    if (as3rt_object_class_name(self)=="XML") return as3rt_int(1);
    auto length = as3rt_get_own_prop(self, "length");
    return as3rt_tag_of(length) == 5 ? as3rt_int(0) : length;
}
static int xmlItemCount(uint64_t self) {
    return as3rt_object_class_name(self)=="XMLList" ?
        int(as3rt_to_number(as3rt_get_own_prop(self,"length"))) : -1;
}
static bool isComplexXml(uint64_t self) {
    int n=xmlItemCount(self);
    if (n==0) return false;
    if (n>1) {
        for (int i=0;i<n;++i) {
            auto item=as3rt_get_prop(self,std::to_string(i));
            if (as3rt_to_bool(as3rt_get_own_prop(item,"tag")) &&
                !as3rt_to_bool(as3rt_get_own_prop(item,"__attribute"))) return true;
        }
        return false;
    }
    if (n==1) self=as3rt_get_prop(self,"0");
    return as3rt_to_bool(as3rt_get_own_prop(self,"__complex"));
}
static uint64_t xmlAsMarkup(uint64_t self,int,uint64_t*) {
    const int n=xmlItemCount(self);
    auto serialized=[](uint64_t item) {
        auto value=as3rt_get_own_prop(item,"__markup");
        if (!as3rt_to_bool(as3rt_get_own_prop(item,"__attribute"))) return value;
        return as3rt_make_string(encodeXmlEntities(as3rt_to_string(value),true));
    };
    if (n<0) return serialized(self);
    std::string joined;
    for (int i=0;i<n;++i) {
        if (i) joined+='\n';
        auto item=as3rt_get_prop(self,std::to_string(i));
        joined+=as3rt_to_string(serialized(item));
    }
    return as3rt_make_string(joined);
}
uint64_t FlashApi::xmlToString(uint64_t self, int, uint64_t*) {
    if (isComplexXml(self)) return xmlAsMarkup(self,0,nullptr);
    const int n=xmlItemCount(self);
    if (n<0) return as3rt_get_own_prop(self,"text");
    std::string text;
    for (int i=0;i<n;++i)
        text+=as3rt_to_string(as3rt_get_own_prop(as3rt_get_prop(self,std::to_string(i)),"text"));
    return as3rt_make_string(text);
}

// ---- JSON.stringify 最小实现 ----
static void jsonAppend(std::string& out, uint64_t v, int depth) {
    int t = as3rt_tag_of(v);
    if (t == 4 || t == 5) { out += "null"; return; }
    if (t == 3) { out += (as3rt_to_bool(v) ? "true" : "false"); return; }
    if (t == 1 || t == 2 || t == 0) {
        double d = as3rt_to_number(v);
        if (std::isfinite(d)) out += as3rt_to_string(v);
        else out += "null";
        return;
    }
    if (t == 6) {
        flashjson::quote(out,as3rt_to_string(v));
        return;
    }
    if (t == 9) {
        if (depth > 8) { out += "[]"; return; }
        out += "[";
        uint64_t lenv = as3rt_get_prop(v, "length");
        int n = (int)as3rt_to_number(lenv);
        for (int i = 0; i < n; i++) {
            if (i) out += ",";
            jsonAppend(out, as3rt_get_prop(v, std::to_string(i)), depth + 1);
        }
        out += "]";
        return;
    }
    if (t == 7) {
        if (depth > 8) { out += "{}"; return; }
        out += "{";
        bool first = true;
        for (auto& k : as3rt_object_keys(v)) {
            if (k.size() > 2 && k[0] == 'k' && k[1] == ':') continue;
            if (!first) out += ",";
            first = false;
            flashjson::quote(out,k); out += ":";
            jsonAppend(out, as3rt_get_prop(v, k), depth + 1);
        }
        out += "}";
        return;
    }
    out += "null";
}
uint64_t FlashApi::jsonStringifyHost(uint64_t, int argc, uint64_t* argv) {
    if (argc < 1) return as3rt_make_string("null");
    std::string out;
    jsonAppend(out, argv[0], 0);
    return as3rt_make_string(out);
}

// ---- flash.filesystem:File / FileStream（本地授权资源根目录内文件访问，支持 GameLoader 读取角色/地图 SWF） ----
std::string FlashApi::fsRootDir() {
    // 与 readLocalAsset 相同的授权根（3.4.4 完整资源优先）
    for (auto& r : assetRoots()) {
        std::string probe = r + "assets/config/map.xml";
        std::ifstream f(probe, std::ios::binary);
        if (f) return r;
    }
    return assetRoots().empty() ? std::string() : assetRoots()[0];
}
static uint64_t fsFileCtor(uint64_t self, int argc, uint64_t* argv) {
    if (as3rt_tag_of(self) == 7) {
        std::string p = argc > 0 ? as3rt_to_string(argv[0]) : "";
        as3rt_set_prop(self, "nativePath", as3rt_make_string(p));
        as3rt_set_prop(self, "url", as3rt_make_string("file:///" + p));
        size_t sl = p.find_last_of("/");
        as3rt_set_prop(self, "name", as3rt_make_string(sl == std::string::npos ? p : p.substr(sl + 1)));
    }
    return as3rt_undefined();
}
static uint64_t fsAppDirHost(uint64_t self, int, uint64_t*) {
    // static getter applicationDirectory → 返回 File 对象（指向本程序工作目录）
    uint64_t f = as3rt_new_object("File");
    as3rt_copy_class_methods(f,as3rt_domain_get_definition(0,"File"));
    std::string root = FlashApi::fsRootDir();
    uint64_t rootArg = as3rt_make_string(root);
    fsFileCtor(f, 1, &rootArg);
    as3rt_set_prop(self, "__appDir", f);
    return f;
}
static uint64_t fsResolvePathHost(uint64_t self, int argc, uint64_t* argv) {
    std::string base = as3rt_to_string(as3rt_get_prop(self, "nativePath"));
    std::string rel = argc > 0 ? as3rt_to_string(argv[0]) : "";
    std::string p = base;
    const char BS = (char)92;
    if (!p.empty() && p.back() != '/' && p.back() != BS) p += '/';
    p += rel;
    uint64_t f = as3rt_new_object("File");
    as3rt_copy_class_methods(f,as3rt_domain_get_definition(0,"File"));
    uint64_t arg = as3rt_make_string(p);
    fsFileCtor(f, 1, &arg);
    return f;
}
void flashApiWriteBytes(uint64_t obj,const uint8_t* p,size_t n,size_t off);
#include "flash_file_stream.inl"

static bool fileInfo(uint64_t self,WIN32_FILE_ATTRIBUTE_DATA& data) {
    auto path=as3rt_to_string(as3rt_get_prop(self,"nativePath"));
    if (auto imported=importedPath(path); !imported.empty())
        return GetFileAttributesExW(std::filesystem::u8path(imported).c_str(),GetFileExInfoStandard,&data)!=FALSE;
    path=stream_io::key(path);
    if (path.empty() || path.rfind("app-storage:/",0)==0) return false;
    path=FlashApi::fsRootDir()+path;
    return GetFileAttributesExW(std::filesystem::u8path(path).c_str(),GetFileExInfoStandard,&data)!=FALSE;
}
static uint64_t fsExistsHost(uint64_t self,int,uint64_t*) {
    if (stream_io::virtualFile(self)) return as3rt_boolv(true);
    WIN32_FILE_ATTRIBUTE_DATA data{};
    return as3rt_boolv(fileInfo(self,data));
}
static uint64_t fsSizeHost(uint64_t self,int,uint64_t*) {
    if (auto file=stream_io::virtualFile(self)) return as3rt_double(double(stream_io::length(file)));
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!fileInfo(self,data)) return as3rt_int(0);
    return as3rt_double(double((uint64_t(data.nFileSizeHigh)<<32)|data.nFileSizeLow));
}
static uint64_t fsModDateHost(uint64_t self,int,uint64_t*) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!fileInfo(self,data)) return as3rt_null();
    auto ft=data.ftLastWriteTime;
    int64_t time=(int64_t(ft.dwHighDateTime)<<32)|ft.dwLowDateTime;
    return as3rt_instance_new(as3rt_class_get("Date"),{as3rt_double(double(time/10000-11644473600000LL))});
}
extern "C" int32_t bvnrt_to_int(uint64_t);
template<int codec>
static uint64_t initEncoder(uint64_t self,int argc,uint64_t* args) {
    if (argc>(codec==2 ? 3 : 1)) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
        return as3rt_undefined();
    }
    if constexpr (codec==0) {
        as3rt_set_prop(self,"fastCompression",as3rt_boolv(argc && as3rt_to_bool(args[0])));
    } else {
        auto quality=argc ? uint32_t(bvnrt_to_int(args[0])) : (codec==2 ? 20u : 80u);
        as3rt_set_prop(self,codec==2 ? "quantization" : "quality",as3rt_pack(2,quality));
        if constexpr (codec==2) {
            auto space=argc<=1 ? as3rt_make_string("auto") :
                as3rt_tag_of(args[1])==4 || as3rt_tag_of(args[1])==5 ? as3rt_null() :
                as3rt_make_string(as3rt_to_string(args[1]));
            as3rt_set_prop(self,"colorSpace",space);
            as3rt_set_prop(self,"trimFlexBits",as3rt_pack(2,argc>2 ? uint32_t(bvnrt_to_int(args[2])) : 0));
        }
    }
    return as3rt_undefined();
}

// ---- 注册（在 flash_api extras 之后调用） ----
void flashApiInstallNet(uint64_t g) {
    auto existing = [&](const char* n) { return as3rt_class_get(n); };
    auto bind = [&](const char* plain, const char* pkg, uint64_t cls) {
        if (!cls) return;
        as3rt_set_prop(g, plain, cls);
        as3rt_set_prop(g, std::string(pkg) + ":" + plain, cls);
        as3rt_set_package_class(std::string(pkg) + "." + plain, cls);
    };
    // URLRequest
    uint64_t req = existing("URLRequest");
    if (as3rt_tag_of(req) != 10) req = as3rt_define_class("URLRequest", "Object", {});
    as3rt_class_set_ctor(req, as3rt_make_host_function("URLRequestCtor", FlashApi::urlRequestCtor));
    bind("URLRequest", "flash.net", req);
    // URLLoader（继承 EventDispatcher）
    uint64_t ul = existing("URLLoader");
    if (as3rt_tag_of(ul) != 10) ul = as3rt_define_class("URLLoader", "EventDispatcher", {});
    as3rt_class_set_ctor(ul, as3rt_make_host_function("URLLoaderCtor", FlashApi::urlLoaderCtor));
    as3rt_class_add_method(ul, "load", as3rt_make_host_function("urlLoaderLoad", FlashApi::urlLoaderLoad));
    as3rt_class_add_method(ul, "close", as3rt_make_host_function("urlLoaderClose", FlashApi::urlLoaderClose));
    bind("URLLoader", "flash.net", ul);
    // URLLoaderDataFormat 常量
    uint64_t udf = as3rt_define_class("URLLoaderDataFormat", "Object", {});
    as3rt_set_prop(udf, "TEXT", as3rt_make_string("text"));
    as3rt_set_prop(udf, "BINARY", as3rt_make_string("binary"));
    as3rt_set_prop(udf, "VARIABLES", as3rt_make_string("variables"));
    bind("URLLoaderDataFormat", "flash.net", udf);
    // URLRequestMethod
    uint64_t urm = as3rt_define_class("URLRequestMethod", "Object", {});
    as3rt_set_prop(urm, "GET", as3rt_make_string("GET"));
    as3rt_set_prop(urm, "POST", as3rt_make_string("POST"));
    bind("URLRequestMethod", "flash.net", urm);
    installResourceEvents(g);
    installUrlVariables(g);
    // XML / XMLList
    uint64_t xm = existing("XML");
    if (as3rt_tag_of(xm) != 10) xm = as3rt_define_class("XML", "Object", {});
    auto ns=existing("Namespace");
    if (as3rt_tag_of(ns)!=10) ns=as3rt_define_class("Namespace","Object",{});
    as3rt_class_set_ctor(ns,as3rt_make_host_function("NamespaceCtor",xmlNamespaceCtor));
    as3rt_class_add_method(ns,"toString",as3rt_make_host_function("toString",
        +[](uint64_t self,int,uint64_t*){return as3rt_get_own_prop(self,"uri");}));
    as3rt_set_prop(g,"Namespace",ns);
    as3rt_class_add_method(xm,"namespace",as3rt_make_host_function("namespace",xmlNamespace));
    as3rt_class_add_method(xm,"localName",as3rt_make_host_function("localName",
        +[](uint64_t self,int,uint64_t*){
            auto tag=as3rt_to_string(as3rt_get_own_prop(self,"tag"));
            return tag.empty() ? as3rt_null() : as3rt_make_string(tag.substr(tag.rfind(':')+1));
        }));
    as3rt_class_add_method(xm,"nodeKind",as3rt_make_host_function("nodeKind",
        +[](uint64_t self,int,uint64_t*){
            if (as3rt_to_bool(as3rt_get_own_prop(self,"__attribute"))) return as3rt_make_string("attribute");
            return as3rt_make_string(as3rt_to_bool(as3rt_get_own_prop(self,"tag")) ? "element" : "text");
        }));
    as3rt_class_set_ctor(xm, as3rt_make_host_function("XMLCtor", FlashApi::xmlCtorHost));
    as3rt_class_add_method(xm, "children", as3rt_make_host_function("xmlChildren", FlashApi::xmlChildren));
    as3rt_class_add_method(xm, "toString", as3rt_make_host_function("xmlToString", FlashApi::xmlToString));
    bind("XML", "XML", xm);
    as3rt_set_prop(g, "XML", xm);
    uint64_t xl = existing("XMLList");
    if (as3rt_tag_of(xl) != 10) xl = as3rt_define_class("XMLList", "Object", {});
    as3rt_class_set_ctor(xl, as3rt_make_host_function("XMLListCtor", xmlListCtor));
    as3rt_class_add_method(xm, "length", as3rt_make_host_function("length", xmlListLength));
    as3rt_class_add_method(xl, "children", as3rt_make_host_function("xmlChildren", FlashApi::xmlChildren));
    as3rt_class_add_method(xl, "length", as3rt_make_host_function("length", xmlListLength));
    as3rt_class_add_method(xl, "toString", as3rt_make_host_function("xmlToString", FlashApi::xmlToString));
    for (auto cls:{xm,xl}) {
        as3rt_class_add_method(cls,"descendants",as3rt_make_host_function("descendants",xmlDescendants));
        as3rt_class_add_method(cls,"attribute",as3rt_make_host_function("attribute",xmlAttribute));
        as3rt_class_add_method(cls,"attributes",as3rt_make_host_function("attributes",xmlAttributes));
        as3rt_class_add_method(cls,"toXMLString",as3rt_make_host_function("toXMLString",xmlAsMarkup));
        as3rt_class_add_method(cls,"hasSimpleContent",as3rt_make_host_function("hasSimpleContent",
            +[](uint64_t self,int,uint64_t*){ return as3rt_boolv(!isComplexXml(self)); }));
        as3rt_class_add_method(cls,"hasComplexContent",as3rt_make_host_function("hasComplexContent",
            +[](uint64_t self,int,uint64_t*){ return as3rt_boolv(isComplexXml(self)); }));
    }
    bind("XMLList", "XMLList", xl);
    as3rt_set_prop(g, "XMLList", xl);
    flashApiInstallAudio(g);
    // Same static API for the document and child ApplicationDomains.
    {
        uint64_t js = existing("JSON");
        if (as3rt_tag_of(js) != 10) js = as3rt_define_class("JSON", "Object", {});
        as3rt_set_prop(js,"parse",as3rt_make_host_function("JSON.parse",flashjson::Reader::parse));
        as3rt_class_add_method(js, "stringify", as3rt_make_host_function("JSONStringify", FlashApi::jsonStringifyHost));
        as3rt_set_prop(g, "JSON", js);
    }
    // flash.filesystem:File / FileStream
    {
        auto fr=existing("FileReference");
        if (as3rt_tag_of(fr)!=10) fr=as3rt_define_class("FileReference","EventDispatcher",{});
        bind("FileReference","flash.net",fr);
        uint64_t fl = existing("File");
        if (as3rt_tag_of(fl) != 10) fl = as3rt_define_class("File", "FileReference", {});
        as3rt_class_set_ctor(fl, as3rt_make_host_function("FileCtor", fsFileCtor));
        as3rt_class_add_getter(fl, "applicationDirectory", as3rt_make_host_function("FileAppDir", fsAppDirHost));
        as3rt_class_add_getter(fl,"applicationStorageDirectory",as3rt_make_host_function("FileStorage",stream_io::storageDirectory));
        as3rt_class_add_method(fl, "resolvePath", as3rt_make_host_function("FileResolvePath", fsResolvePathHost));
        as3rt_class_add_getter(fl, "exists", as3rt_make_host_function("FileExists", fsExistsHost));
        as3rt_class_add_getter(fl, "size", as3rt_make_host_function("FileSize", fsSizeHost));
        as3rt_class_add_getter(fl, "modificationDate", as3rt_make_host_function("FileModDate", fsModDateHost));
        bind("File", "flash.filesystem", fl);
        uint64_t fst = existing("FileStream");
        if (as3rt_tag_of(fst) != 10)
            fst = as3rt_define_class("FileStream", "EventDispatcher", {"IDataInput","IDataOutput"});
        stream_io::install(fst,std::make_index_sequence<std::size(stream_io::operations)>{});
        auto mode=existing("FileMode");
        if (as3rt_tag_of(mode)!=10) mode=as3rt_define_class("FileMode","Object",{});
        for (auto word:{"READ","WRITE","APPEND","UPDATE"}) {
            auto value=std::string(word);
            for (auto& c:value) c=char(c+'a'-'A');
            as3rt_set_prop(mode,word,as3rt_make_string(value));
            as3rt_class_read_only(mode,word);
        }
        bind("FileMode","flash.filesystem",mode);
        bind("FileStream", "flash.filesystem", fst);
    }
    // flash.filters
    {
        uint64_t bf = existing("BitmapFilter");
        if (as3rt_tag_of(bf) != 10) bf = as3rt_define_class("BitmapFilter", "Object", {});
        bind("BitmapFilter", "flash.filters", bf);
        auto clone=as3rt_make_host_function("BitmapFilterClone",cloneFilter);
        as3rt_class_add_method(bf,"clone",clone);
        for (int i=0;i<=RtFilter::Displacement;++i) {
            auto type=RtFilter::Type(i);
            auto name=filterClassName(type);
            auto c=existing(name);
            if (as3rt_tag_of(c)!=10) c=as3rt_define_class(name,"BitmapFilter",{});
            as3rt_class_set_ctor(c,as3rt_make_host_function(std::string(name)+"Ctor",FlashApi::filterCtorHost));
            as3rt_class_add_method(c,"clone",clone);
            installFilterAccessors(c,type);
            bind(name,"flash.filters",c);
        }
        auto modes=as3rt_define_class("DisplacementMapFilterMode","Object",{});
        for (auto p:{std::pair{"WRAP","wrap"},{"CLAMP","clamp"},{"IGNORE","ignore"},{"COLOR","color"}})
            as3rt_set_prop(modes,p.first,as3rt_make_string(p.second));
        bind("DisplacementMapFilterMode","flash.filters",modes);
        auto encoder=[&](const char* name,auto ctor) {
            auto cls=existing(name);
            if (as3rt_tag_of(cls)!=10) cls=as3rt_define_class(name,"Object",{});
            as3rt_class_set_ctor(cls,as3rt_make_host_function(name,ctor));
            bind(name,"flash.display",cls);
        };
        encoder("PNGEncoderOptions",initEncoder<0>);
        encoder("JPEGEncoderOptions",initEncoder<1>);
        encoder("JPEGXREncoderOptions",initEncoder<2>);
        auto channels=as3rt_define_class("BitmapDataChannel","Object",{});
        int channel=1;
        for (const char* key:{"RED","GREEN","BLUE","ALPHA"}) {
            as3rt_set_prop(channels,key,as3rt_int(channel));
            channel*=2;
        }
        bind("BitmapDataChannel","flash.display",channels);
        auto filterType=existing("BitmapFilterType");
        if (as3rt_tag_of(filterType)!=10) filterType=as3rt_define_class("BitmapFilterType","Object",{});
        as3rt_set_prop(filterType,"INNER",as3rt_make_string("inner"));
        as3rt_set_prop(filterType,"OUTER",as3rt_make_string("outer"));
        as3rt_set_prop(filterType,"FULL",as3rt_make_string("full"));
        bind("BitmapFilterType","flash.filters",filterType);
        auto getter=as3rt_make_host_function("displayFilters",getDisplayFilters);
        auto setter=as3rt_make_host_function("setDisplayFilters",+[](uint64_t obj,int argc,uint64_t* args) {
            auto* display=DisplayList::g_active;
            auto* node=display ? display->node(obj) : nullptr;
            if (node && argc) setDisplayFilters(*node,args[0]);
            return as3rt_undefined();
        });
        for (auto name:{"DisplayObject","Sprite","MovieClip","Loader","SimpleButton","Bitmap","TextField","Shape"}) {
            auto cls=existing(name);
            if (as3rt_tag_of(cls)==10) {
                as3rt_class_add_getter(cls,"filters",getter);
                as3rt_class_add_setter(cls,"filters",setter);
            }
        }
        auto quality = existing("BitmapFilterQuality");
        if (as3rt_tag_of(quality) != 10) quality = as3rt_define_class("BitmapFilterQuality","Object",{});
        as3rt_set_prop(quality,"LOW",as3rt_int(1));
        as3rt_set_prop(quality,"MEDIUM",as3rt_int(2));
        as3rt_set_prop(quality,"HIGH",as3rt_int(3));
        bind("BitmapFilterQuality","flash.filters",quality);
    }
    flashApiInstallDateTimeRegex();
}

} // namespace bvn
