#pragma once

#include <map>
#include <string>
#include <vector>

namespace pl {
namespace json {

// Minimal JSON DOM used for session files, no external dependency.
struct Value {
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    std::string string;
    std::vector<Value> array;
    std::map<std::string, Value> object;

    static Value makeNull() { return Value(); }
    static Value makeBool(bool b) {
        Value v;
        v.type = Type::Bool;
        v.boolean = b;
        return v;
    }
    static Value makeNumber(double n) {
        Value v;
        v.type = Type::Number;
        v.number = n;
        return v;
    }
    static Value makeString(std::string s) {
        Value v;
        v.type = Type::String;
        v.string = std::move(s);
        return v;
    }
    static Value makeArray() {
        Value v;
        v.type = Type::Array;
        return v;
    }
    static Value makeObject() {
        Value v;
        v.type = Type::Object;
        return v;
    }

    bool isObject() const { return type == Type::Object; }
    bool isArray() const { return type == Type::Array; }

    const Value* get(const std::string& key) const {
        if (type != Type::Object) return nullptr;
        auto it = object.find(key);
        return it == object.end() ? nullptr : &it->second;
    }

    // Typed getters with defaults, tolerant of slightly off types.
    double getNumber(const std::string& key, double def) const {
        const Value* v = get(key);
        return (v && v->type == Type::Number) ? v->number : def;
    }
    int getInt(const std::string& key, int def) const {
        return static_cast<int>(getNumber(key, static_cast<double>(def)));
    }
    bool getBool(const std::string& key, bool def) const {
        const Value* v = get(key);
        return (v && v->type == Type::Bool) ? v->boolean : def;
    }
    std::string getString(const std::string& key, const std::string& def) const {
        const Value* v = get(key);
        return (v && v->type == Type::String) ? v->string : def;
    }
};

bool parse(const std::string& text, Value& out, std::string& error);
std::string serialize(const Value& value, int indent = 2);
// Serialize a value as it would appear nested at `level` indentation levels
// (no leading indentation on the first line, no trailing newline).
std::string serializeNested(const Value& value, int indent, int level);

} // namespace json
} // namespace pl
