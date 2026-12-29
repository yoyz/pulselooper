#include "json.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace pl {
namespace json {

namespace {

class Parser {
public:
    explicit Parser(const std::string& text) : text_(text) {}

    bool parseRoot(Value& out, std::string& error) {
        skipWs();
        if (!parseValue(out, error)) return false;
        skipWs();
        if (pos_ != text_.size()) {
            error = "trailing characters after JSON value";
            return false;
        }
        return true;
    }

private:
    const std::string& text_;
    std::size_t pos_ = 0;
    int depth_ = 0;

    static constexpr int kMaxDepth = 64;

    void skipWs() {
        while (pos_ < text_.size() &&
               std::isspace(static_cast<unsigned char>(text_[pos_]))) {
            ++pos_;
        }
    }

    bool fail(std::string& error, const std::string& msg) {
        error = msg + " at offset " + std::to_string(pos_);
        return false;
    }

    bool parseValue(Value& out, std::string& error) {
        if (++depth_ > kMaxDepth) {
            return fail(error, "JSON nesting too deep");
        }
        skipWs();
        if (pos_ >= text_.size()) return fail(error, "unexpected end of input");
        const char c = text_[pos_];
        bool ok;
        if (c == '{') ok = parseObject(out, error);
        else if (c == '[') ok = parseArray(out, error);
        else if (c == '"') {
            out = Value::makeString("");
            ok = parseString(out.string, error);
        } else if (c == 't' && text_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out = Value::makeBool(true);
            ok = true;
        } else if (c == 'f' && text_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out = Value::makeBool(false);
            ok = true;
        } else if (c == 'n' && text_.compare(pos_, 4, "null") == 0) {
            pos_ += 4;
            out = Value::makeNull();
            ok = true;
        } else {
            ok = parseNumber(out, error);
        }
        --depth_;
        return ok;
    }

    bool parseObject(Value& out, std::string& error) {
        ++pos_; // '{'
        out = Value::makeObject();
        skipWs();
        if (pos_ < text_.size() && text_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            skipWs();
            if (pos_ >= text_.size() || text_[pos_] != '"') {
                return fail(error, "expected object key");
            }
            std::string key;
            if (!parseString(key, error)) return false;
            skipWs();
            if (pos_ >= text_.size() || text_[pos_] != ':') {
                return fail(error, "expected ':' after object key");
            }
            ++pos_;
            Value val;
            if (!parseValue(val, error)) return false;
            out.object[std::move(key)] = std::move(val);
            skipWs();
            if (pos_ >= text_.size()) return fail(error, "unterminated object");
            if (text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (text_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return fail(error, "expected ',' or '}' in object");
        }
    }

    bool parseArray(Value& out, std::string& error) {
        ++pos_; // '['
        out = Value::makeArray();
        skipWs();
        if (pos_ < text_.size() && text_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            Value val;
            if (!parseValue(val, error)) return false;
            out.array.push_back(std::move(val));
            skipWs();
            if (pos_ >= text_.size()) return fail(error, "unterminated array");
            if (text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (text_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return fail(error, "expected ',' or ']' in array");
        }
    }

    bool parseString(std::string& out, std::string& error) {
        if (pos_ >= text_.size() || text_[pos_] != '"') {
            return fail(error, "expected string");
        }
        ++pos_;
        out.clear();
        while (pos_ < text_.size()) {
            const char c = text_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= text_.size()) return fail(error, "bad escape");
                const char esc = text_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (pos_ + 4 > text_.size()) {
                            return fail(error, "bad unicode escape");
                        }
                        unsigned int cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            const char h = text_[pos_++];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= static_cast<unsigned int>(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(h - 'A' + 10);
                            else return fail(error, "bad unicode escape");
                        }
                        // Basic UTF-8 encoding (BMP code points only).
                        if (cp < 0x80) {
                            out.push_back(static_cast<char>(cp));
                        } else if (cp < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default: return fail(error, "unknown escape");
                }
            } else {
                out.push_back(c);
            }
        }
        return fail(error, "unterminated string");
    }

    bool parseNumber(Value& out, std::string& error) {
        const std::size_t start = pos_;
        if (pos_ < text_.size() && text_[pos_] == '-') ++pos_;
        if (pos_ >= text_.size() || !std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
            return fail(error, "invalid number");
        }
        while (pos_ < text_.size() &&
               std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
            ++pos_;
        }
        if (pos_ < text_.size() && text_[pos_] == '.') {
            ++pos_;
            while (pos_ < text_.size() &&
                   std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
                ++pos_;
            }
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
                ++pos_;
            }
            while (pos_ < text_.size() &&
                   std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
                ++pos_;
            }
        }
        const std::string token = text_.substr(start, pos_ - start);
        char* end = nullptr;
        const double value = std::strtod(token.c_str(), &end);
        if (!end || *end != '\0' || !std::isfinite(value)) {
            return fail(error, "invalid number");
        }
        out = Value::makeNumber(value);
        return true;
    }
};

void escapeString(const std::string& in, std::string& out) {
    out.push_back('"');
    for (unsigned char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}

void serializeValue(const Value& v, std::string& out, int indent, int level) {
    auto newlineIndent = [&](int lvl) {
        if (indent <= 0) return;
        out.push_back('\n');
        out.append(static_cast<std::size_t>(indent * lvl), ' ');
    };

    switch (v.type) {
        case Value::Type::Null: out += "null"; break;
        case Value::Type::Bool: out += v.boolean ? "true" : "false"; break;
        case Value::Type::Number: {
            char buf[64];
            if (std::floor(v.number) == v.number &&
                std::abs(v.number) < 1e15) {
                std::snprintf(buf, sizeof(buf), "%.0f", v.number);
            } else {
                std::snprintf(buf, sizeof(buf), "%.12g", v.number);
            }
            out += buf;
            break;
        }
        case Value::Type::String: escapeString(v.string, out); break;
        case Value::Type::Array: {
            out.push_back('[');
            for (std::size_t i = 0; i < v.array.size(); ++i) {
                if (i > 0) out.push_back(',');
                newlineIndent(level + 1);
                serializeValue(v.array[i], out, indent, level + 1);
            }
            if (!v.array.empty()) newlineIndent(level);
            out.push_back(']');
            break;
        }
        case Value::Type::Object: {
            out.push_back('{');
            bool first = true;
            for (const auto& kv : v.object) {
                if (!first) out.push_back(',');
                first = false;
                newlineIndent(level + 1);
                escapeString(kv.first, out);
                out.push_back(':');
                if (indent > 0) out.push_back(' ');
                serializeValue(kv.second, out, indent, level + 1);
            }
            if (!v.object.empty()) newlineIndent(level);
            out.push_back('}');
            break;
        }
    }
}

} // namespace

bool parse(const std::string& text, Value& out, std::string& error) {
    Parser parser(text);
    return parser.parseRoot(out, error);
}

std::string serialize(const Value& value, int indent) {
    std::string out;
    serializeValue(value, out, indent, 0);
    if (indent > 0) out.push_back('\n');
    return out;
}

std::string serializeNested(const Value& value, int indent, int level) {
    std::string out;
    serializeValue(value, out, indent, level);
    return out;
}

} // namespace json
} // namespace pl
