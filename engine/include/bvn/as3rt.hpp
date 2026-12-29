#pragma once
#include "as3_value.hpp"
#include "method_arity.hpp"
#include <tuple>
// 原生 AS3 运行时（C++）API。
// 值编码与 compiler/avm2/as3rt.py / llvm_codegen.py 完全一致（i64 tagged）。
// 由 llvmlite 编译出的 ELF 目标文件经 as3rt_load_aot 加载，直接调用本文件导出的 bvnrt_* 符号。
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bvn {

// Called only after a strict lexical lookup exhausted all AS3 scopes,
// globals and parent domains. Return a class atom or zero to decline.
// The scope array is valid only for the duration of this call.
using MissingClassResolver = uint64_t (*)(int domainId, const uint64_t* scope, int count);
void as3rt_domain_set_resolver(int domainId, const std::string& name, MissingClassResolver resolver);

using HostFn = std::function<uint64_t(uint64_t self, int argc, uint64_t* argv)>;
// Read or write a native field. Returning false continues ordinary AVM2
// lookup. Each display instance needs only one context and function pointer.
using NativeFields=bool (*)(void*,std::string_view,uint64_t&,bool);
// Only handled, deterministic field reads can be shared within a dispatch.
using StableFieldRead=bool (*)(std::string_view);
// A stable miss must be side-effect free and remain absent for the key
// across all receivers that share the same predicate. Default is dynamic.
void as3rt_native_fields(uint64_t obj,void* context,NativeFields fn,StableFieldRead stable=nullptr,
                         StableFieldRead stableMiss=nullptr);

// 初始化运行时（注册 bvnrt_* 导出表）。
void as3rt_startup();
// Application-wide runtime and per-movie compatibility are independent.
// The original desktop host runs AIR 3.4 unless a package specifies its DLL.
void as3rt_set_air_runtime(std::string_view version);
bool as3rt_legacy_air();
void as3rt_trace_method(uint64_t address,const std::string& owner,const std::string& member,
                        bool isStatic=false,int kind=0);
void as3rt_capture_error_frames(uint64_t error);
uint64_t as3rt_error_frames(uint64_t error);
void as3rt_finish_profile(int tick);
// 加载 AOT 目标文件（ELF64，llvmlite TargetMachine::emit_object 输出）。
bool as3rt_load_aot(const std::string& path, std::string* err);
// Only pass a previously validated, local compiler output. Linking and
// publishing function addresses must run on the owning VM thread.
bool as3rt_link_aot_image(const std::vector<uint8_t>& image,std::string* err);
// 按符号名取 AOT 函数地址（0 = 未找到）。
uint64_t as3rt_aot_func(const std::string& name);
// Register after linking the object and before binding methods or closures.
void as3rt_register_arities(const std::string& prefix, const std::vector<MethodArity>& methods,
                            int swfVersion=0);

// 对象/值操作
uint64_t as3rt_new_object(const std::string& cls);
uint64_t as3rt_new_array();
uint64_t as3rt_copy_frame_labels(const std::vector<uint64_t>& prototypes);
void as3rt_set_label_query(uint64_t getter,uint64_t (*query)(uint64_t,const std::string&));
void as3rt_share_host_methods(uint64_t obj,uint64_t source);
void as3rt_array_push(uint64_t arr, uint64_t v);
void as3rt_set_prop(uint64_t obj, const std::string& name, uint64_t val);
uint64_t as3rt_get_prop(uint64_t obj, const std::string& name);
// Equivalent to as3rt_to_number(as3rt_get_prop(obj, name)). Reuse the
// AVM2 member cache for frequent host reads of public numeric traits.
double as3rt_get_number_prop(uint64_t obj, const char* name);
// Plain system instances only. The caller falls back to named fields
// for subclasses, aliases, hooks and non-numeric values.
bool as3rt_read_rectangle(uint64_t obj,double& x,double& y,double& w,double& h);
bool as3rt_write_rectangle(uint64_t obj,double x,double y,double w,double h);
bool as3rt_read_point(uint64_t obj,double& x,double& y);
bool as3rt_write_point(uint64_t obj,double x,double y);
// Test an AVM2 binding or dynamic key without evaluating a script getter.
bool as3rt_has_own_prop(uint64_t obj, const std::string& name);
bool as3rt_property_is_enumerable(uint64_t obj, const std::string& name);
uint64_t as3rt_call_has_own(uint64_t obj,int argc,uint64_t* argv);
uint64_t as3rt_call_is_enumerable(uint64_t obj,int argc,uint64_t* argv);
uint64_t as3rt_call_set_enumerable(uint64_t obj,int argc,uint64_t* argv);
bool as3rt_is_sealed(uint64_t obj);
// Untagged host classes do not have an ABC dynamic trait table.
bool as3rt_has_dynamic_traits(uint64_t obj);
void as3rt_set_class_attributes(uint64_t cls,int flags,int namespaceKind);
void as3rt_register_scope(const std::string& prefix,const std::vector<size_t>& methods,
                          const std::vector<std::string>& namespaces);
void as3rt_set_member_access(uint64_t cls,const std::vector<std::pair<std::string,std::string>>& nonPublic,
                             const std::vector<std::string>& constants);
uint64_t as3rt_get_own_prop(uint64_t obj, const std::string& name);
// Native attachments belong to a receiver, outside the AS3 property space.
// They are visited by tracing and released with their owner. Undefined clears.
uint64_t as3rt_host_data(uint64_t obj, const std::string& key);
void as3rt_set_host_data(uint64_t obj, const std::string& key, uint64_t value);
uint64_t as3rt_get_slot_prop(uint64_t obj, const std::string& name);
// 原版启动链/Flash API：把已有对象设为指定类实例、复制类方法链、调用构造器
std::vector<std::pair<std::string,std::string>> as3rt_describe_variables(uint64_t obj,bool statics);
std::vector<std::string> as3rt_class_instance_var_names(uint64_t obj);
void as3rt_set_public_vars(uint64_t clsAtom, std::vector<std::string> names);
void as3rt_set_slot_type(uint64_t clsAtom,const std::string& name,const std::string& type,
                         bool isStatic,bool publicVar);
void as3rt_set_numeric_slot(uint64_t clsAtom, const std::string& name, const std::string& type);
void as3rt_set_package_class(const std::string& qname, uint64_t clsAtom);
std::string as3rt_class_qname(uint64_t clsAtom);
std::vector<std::string> as3rt_global_keys();
void as3rt_raise_error(const std::string& qname, const std::string& msg);
uint64_t as3rt_define_aot_class(int domainId, const std::string& qname, const std::string& superName,
                                const std::vector<std::string>& interfaces,
                                const std::vector<std::tuple<std::string,int,uint64_t>>& traits,
                                const std::vector<std::tuple<std::string,int,uint64_t>>& staticTraits,
                                const std::vector<std::tuple<std::string,int,int,std::string,double>>& slots,
                                const std::vector<std::tuple<std::string,int,int,std::string,double>>& staticSlots,
                                int abcIndex, int classIndex);
std::string as3rt_object_class_name(uint64_t v);
uint64_t as3rt_dict_get(uint64_t obj, uint64_t key);
void as3rt_dict_set(uint64_t obj, uint64_t key, uint64_t val);
std::vector<uint64_t> as3rt_dictionary_keys(uint64_t dict);
void as3rt_dictionary_weak(uint64_t dict,bool weak);
bool as3rt_dictionary_is_weak(uint64_t dict);
void as3rt_clear_weak_keys(const std::vector<uint8_t>& objects,const std::vector<uint8_t>& arrays,
                          const std::vector<uint8_t>& functions);
// A vector's element class is kept by identity, including user-defined types.
bool as3rt_vector_element(uint64_t array,uint64_t& element);
uint64_t as3rt_vector_class(uint64_t element);
// Host-only synchronous access to a validated Vector.<uint> prefix. The
// callback may only read/write uint atoms. Never retain the pointer, resize
// the vector or call back into AS3 while the storage is borrowed.
bool as3rt_with_uint_vector(uint64_t vector,size_t count,const std::function<void(uint64_t*)>& visit);
std::vector<std::string> as3rt_array_named_keys(uint64_t array);
void as3rt_set_object_class(uint64_t obj, const std::string& cls);
void as3rt_copy_class_methods(uint64_t obj, uint64_t clsAtom);
uint64_t as3rt_call_ctor(uint64_t obj, uint64_t clsAtom, int argc, uint64_t* argv);
void as3rt_set_method(uint64_t obj, const std::string& name, uint64_t fnAtom);
void as3rt_set_prop_hook(uint64_t obj, const std::string& name, void (*hook)(void*, uint64_t), void* user);
void as3rt_set_prop_coercion(uint64_t obj, const std::string& name, uint64_t (*hook)(void*, uint64_t), void* user);
void as3rt_clear_prop_hooks(uint64_t obj);
std::vector<std::string> as3rt_object_keys(uint64_t v);

// 注册 AOT 方法：traits = [(方法名, method_index)]，函数符号名 = prefix + "m" + index
void as3rt_bind_aot_methods(uint64_t obj, const std::string& cls, const std::string& prefix,
                            const std::vector<std::pair<std::string, int>>& traits);

// 函数/方法调用
uint64_t as3rt_aot_call(uint64_t fnAtom, uint64_t self, int argc, uint64_t* argv);
// Only valid within one uninterrupted dispatch phase, with the same Event,
// receiver and arguments. The first invocation must actually run.
bool as3rt_observe_listener(uint64_t fnAtom, uint64_t self, uint64_t event);
bool as3rt_same_observation(uint64_t observed, uint64_t candidate);
uint64_t as3rt_call_method(uint64_t obj, const std::string& name, const std::vector<uint64_t>& args);
bool as3rt_has_method(uint64_t obj, const std::string& name);
// Linker inspection only. No instance allocation, cinit or getter invocation.
bool as3rt_class_has_trait(uint64_t cls, const std::string& name);
uint64_t as3rt_get_bound_method(uint64_t obj, const std::string& name);
uint64_t as3rt_make_host_method(uint64_t obj, const std::string& name, uint64_t (*fn)(uint64_t, int, uint64_t*), bool pureRead=false);
uint64_t as3rt_make_host_function(const std::string& name, uint64_t (*fn)(uint64_t, int, uint64_t*), bool pureRead=false);
using HostForwarder = uint64_t (*)(uint64_t original,uint64_t self,int count,uint64_t* args);
uint64_t as3rt_forward_method(const std::string& name,uint64_t original,HostForwarder handler);

// 值辅助（0=double,1=int,2=uint,3=bool,4=null,5=undefined,6=string,7=object,8=function,9=array）
inline uint64_t as3rt_string_atom_at(uint64_t v) { return v; }
uint64_t as3rt_make_string(const std::string& s);
uint64_t as3rt_make_string_utf16(std::u16string_view units);
std::string as3rt_to_string(uint64_t v);
double as3rt_to_number(uint64_t v);
// Script-visible conversion invokes valueOf/toString and can throw.
extern "C" double bvnrt_to_number(uint64_t v);
double as3rt_parse_int(uint64_t value,uint64_t radix);
double as3rt_parse_float(uint64_t value);
int as3rt_to_bool(uint64_t v);
int as3rt_tag(uint64_t v);
uint64_t as3rt_object_payload(uint64_t v);
void as3rt_release();

// 解析常量包装（与 runtime 的 pack 相同，供 Host 使用）
// ---- 模块/类 bootstrap（AOT manifest 驱动） ----
// 定义一个类（返回 class atom），并注册 ctor、实例方法、slots、静态方法（方法 atom 由调用者创建）
uint64_t as3rt_define_class(const std::string& qname, const std::string& superName,
                            const std::vector<std::string>& interfaces);
enum class As3Field { ReadOnly, Boolean, Int, UInt, Number };
void as3rt_class_field(uint64_t cls,const std::string& name,As3Field kind);
// Store the backing field directly during host construction or event dispatch.
void as3rt_init_field(uint64_t self,const std::string& name,uint64_t value);
// Applies only to the class object, never to an instance or a namesake in another domain.
void as3rt_class_read_only(uint64_t cls,const std::string& name);
void as3rt_class_set_ctor(uint64_t clsAtom, uint64_t ctorFnAtom);
void as3rt_class_add_method(uint64_t clsAtom, const std::string& name, uint64_t fnAtom);
void as3rt_class_add_getter(uint64_t clsAtom, const std::string& name, uint64_t fnAtom);
void as3rt_class_add_setter(uint64_t clsAtom, const std::string& name, uint64_t fnAtom);
void as3rt_class_add_slot(uint64_t clsAtom, const std::string& name, int slotId);
void as3rt_class_add_static_slot(uint64_t clsAtom, const std::string& name, int slotId, int vkind, const std::string& strVal, double numVal);
// Linking a type and making its script visible to AS3 are distinct.
// One ABC script may create multiple classes in a specific order.
void as3rt_defer_script(uint64_t init,uint64_t global,
                        const std::vector<std::pair<uint64_t,uint64_t>>& classes);
uint64_t as3rt_materialize_definition(uint64_t atom);
uint64_t as3rt_class_get(const std::string& qname);
void as3rt_bind_class_index(int abcIndex, int classIndex, uint64_t clsAtom);
uint64_t as3rt_class_register(const std::string& qname, const std::string& superName);
uint64_t as3rt_instance_new(uint64_t clsAtom, const std::vector<uint64_t>& args);
uint64_t as3rt_aot_fn_atom(uint64_t addr, const std::string& name);
// 构造挂钩（Host 的 FlashApi 注册）：AS3 `new cls()` 时若该类绑定了 SWF 符号时间轴，由宿主创建带显示节点的对象
typedef uint64_t (*As3ConstructHook)(uint64_t clsAtom, int argc, uint64_t* argv);
void as3rt_set_construct_hook(As3ConstructHook hook);
uint64_t as3rt_class_atom_value(uint64_t clsAtomOrInstance); // 取类对象（T_CLASS）
uint64_t as3rt_get_global_object();
void as3rt_set_global(const std::string& name, uint64_t val);
void as3rt_export_function(const std::string& package,const std::string& name,uint64_t function);
int as3rt_exception_pending();
uint64_t as3rt_exception_take();
bool as3rt_class_has_definition(const std::string& qname);
uint64_t as3rt_null();
uint64_t as3rt_undefined();
std::string as3rt_describe_error(uint64_t v);
int as3rt_live_object_count();
int as3rt_live_string_count();
int as3rt_live_function_count();
int as3rt_live_array_count();
int as3rt_live_domain_count();

// ---- 多域 / ApplicationDomain（Module Manager 使用） ----
// 新建域（parent<0 为独立域；>=0 时父域作为查找委托）；返回域 id。
int as3rt_domain_new(int parent);
int as3rt_system_domain();
void as3rt_domain_enter(int domainId);
void as3rt_domain_leave();
int as3rt_domain_current();
int as3rt_domain_parent(int domainId);
// Import an earlier method name for a specific host class in one caller domain.
// Old declaration-only libraries can expose an untyped public field over
// a typed host slot. The declaration belongs to the importing domain only.
bool as3rt_link_controller_type(uint64_t local,uint64_t host,
                                 const std::vector<std::string>& required,
                                 const std::vector<std::string>& additions);
void as3rt_domain_import_wildcard(int domainId,uint64_t host,const std::string& field);
void as3rt_domain_alias_method(int domainId,uint64_t host,const std::string& from,const std::string& to);
bool as3rt_domain_initialized(int domainId);
// ActionScript reflection resolves whole package names. Internal linker helpers
// also support unqualified bytecode names and remain separate.
uint64_t as3rt_public_definition(int domainId,const std::string& qname);
// Exact public class identity for linking without invoking script initializers.
uint64_t as3rt_domain_exported_class(int domainId,const std::string& qname);
std::string as3rt_qualified_name(uint64_t value,bool superClass=false);
uint64_t as3rt_domain_get_definition(int domainId, const std::string& qname);
bool as3rt_domain_has_definition(int domainId, const std::string& qname);
uint64_t as3rt_domain_define_class(int domainId, const std::string& qname, const std::string& superName,
                                   const std::vector<std::string>& interfaces);
void as3rt_domain_add_class_method(int domainId, const std::string& qname, const std::string& name, uint64_t fnAtom);
void as3rt_domain_set_class_ctor(int domainId, const std::string& qname, uint64_t ctorFnAtom);
void as3rt_domain_add_class_slot(int domainId, const std::string& qname, const std::string& name, int slotId);
void as3rt_domain_add_class_slot_default(int domainId, const std::string& qname, int slotId, int vkind, const std::string& strVal, double numVal);
void as3rt_domain_bind_class_index(int domainId, int abcIndex, int classIndex, uint64_t clsAtom);
uint64_t as3rt_domain_get_global(int domainId);
void as3rt_domain_set_global(int domainId, const std::string& name, uint64_t val);
uint64_t as3rt_domain_get_global_prop(int domainId, const std::string& name);
void as3rt_domain_clear(int domainId);
std::vector<std::string> as3rt_domain_class_names(int domainId);

} // namespace bvn
