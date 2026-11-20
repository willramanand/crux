// Protocol helpers.
#include "protocol.hpp"

namespace crux::lsp {
Json error_response(const Json& id, int code, const std::string& message) {
    return Json::object()
        .set("jsonrpc", Json::string("2.0"))
        .set("id", id)
        .set("error",
             Json::object().set("code", Json::number(code)).set("message", Json::string(message)));
}
Json result_response(const Json& id, Json result) {
    return Json::object()
        .set("jsonrpc", Json::string("2.0"))
        .set("id", id)
        .set("result", std::move(result));
}
Json notification(const std::string& method, Json params) {
    return Json::object()
        .set("jsonrpc", Json::string("2.0"))
        .set("method", Json::string(method))
        .set("params", std::move(params));
}
void show_message(int type, const std::string& message) {
    send(notification(
        "window/showMessage",
        Json::object().set("type", Json::number(type)).set("message", Json::string(message))));
}
const std::string* target_setting(const Json* settings) {
    if (!settings || !settings->is_object()) {
        return nullptr;
    }
    if (const auto* flat = settings->string_at("crux.target")) {
        return flat;
    }
    if (const auto* crux = settings->get("crux"); crux && crux->is_object()) {
        return crux->string_at("target");
    }
    return settings->string_at("target");
}
bool testing_setting(const Json* settings) {
    if (!settings || !settings->is_object()) {
        return false;
    }
    if (const auto* flat = settings->get("crux.testing")) {
        return flat->as_boolean();
    }
    const auto* crux = settings->get("crux");
    const auto* nested = crux && crux->is_object() ? crux->get("testing") : nullptr;
    return nested && nested->as_boolean();
}
} // namespace crux::lsp
