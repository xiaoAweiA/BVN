// 多 SWF 模块管理器（P0 #2）：
//   - 目录驱动 ModuleDescriptor（id/path/kind/domain/dependencies/hasAot）
//   - 读取真实 SWF（FWS/CWS/ZWS）核对文件哈希；AOT manifest + ELF obj 绑定类/方法/槽
//   - ApplicationDomain 策略：UI 共享域（parent=0，ResUtils 用 currentDomain）；人物/地图独立域（parent=-1）
//   - getDefinition / hasDefinition；脚本初始化全局对象；加载屏障（全部依赖 ready 后才回调完成）
//   - 错误传播（依赖失败 → 依赖它的模块失败，回调 onError 带原因）
//   - 同路径 SWF 重新发布检测：按文件 SHA-256 判断，内容变化则卸载旧域内容并重新加载
//   - 卸载：清空域类表/全局，标记 unloaded
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "bvn/as3rt.hpp"
#include "bvn/json.hpp"
#include "bvn/swf_reader.hpp"

namespace bvn {

enum class ModuleKind { UI, Fighter, Map, Core, Other };

struct ModuleDescriptor {
    std::string id;
    std::string swfPath;        // 源 SWF 路径（相对工程根或绝对路径）
    std::string aotJsonPath;    // AOT manifest（可选；无 AOT 时仅做 SWF 资源模块）
    std::string aotObjPath;     // AOT ELF 对象（可选）
    ModuleKind kind = ModuleKind::Other;
    bool sharedDomain = false;  // true: 使用共享 UI 域（父域=0）；false: 独立域（parent=-1）
    std::vector<std::string> dependencies;  // 依赖的模块 id（必须全部加载成功）
};

struct ModuleState {
    ModuleDescriptor desc;
    std::string swfSha256;
    int domainId = -1;
    int parentDomainId = -1;
    bool loaded = false;
    bool failed = false;
    std::string error;
    SwfModuleInfo swfInfo;
    std::vector<std::string> classNames;   // 来自 AOT manifest（可 getDefinition 的类）
};

class ModuleManager {
public:
    // 注册一个模块描述（不加载）。返回 false：id 重复或路径非法。
    bool addModule(const ModuleDescriptor& d, std::string* err = nullptr);

    // 依赖解析 + 按拓扑序加载所有依赖（若某依赖失败，依赖它的模块标记 failed 并传播错误）。
    // 回调 onReady(moduleId) 在该模块及其依赖全部完成后触发；onError(moduleId, error) 在失败时触发。
    bool loadAll(std::function<void(const std::string&)> onReady = nullptr,
                 std::function<void(const std::string&, const std::string&)> onError = nullptr,
                 std::string* err = nullptr);

    // 加载单个模块（自动先加载其依赖；循环依赖报错）。
    bool load(const std::string& id, std::string* err = nullptr);

    // 卸载模块（清空其独立域的类与全局；共享域只移除其类定义）。
    bool unload(const std::string& id, std::string* err = nullptr);

    // 重新检查磁盘文件：若 SWF 哈希变化则卸载并重新加载该模块（及依赖它的已加载模块）。
    bool refreshChanged(std::vector<std::string>* reloaded = nullptr, std::string* err = nullptr);

    // Flash 风格查询（按模块域解析，遵循父域委托）。
    bool hasDefinition(const std::string& moduleId, const std::string& qname) const;
    uint64_t getDefinition(const std::string& moduleId, const std::string& qname) const;
    int domainOf(const std::string& moduleId) const;

    const ModuleState* state(const std::string& id) const;
    std::vector<std::string> moduleIds() const;
    int sharedUiDomain() const { return sharedUiDomain_; }

    // 从目录读取 modules.json（数组，每项字段同 ModuleDescriptor）
    bool loadDescriptorsFromJson(const std::string& jsonPath, std::string* err = nullptr);

    // 加载期间使用的 AOT 清单/ELF 缓存所在目录（默认 "data/aot"）
    std::string aotDir = "data/aot";

    // 调试/审计：加载日志
    std::vector<std::string> log;

private:
    bool loadModuleInternal(ModuleState& st, std::string* err);
    bool ensureDeps(const std::string& id, std::set<std::string>& visiting, std::vector<std::string>& order,
                    std::function<void(const std::string&, const std::string&)>* onError, std::string* err);
    std::string absPath(const std::string& p) const;

    std::map<std::string, ModuleState> modules_;
    int sharedUiDomain_ = -1;
    std::set<std::string> loading_;   // 正在加载（循环检测）
};

} // namespace bvn
