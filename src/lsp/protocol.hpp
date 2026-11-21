#pragma once
// Protocol helpers.
#include "transport.hpp"

namespace crux::lsp {
Json error_response(const Json& id, int code, const std::string& message);
Json result_response(const Json& id, Json result);
Json notification(const std::string& method, Json params);
void show_message(int type, const std::string& message);
enum : int {
    ParseError = -32700,
    InvalidRequest = -32600,
    MethodNotFound = -32601,
    InvalidParams = -32602,
    ServerNotInitialized = -32002,
    RequestCancelled = -32800,
    RequestFailed = -32803,
};
const std::string* target_setting(const Json* settings);
// `crux.testing: true` (flat or nested): enables the test-only requests (D216).
bool testing_setting(const Json* settings);
} // namespace crux::lsp
