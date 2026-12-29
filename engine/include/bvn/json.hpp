#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace bvn {

// 极简 JSON 值，只用于读取转换后的角色包与配置。
// 对象保持插入顺序（用 vector 存键值对）便于调试输出。
struct Json {
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    std::string string;
    std::vector<Json> array;
    std::vector<std::pair<std::string, Json>> object;

    static Json makeNull() { return Json(); }
    static Json makeBool(bool v) { Json j; j.type = Type::Bool; j.boolean = v; return j; }
    static Json makeNumber(double v) { Json j; j.type = Type::Number; j.number = v; return j; }
    static Json makeString(std::string v) { Json j; j.type = Type::String; j.string = std::move(v); return j; }
    static Json makeArray() { Json j; j.type = Type::Array; return j; }
    static Json makeObject() { Json j; j.type = Type::Object; return j; }

    bool isNull() const { return type == Type::Null; }
    bool isNumber() const { return type == Type::Number; }
    bool isString() const { return type == Type::String; }
    bool isArray() const { return type == Type::Array; }
    bool isObject() const { return type == Type::Object; }
    bool isBool() const { return type == Type::Bool; }

    bool has(const std::string& key) const;
    const Json& at(const std::string& key) const;
    Json& operator[](const std::string& key);

    // 带默认值的宽松读取，字段缺失或类型不符时返回 dft。
    double num(const std::string& key, double dft = 0.0) const;
    bool flag(const std::string& key, bool dft = false) const;
    std::string str(const std::string& key, const std::string& dft = std::string()) const;
    const std::vector<Json>& items() const { return array; }

    void push(Json v) { array.push_back(std::move(v)); }
    void set(const std::string& key, Json v);

    std::string dump(int indent = -1) const;
};

// 解析失败时抛出 std::runtime_error。
Json parseJson(const std::string& text);
// Parse a top-level object only through the requested fields. The remainder
// can be absent (for metadata probes using a short file prefix).
Json parseJsonThrough(const std::string& text, const char* first, const char* second);
std::string readTextFile(const std::string& path);

} // namespace bvn
