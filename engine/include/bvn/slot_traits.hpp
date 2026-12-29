#pragma once
#include "bvn/json.hpp"
#include "bvn/as3_reflection.hpp"
#include "bvn/method_arity.hpp"
#include "bvn/swf_reader.hpp"

namespace bvn {

// Keep the ABC type separate from the default constant kind. A zero constant
// index means the type's implicit value, including null for object references.
struct SlotDef {
    std::string name, type;
    int slot=0, vkind=0;
    std::string str;
    double num=0;
};

struct FieldType {
    std::string type;
    bool publicVar;
};

struct ClassAttributes {
    int flags=-1,namespaceKind=0;
    // Legacy manifests flatten instance QNames and combine const and var.
    std::vector<std::pair<std::string,std::string>> nonPublic;
    std::vector<std::string> constants;
    // Same order as the var/const traits in this class, including statics.
    std::vector<FieldType> fields,staticFields;
    std::shared_ptr<ClassReflection> reflection;
};

// Methods that use a common MultinameL set share its namespace list.
struct DynamicScope {
    std::vector<size_t> methods;
    std::vector<std::string> namespaces;
};

class SlotTraits {
public:
    SlotTraits(const Json& manifest,const SwfModuleInfo& movie);
    SlotDef read(const Json& slot) const;
    static bool hasNoncanonicalText(const SwfModuleInfo& movie);
    const std::vector<MethodArity>& arities() const { return arities_; }
    ClassAttributes attributes(int index) const;
    const std::vector<DynamicScope>& scopes() const { return scopes_; }
    size_t scriptBlock(size_t index) const;
    // Some AS3 libraries contain compile-time API declarations with only
    // empty methods. Verify against the exact movie before linking a host API.
    bool isDeclaration(int index,const SwfModuleInfo& movie);
private:
    const Json& manifest_;
    // Old AOT files carry pool indices but no full type table. Read their
    // constant pools from the corresponding SHA-matched SWF once per movie.
    std::vector<uint8_t> types_;
    std::vector<MethodArity> arities_;
    std::vector<ClassAttributes> classes_;
    std::vector<DynamicScope> scopes_;
    std::vector<size_t> blocks_;
    bool checkedBodies_=false;
    std::vector<uint8_t> bodies_;
};

} // namespace bvn
