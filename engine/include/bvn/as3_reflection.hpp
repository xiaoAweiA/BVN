#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace bvn {
// Reflection consumes declarations, never executing the corresponding
// methods. Types remain qualified ABC names until the owning domain is known.
struct ReflectionMetadata {
    std::string name;
    std::vector<std::pair<std::string,std::string>> args;
};
struct ReflectionMember {
    enum Kind { Constant, Method, Getter, Setter, Constructor };
    Kind kind;
    std::string name,type;
    std::vector<std::string> parameters;
    size_t required=0;
    std::vector<ReflectionMetadata> metadata;
};
struct ClassReflection {
    std::vector<ReflectionMember> instance,statics;
};
struct TypeReflection {
    struct Member {
        ReflectionMember declaration;
        std::string owner;
        bool readWrite=false;
    };
    std::vector<Member> instance,statics;
    std::vector<std::string> bases,interfaces;
    bool dynamic=false,finalType=false;
};
void as3rt_register_reflection(uint64_t cls,std::shared_ptr<const ClassReflection> description);
TypeReflection as3rt_reflect(uint64_t value);
} // namespace bvn
