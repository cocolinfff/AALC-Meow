// AALC-Android — tiny zero-dependency JSON reader/writer (see json_lite.hpp).

#include "aalc/json_lite.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>

namespace aalc::jsonlite {
namespace {

void appendUtf8(std::string& out, uint32_t code_point) {
    if (code_point < 0x80) {
        out.push_back(static_cast<char>(code_point));
    } else if (code_point < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (code_point >> 6)));
        out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else if (code_point < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (code_point >> 12)));
        out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
        out.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    }
}

/// Recursive-descent parser. Depth-limited so a hostile manifest cannot blow
/// the stack of the privileged daemon.
class Parser {
public:
    Parser(std::string_view text, std::string* error)
        : text_(text), error_(error) {}

    [[nodiscard]] bool parseDocument(Value& out) {
        skipSpace();
        if (!parseValue(out, 0)) return false;
        skipSpace();
        if (pos_ != text_.size()) return fail("trailing characters after root value");
        return true;
    }

private:
    static constexpr int kMaxDepth = 32;

    bool fail(const char* what) {
        if (error_ != nullptr) {
            *error_ = std::string(what) + " at offset " + std::to_string(pos_);
        }
        return false;
    }

    void skipSpace() {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    [[nodiscard]] bool eof() const { return pos_ >= text_.size(); }

    [[nodiscard]] char peek() const { return pos_ < text_.size() ? text_[pos_] : '\0'; }

    bool expect(char c) {
        if (peek() != c) return fail("unexpected character");
        ++pos_;
        return true;
    }

    bool parseValue(Value& out, int depth) {
        if (depth > kMaxDepth) return fail("nesting too deep");
        if (eof()) return fail("unexpected end of input");

        switch (peek()) {
            case '{': return parseObject(out, depth);
            case '[': return parseArray(out, depth);
            case '"': {
                std::string s;
                if (!parseString(s)) return false;
                out = Value::makeString(std::move(s));
                return true;
            }
            case 't':
                if (text_.substr(pos_, 4) != "true") return fail("invalid literal");
                pos_ += 4;
                out = Value::makeBool(true);
                return true;
            case 'f':
                if (text_.substr(pos_, 5) != "false") return fail("invalid literal");
                pos_ += 5;
                out = Value::makeBool(false);
                return true;
            case 'n':
                if (text_.substr(pos_, 4) != "null") return fail("invalid literal");
                pos_ += 4;
                out = Value::makeNull();
                return true;
            default:
                return parseNumber(out);
        }
    }

    bool parseObject(Value& out, int depth) {
        out = Value();
        if (!expect('{')) return false;
        skipSpace();
        if (peek() == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            skipSpace();
            std::string key;
            if (peek() != '"') return fail("object key must be a string");
            if (!parseString(key)) return false;
            skipSpace();
            if (!expect(':')) return false;
            skipSpace();
            Value item;
            if (!parseValue(item, depth + 1)) return false;
            out.set(std::move(key), std::move(item));
            skipSpace();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == '}') {
                ++pos_;
                return true;
            }
            return fail("expected ',' or '}' in object");
        }
    }

    bool parseArray(Value& out, int depth) {
        out = Value();
        if (!expect('[')) return false;
        skipSpace();
        if (peek() == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            skipSpace();
            Value item;
            if (!parseValue(item, depth + 1)) return false;
            out.push(std::move(item));
            skipSpace();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == ']') {
                ++pos_;
                return true;
            }
            return fail("expected ',' or ']' in array");
        }
    }

    bool parseString(std::string& out) {
        if (!expect('"')) return false;
        out.clear();
        while (!eof()) {
            const char c = text_[pos_++];
            if (c == '"') return true;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (eof()) return fail("unterminated escape");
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
                    if (pos_ + 4 > text_.size()) return fail("truncated \\u escape");
                    uint32_t cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        const char h = text_[pos_++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') {
                            cp |= static_cast<uint32_t>(h - '0');
                        } else if (h >= 'a' && h <= 'f') {
                            cp |= static_cast<uint32_t>(h - 'a' + 10);
                        } else if (h >= 'A' && h <= 'F') {
                            cp |= static_cast<uint32_t>(h - 'A' + 10);
                        } else {
                            return fail("invalid \\u escape");
                        }
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default:
                    return fail("unknown escape");
            }
        }
        return fail("unterminated string");
    }

    bool parseNumber(Value& out) {
        const std::size_t start = pos_;
        if (peek() == '-' || peek() == '+') ++pos_;
        bool digits = false;
        while (!eof()) {
            const char c = text_[pos_];
            if ((c >= '0' && c <= '9')) {
                digits = true;
                ++pos_;
            } else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
                ++pos_;
            } else {
                break;
            }
        }
        if (!digits) {
            pos_ = start;
            return fail("expected a JSON value");
        }
        // strtod needs a NUL-terminated buffer; the manifest is tiny so the copy
        // is not worth optimising away.
        const std::string token(text_.substr(start, pos_ - start));
        char* end = nullptr;
        const double value = std::strtod(token.c_str(), &end);
        if (end == nullptr || static_cast<std::size_t>(end - token.c_str()) != token.size()) {
            pos_ = start;
            return fail("malformed number");
        }
        out = Value::makeNumber(value);
        return true;
    }

    std::string_view text_;
    std::string* error_;
    std::size_t pos_ = 0;
};

}  // namespace

