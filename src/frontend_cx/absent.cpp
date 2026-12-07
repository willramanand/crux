// cruxc0 and CRUX_FRONTEND_CX=OFF: no Crux frontend linked (bridge.hpp).
#include "crux.hpp"
#include "frontend_cx/bridge.hpp"

namespace crux::frontend_cx {
bool linked() {
    return false;
}
void start(Source& source, const std::string& /*crash_report*/, bool /*json*/) {
    // The driver refuses --frontend=crux before this (E0005); kept as a backstop.
    source.fail("E0005", "this cruxc was built without the Crux frontend (CRUX_FRONTEND_CX=OFF)",
                {0, 0});
}
void install_lexer() {}
void install_parser() {}
void install_resolver() {}
void install_checker() {}
void install_borrow_checker() {}
bool can_potentially_rehydrate_standalone(const Program& /*program*/) {
    return false;
}
void install_ast_cache_codec() {}
} // namespace crux::frontend_cx
