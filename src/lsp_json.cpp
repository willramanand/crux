#include "lsp_json.hpp"

#include "utf8.h"

#include <array>
#include <charconv>

namespace crux::lsp {
Json Json::boolean(bool value) {
    Json result;
    result.kind_ = Boolean;
    result.boolean_ = value;
    return result;
}
Json Json::number(int64_t value) {
    Json result;
    result.kind_ = Number;
    result.text_ = std::to_string(value);
    return result;
}
Json Json::string(std::string value) {
    Json result;
    result.kind_ = String;
    result.text_ = std::move(value);
    return result;
}
Json Json::array() {
    Json result;
    result.kind_ = Array;
    return result;
}
Json Json::object() {
    Json result;
    result.kind_ = Object;
    return result;
}
std::optional<int64_t> Json::integer() const {
    if (kind_ != Number) {
        return {};
    }
    int64_t value = 0;
    const auto* end = text_.data() + text_.size();
    auto [at, error] = std::from_chars(text_.data(), end, value);
    if (error != std::errc{} || at != end) {
        return {};
    }
    return value;
}
const Json* Json::get(std::string_view key) const {
    if (kind_ != Object) {
        return nullptr;
    }
    for (const auto& [name, value] : members_) {
        if (name == key) {
            return &value;
        }
    }
    return nullptr;
}
const std::string* Json::string_at(std::string_view key) const {
    const auto* value = get(key);
    return value && value->kind_ == String ? &value->text_ : nullptr;
}
std::optional<int64_t> Json::integer_at(std::string_view key) const {
    const auto* value = get(key);
    return value ? value->integer() : std::nullopt;
}
Json& Json::set(std::string key, Json value) {
    for (auto& [name, existing] : members_) {
        if (name == key) {
            existing = std::move(value);
            return *this;
        }
    }
    members_.emplace_back(std::move(key), std::move(value));
    return *this;
}
Json& Json::push(Json value) {
    items_.push_back(std::move(value));
    return *this;
}
namespace {
void dump_string(std::string& out, const std::string& value) {
    static constexpr std::array<char, 16> hex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                 '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    out += '"';
    for (char raw : value) {
        const auto c = static_cast<unsigned char>(raw);
        if (c == '"') {
            out += "\\\"";
        } else if (c == '\\') {
            out += "\\\\";
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20) {
            out += "\\u00";
            out += hex[c >> 4U];
            out += hex[c & 0xfU];
        } else {
            out += raw;
        }
    }
    out += '"';
}
} // namespace
void Json::dump(std::string& out) const {
    switch (kind_) {
    case Null:
        out += "null";
        break;
    case Boolean:
        out += boolean_ ? "true" : "false";
        break;
    case Number:
        out += text_;
        break;
    case String:
        dump_string(out, text_);
        break;
    case Array:
        out += '[';
        for (size_t i = 0; i < items_.size(); ++i) {
            if (i) {
                out += ',';
            }
            items_[i].dump(out);
        }
        out += ']';
        break;
    case Object:
        out += '{';
        for (size_t i = 0; i < members_.size(); ++i) {
            if (i) {
                out += ',';
            }
            dump_string(out, members_[i].first);
            out += ':';
            members_[i].second.dump(out);
        }
        out += '}';
        break;
    }
}
std::string Json::dump() const {
    std::string out;
    dump(out);
    return out;
}

class JsonParser {
    std::string_view input;
    const JsonLimits& limits;
    size_t at = 0, nodes = 0;

