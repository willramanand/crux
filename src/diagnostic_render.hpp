#pragma once

#include "crux.hpp"

#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux {

// Like display_type, but name inferred closure and async types by their source
// when explaining a generic bound, including inside composites.
std::string display_bound_type(const Program& program, const Type& type);

bool valid_color_value(std::string_view value);
bool valid_diagnostic_style(std::string_view value);

bool stdout_terminal();
bool enable_terminal_vt(bool for_stdout);

bool resolve_color(std::string_view flag, bool json, bool for_stdout = false);
bool resolve_rich_style(std::string_view style_flag, std::string_view color_flag, bool json);

void set_diagnostic_color(bool enabled);
bool diagnostic_color();
void set_diagnostic_style(bool rich);
bool diagnostic_rich();

struct AnsiPalette {
    std::string_view reset;
    std::string_view bold;
    std::string_view red_bold;
    std::string_view yellow_bold;
    std::string_view blue_bold;
    std::string_view cyan_bold;
    std::string_view green_bold;
};

AnsiPalette ansi_palette(bool color);

void render_diagnostics_human(const Source& primary_source,
                              const std::vector<std::pair<const Diagnostic*, const char*>>& all,
                              std::ostream& err, bool color, bool rich);

std::string sha256_hex(std::string_view data);

} // namespace crux