// ---------------------------------------------------------------------------
// Value
// ---------------------------------------------------------------------------

Value Value::makeBool(bool v) {
    Value out;
    out.type_ = Type::Bool;
    out.bool_ = v;
    return out;
}

Value Value::makeNumber(double v) {
    Value out;
    out.type_ = Type::Number;
    out.number_ = v;
    return out;
}

Value Value::makeString(std::string v) {
    Value out;
    out.type_ = Type::String;
    out.string_ = std::move(v);
    return out;
}

bool Value::asBool(bool fallback) const {
    if (type_ == Type::Bool) return bool_;
    if (type_ == Type::Number) return number_ != 0.0;
    return fallback;
}

double Value::asNumber(double fallback) const {
    if (type_ == Type::Number) return number_;
    if (type_ == Type::Bool) return bool_ ? 1.0 : 0.0;
    if (type_ == Type::String) {
        char* end = nullptr;
        const double parsed = std::strtod(string_.c_str(), &end);
        if (end != nullptr && end != string_.c_str() &&
            static_cast<std::size_t>(end - string_.c_str()) == string_.size()) {
            return parsed;
        }
    }
    return fallback;
}

std::string_view Value::asString(std::string_view fallback) const {
    if (type_ == Type::String) return string_;
    return fallback;
}

std::size_t Value::size() const noexcept {
    if (type_ == Type::Array) return array_.size();
    if (type_ == Type::Object) return object_keys_.size();
    return 0;
}

std::size_t Value::elementCount() const noexcept { return size(); }

const Value& Value::at(std::size_t index) const {
    if (type_ == Type::Array && index < array_.size()) return array_[index];
    if (type_ == Type::Object && index < object_values_.size()) {
        return object_values_[index];
    }
    return nullValue();
}

std::string_view Value::keyAt(std::size_t index) const {
    if (type_ == Type::Object && index < object_keys_.size()) {
        return object_keys_[index];
    }
    return {};
}

const Value* Value::find(std::string_view key) const {
    if (type_ != Type::Object) return nullptr;
    for (std::size_t i = 0; i < object_keys_.size(); ++i) {
        if (object_keys_[i] == key) return &object_values_[i];
    }
    return nullptr;
}

const Value* Value::findAny(std::initializer_list<std::string_view> keys) const {
    for (const std::string_view key : keys) {
        if (const Value* hit = find(key)) return hit;
    }
    return nullptr;
}

std::vector<double> Value::asNumberArray() const {
    std::vector<double> out;
    if (type_ != Type::Array) return out;
    out.reserve(array_.size());
    for (const Value& item : array_) {
        out.push_back(item.asNumber(0.0));
    }
    return out;
}

void Value::push(Value v) {
    if (type_ != Type::Array) {
        type_ = Type::Array;
        array_.clear();
        string_.clear();
        object_keys_.clear();
        object_values_.clear();
    }
    array_.push_back(std::move(v));
}

void Value::set(std::string key, Value v) {
    if (type_ != Type::Object) {
        type_ = Type::Object;
        object_keys_.clear();
        object_values_.clear();
        array_.clear();
        string_.clear();
    }
    for (std::size_t i = 0; i < object_keys_.size(); ++i) {
        if (object_keys_[i] == key) {
            object_values_[i] = std::move(v);
            return;
        }
    }
    object_keys_.push_back(std::move(key));
    object_values_.push_back(std::move(v));
}

const Value& Value::nullValue() noexcept {
    static const Value kNull;
    return kNull;
}

// ---------------------------------------------------------------------------
// Free functions
// ---------------------------------------------------------------------------

Value parse(std::string_view text, std::string* error) {
    if (error != nullptr) error->clear();
    Value out;
    Parser parser(text, error);
    if (!parser.parseDocument(out)) {
        return Value();
    }
    return out;
}

std::string readFile(const std::string& path, std::string* error) {
    if (error != nullptr) error->clear();
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        if (error != nullptr) *error = "cannot open " + path;
        return {};
    }
    std::string data;
    char buffer[4096];
    while (true) {
        const std::size_t read = std::fread(buffer, 1, sizeof(buffer), file);
        if (read == 0) break;
        data.append(buffer, read);
    }
    std::fclose(file);
    return data;
}

std::string quote(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 2);
    out.push_back('"');
    for (const char c : value) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char escape[7];
                    std::snprintf(escape, sizeof(escape), "\\u%04x",
                                  static_cast<unsigned>(c));
                    out += escape;
                } else {
                    out.push_back(c);
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

std::string number(double value, int precision) {
    if (!std::isfinite(value)) return "0";
    const int clamp_precision = precision < 0 ? 0 : (precision > 9 ? 9 : precision);
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.*f", clamp_precision, value);
    std::string out(buffer);
    // Trim trailing zeros but keep at least one integer digit.
    if (out.find('.') != std::string::npos) {
        while (!out.empty() && out.back() == '0') out.pop_back();
        if (!out.empty() && out.back() == '.') out.pop_back();
    }
    if (out.empty() || out == "-0") out = "0";
    return out;
}

std::string member(std::string_view key, std::string_view raw_value) {
    return quote(key) + ":" + std::string(raw_value);
}

}  // namespace aalc::jsonlite
