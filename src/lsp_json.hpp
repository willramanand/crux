#pragma once
// Small bounded JSON value, parser and serializer for the language server.
// Every limit is enforced while parsing untrusted client input.
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux::lsp {
struct JsonLimits {
    size_t max_depth = 64;
    size_t max_string = size_t{8} * 1024 * 1024;
    size_t max_array = 100000;
    size_t max_members = 4096;
    size_t max_nodes = 1000000;
};
struct JsonError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
class Json {
  public:
    enum Kind { Null, Boolean, Number, String, Array, Object };

    Json() = default;
    static Json boolean(bool value);
    static Json number(int64_t value);
    static Json string(std::string value);
    static Json array();
    static Json object();

    Kind kind() const {
        return kind_;
    }
    bool is_null() const {
        return kind_ == Null;
    }
    bool is_string() const {
        return kind_ == String;
    }
    bool is_object() const {
        return kind_ == Object;
    }
    bool is_array() const {
        return kind_ == Array;
    }
    bool is_number() const {
        return kind_ == Number;
    }
    bool is_boolean() const {
        return kind_ == Boolean;
    }
    bool as_boolean() const {
        return kind_ == Boolean && boolean_;
    }
    // String payload, or the exact lexeme of a number.
    const std::string& text() const {
        return text_;
    }
    std::optional<int64_t> integer() const;
    const std::vector<Json>& items() const {
        return items_;
    }
    const std::vector<std::pair<std::string, Json>>& members() const {
        return members_;
    }
    const Json* get(std::string_view key) const;
    const std::string* string_at(std::string_view key) const;
    std::optional<int64_t> integer_at(std::string_view key) const;

    Json& set(std::string key, Json value);
    Json& push(Json value);
    std::string dump() const;
    void dump(std::string& out) const;

  private:
    friend class JsonParser;
    Kind kind_ = Null;
    bool boolean_ = false;
    std::string text_;
    std::vector<Json> items_;
    std::vector<std::pair<std::string, Json>> members_;
};
Json parse_json(std::string_view input, const JsonLimits& limits = {});
} // namespace crux::lsp