    [[noreturn]] void fail(const std::string& message) const {
        throw JsonError(message + " at byte " + std::to_string(at));
    }
    void space() {
        while (at < input.size() &&
               (input[at] == ' ' || input[at] == '\t' || input[at] == '\n' || input[at] == '\r')) {
            ++at;
        }
    }
    bool literal(std::string_view word) {
        if (input.substr(at, word.size()) == word) {
            at += word.size();
            return true;
        }
        return false;
    }
    uint32_t hex4() {
        if (at + 4 > input.size()) {
            fail("truncated unicode escape");
        }
        uint32_t value = 0;
        for (size_t i = 0; i < 4; ++i) {
            const char c = input[at++];
            uint32_t digit = 0;
            if (c >= '0' && c <= '9') {
                digit = static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                digit = static_cast<uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                digit = static_cast<uint32_t>(c - 'A' + 10);
            } else {
                fail("invalid unicode escape");
            }
            value = value * 16 + digit;
        }
        return value;
    }
    std::string string_value() {
        ++at; // opening quote
        std::string result;
        while (true) {
            if (at >= input.size()) {
                fail("unterminated string");
            }
            const char c = input[at];
            if (c == '"') {
                ++at;
                break;
            }
            if (static_cast<unsigned char>(c) < 0x20) {
                fail("control character in string");
            }
            if (c != '\\') {
                result += c;
                ++at;
            } else {
                ++at;
                if (at >= input.size()) {
                    fail("unterminated escape");
                }
                const char e = input[at++];
                switch (e) {
                case '"':
                case '\\':
                case '/':
                    result += e;
                    break;
                case 'b':
                    result += '\b';
                    break;
                case 'f':
                    result += '\f';
                    break;
                case 'n':
                    result += '\n';
                    break;
                case 'r':
                    result += '\r';
                    break;
                case 't':
                    result += '\t';
                    break;
                case 'u': {
                    uint32_t point = hex4();
                    if (point >= 0xd800 && point <= 0xdbff) {
                        if (!literal("\\u")) {
                            fail("unpaired surrogate escape");
                        }
                        const uint32_t low = hex4();
                        if (low < 0xdc00 || low > 0xdfff) {
                            fail("unpaired surrogate escape");
                        }
                        point = 0x10000 + ((point - 0xd800) << 10U) + (low - 0xdc00);
                    } else if (point >= 0xdc00 && point <= 0xdfff) {
                        fail("unpaired surrogate escape");
                    }
                    std::array<unsigned char, 4> encoded{};
                    const auto width = crux_utf8_encode(point, encoded.data());
                    result.append(reinterpret_cast<const char*>(encoded.data()), width);
                    break;
                }
                default:
                    fail("invalid escape");
                }
            }
            if (result.size() > limits.max_string) {
                fail("string exceeds " + std::to_string(limits.max_string) + " bytes");
            }
        }
        return result;
    }
    void number_value(Json& value) {
        const auto start = at;
        if (at < input.size() && input[at] == '-') {
            ++at;
        }
        auto digits = [&] {
            const auto first = at;
            while (at < input.size() && input[at] >= '0' && input[at] <= '9') {
                ++at;
            }
            return at - first;
        };
        const auto integral_start = at;
        const auto integral = digits();
        if (integral == 0 || (integral > 1 && input[integral_start] == '0')) {
            fail("invalid number");
        }
        if (at < input.size() && input[at] == '.') {
            ++at;
            if (digits() == 0) {
                fail("invalid number");
            }
        }
        if (at < input.size() && (input[at] == 'e' || input[at] == 'E')) {
            ++at;
            if (at < input.size() && (input[at] == '+' || input[at] == '-')) {
                ++at;
            }
            if (digits() == 0) {
                fail("invalid number");
            }
        }
        if (at - start > 64) {
            fail("number lexeme exceeds 64 bytes");
        }
        value.kind_ = Json::Number;
        value.text_ = std::string(input.substr(start, at - start));
    }
    void node(Json& value, size_t depth) {
        if (++nodes > limits.max_nodes) {
            fail("JSON value count exceeds " + std::to_string(limits.max_nodes));
        }
        if (depth > limits.max_depth) {
            fail("JSON nesting exceeds depth " + std::to_string(limits.max_depth));
        }
        space();
        if (at >= input.size()) {
            fail("unexpected end of JSON");
        }
        const char c = input[at];
        if (c == '{') {
            ++at;
            value.kind_ = Json::Object;
            space();
            if (at < input.size() && input[at] == '}') {
                ++at;
                return;
            }
            while (true) {
                space();
                if (at >= input.size() || input[at] != '"') {
                    fail("expected object key");
                }
                auto key = string_value();
                space();
                if (at >= input.size() || input[at] != ':') {
                    fail("expected ':'");
                }
                ++at;
                if (value.members_.size() >= limits.max_members) {
                    fail("object exceeds " + std::to_string(limits.max_members) + " members");
                }
                value.members_.emplace_back(std::move(key), Json{});
                node(value.members_.back().second, depth + 1);
                space();
                if (at < input.size() && input[at] == ',') {
                    ++at;
                    continue;
                }
                if (at < input.size() && input[at] == '}') {
                    ++at;
                    return;
                }
                fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            ++at;
            value.kind_ = Json::Array;
            space();
            if (at < input.size() && input[at] == ']') {
                ++at;
                return;
            }
            while (true) {
                if (value.items_.size() >= limits.max_array) {
                    fail("array exceeds " + std::to_string(limits.max_array) + " elements");
                }
                value.items_.emplace_back();
                node(value.items_.back(), depth + 1);
                space();
                if (at < input.size() && input[at] == ',') {
                    ++at;
                    continue;
                }
                if (at < input.size() && input[at] == ']') {
                    ++at;
                    return;
                }
                fail("expected ',' or ']'");
            }
        }
        if (c == '"') {
            value.kind_ = Json::String;
            value.text_ = string_value();
            return;
        }
        if (literal("true")) {
            value.kind_ = Json::Boolean;
            value.boolean_ = true;
            return;
        }
        if (literal("false")) {
            value.kind_ = Json::Boolean;
            return;
        }
        if (literal("null")) {
            return;
        }
        number_value(value);
    }

  public:
    JsonParser(std::string_view input, const JsonLimits& limits) : input(input), limits(limits) {}
    Json run() {
        const auto validation = crux_utf8_validate(
            reinterpret_cast<const unsigned char*>(input.data()), input.size());
        if (!validation.valid) {
            at = validation.error_offset;
            fail("JSON text is not valid UTF-8");
        }
        Json result;
        node(result, 1);
        space();
        if (at != input.size()) {
            fail("trailing data after JSON value");
        }
        return result;
    }
};
Json parse_json(std::string_view input, const JsonLimits& limits) {
    return JsonParser(input, limits).run();
}
} // namespace crux::lsp
