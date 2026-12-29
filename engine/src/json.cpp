#include "bvn/json.hpp"

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <limits>
#include <stdexcept>

namespace bvn {

static const Json kNullJson;

bool Json::has(const std::string& key) const {
    if (type != Type::Object) return false;
    for (const auto& kv : object) {
        if (kv.first == key) return true;
    }
    return false;
}

const Json& Json::at(const std::string& key) const {
    static const Json nullJson;
    if (type != Type::Object) return nullJson;
    for (const auto& kv : object) {
        if (kv.first == key) return kv.second;
    }
    return nullJson;
}

Json& Json::operator[](const std::string& key) {
    if (type != Type::Object) {
        type = Type::Object;
        object.clear();
    }
    for (auto& kv : object) {
        if (kv.first == key) return kv.second;
    }
    object.emplace_back(key, Json());
    return object.back().second;
}

double Json::num(const std::string& key, double dft) const {
    const Json& v = at(key);
    return v.type == Type::Number ? v.number : dft;
}

bool Json::flag(const std::string& key, bool dft) const {
    const Json& v = at(key);
    return v.type == Type::Bool ? v.boolean : dft;
}

std::string Json::str(const std::string& key, const std::string& dft) const {
    const Json& v = at(key);
    return v.type == Type::String ? v.string : dft;
}

void Json::set(const std::string& key, Json v) { (*this)[key] = std::move(v); }

static void dumpString(std::ostream& os, const std::string& s) {
    os << '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': os << "\\\""; break;
            case '\\': os << "\\\\"; break;
            case '\b': os << "\\b"; break;
            case '\f': os << "\\f"; break;
            case '\n': os << "\\n"; break;
            case '\r': os << "\\r"; break;
            case '\t': os << "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    os << buf;
                } else {
                    os << static_cast<char>(c);
                }
        }
    }
    os << '"';
}

static void dumpValue(std::ostream& os, const Json& v, int indent, int level) {
    auto newline = [&](int lv) {
        if (indent >= 0) {
            os << '\n';
            for (int i = 0; i < lv * indent; ++i) os << ' ';
        }
    };
    switch (v.type) {
        case Json::Type::Null: os << "null"; break;
        case Json::Type::Bool: os << (v.boolean ? "true" : "false"); break;
        case Json::Type::Number: {
            if (std::isfinite(v.number) && v.number == std::floor(v.number) && std::fabs(v.number) < 1e15) {
                os << static_cast<long long>(v.number);
            } else {
                os << v.number;
            }
            break;
        }
        case Json::Type::String: dumpString(os, v.string); break;
        case Json::Type::Array: {
            if (v.array.empty()) { os << "[]"; break; }
            os << '[';
            for (size_t i = 0; i < v.array.size(); ++i) {
                if (i) os << ',';
                newline(level + 1);
                dumpValue(os, v.array[i], indent, level + 1);
            }
            newline(level);
            os << ']';
            break;
        }
        case Json::Type::Object: {
            if (v.object.empty()) { os << "{}"; break; }
            os << '{';
            for (size_t i = 0; i < v.object.size(); ++i) {
                if (i) os << ',';
                newline(level + 1);
                dumpString(os, v.object[i].first);
                os << (indent >= 0 ? ": " : ":");
                dumpValue(os, v.object[i].second, indent, level + 1);
            }
            newline(level);
            os << '}';
            break;
        }
    }
}

std::string Json::dump(int indent) const {
    std::ostringstream os;
    dumpValue(os, *this, indent, 0);
    return os.str();
}

namespace {

struct Parser {
    const std::string& s;
    size_t p = 0;

    explicit Parser(const std::string& text) : s(text) {}

    [[noreturn]] void fail(const std::string& msg) {
        throw std::runtime_error("json parse error at " + std::to_string(p) + ": " + msg);
    }

    void skipWs() {
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) ++p;
    }

    char peek() {
        skipWs();
        if (p >= s.size()) fail("unexpected end");
        return s[p];
    }

    void expect(char c) {
        if (peek() != c) fail(std::string("expected ") + c);
        ++p;
    }

    std::string parseString() {
        expect('"');
        std::string out;
        while (p < s.size()) {
            char c = s[p++];
            if (c == '"') return out;
            if (c == '\\') {
                if (p >= s.size()) fail("bad escape");
                char e = s[p++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (p + 4 > s.size()) fail("bad \\u escape");
                        unsigned code = std::stoul(s.substr(p, 4), nullptr, 16);
                        p += 4;
                        // UTF-8 编码（BMP 级别即可，代理对按原样保留）
                        if (code < 0x80) {
                            out.push_back(static_cast<char>(code));
                        } else if (code < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | (code >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                        }
                        break;
                    }
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        fail("unterminated string");
    }

    Json parseValue(const char* first = nullptr, const char* second = nullptr) {
        char c = peek();
        if (c == '{') {
            ++p;
            Json obj = Json::makeObject();
            skipWs();
            if (p < s.size() && s[p] == '}') { ++p; return obj; }
            while (true) {
                skipWs();
                std::string key = parseString();
                expect(':');
                obj[key] = parseValue();
                if (first && (key == first || key == second) && obj.has(first) && obj.has(second))
                    return obj;
                skipWs();
                if (p >= s.size()) fail("unterminated object");
                if (s[p] == ',') { ++p; continue; }
                if (s[p] == '}') { ++p; break; }
                fail("expected , or }");
            }
            return obj;
        }
        if (c == '[') {
            ++p;
            Json arr = Json::makeArray();
            skipWs();
            if (p < s.size() && s[p] == ']') { ++p; return arr; }
            while (true) {
                arr.push(parseValue());
                skipWs();
                if (p >= s.size()) fail("unterminated array");
                if (s[p] == ',') { ++p; continue; }
                if (s[p] == ']') { ++p; break; }
                fail("expected , or ]");
            }
            return arr;
        }
        if (c == '"') return Json::makeString(parseString());
        if (c == 't' && s.compare(p, 4, "true") == 0) { p += 4; return Json::makeBool(true); }
        if (c == 'f' && s.compare(p, 5, "false") == 0) { p += 5; return Json::makeBool(false); }
        if (c == 'n' && s.compare(p, 4, "null") == 0) { p += 4; return Json::makeNull(); }
        // 容错：Python json 允许 NaN/Infinity（非标准），遇到时按数值接受
        if (s.compare(p, 3, "NaN") == 0) { p += 3; return Json::makeNumber(std::numeric_limits<double>::quiet_NaN()); }
        if (s.compare(p, 8, "Infinity") == 0) { p += 8; return Json::makeNumber(std::numeric_limits<double>::infinity()); }
        if (s.compare(p, 9, "-Infinity") == 0) { p += 9; return Json::makeNumber(-std::numeric_limits<double>::infinity()); }
        // 数字
        size_t start = p;
        if (s[p] == '-') ++p;
        while (p < s.size() && (std::isdigit(static_cast<unsigned char>(s[p])) || s[p] == '.' || s[p] == 'e' || s[p] == 'E' || s[p] == '+' || s[p] == '-')) ++p;
        if (p == start) fail("unexpected token");
        double v = std::strtod(s.substr(start, p - start).c_str(), nullptr);
        return Json::makeNumber(v);
    }
};

} // namespace

Json parseJson(const std::string& text) {
    Parser parser(text);
    Json v = parser.parseValue();
    parser.skipWs();
    return v;
}

Json parseJsonThrough(const std::string& text, const char* first, const char* second) {
    return Parser(text).parseValue(first, second);
}

std::string readTextFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open file: " + path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace bvn
