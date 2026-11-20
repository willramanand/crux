#pragma once
// Text positions (compiler spans are UTF-8 bytes; LSP positions use the negotiated
// encoding), paths and URIs.
#include "common.hpp"

namespace crux::lsp {
size_t sequence_length(unsigned char lead);
class LineIndex {
    const std::string& text;
    std::vector<size_t> starts{0};

  public:
    explicit LineIndex(const std::string& source) : text(source) {
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\r') {
                if (i + 1 < text.size() && text[i + 1] == '\n') {
                    ++i;
                }
                starts.push_back(i + 1);
            } else if (text[i] == '\n') {
                starts.push_back(i + 1);
            }
        }
    }
    size_t line_of(size_t byte) const {
        return static_cast<size_t>(std::upper_bound(starts.begin(), starts.end(), byte) -
                                   starts.begin() - 1);
    }
    size_t line_start(size_t line) const {
        return starts[line];
    }
    size_t content_end(size_t line) const {
        auto end = line + 1 < starts.size() ? starts[line + 1] : text.size();
        if (end > starts[line] && text[end - 1] == '\n') {
            --end;
        }
        if (end > starts[line] && text[end - 1] == '\r') {
            --end;
        }
        return end;
    }
    Json position(size_t byte, bool utf8) const {
        byte = std::min(byte, text.size());
        const auto line = static_cast<size_t>(std::upper_bound(starts.begin(), starts.end(), byte) -
                                              starts.begin() - 1);
        const auto end = std::min(byte, content_end(line));
        size_t units = 0;
        for (size_t at = starts[line]; at < end;) {
            const auto width = sequence_length(static_cast<unsigned char>(text[at]));
            units += utf8 ? width : (width == 4 ? 2 : 1);
            at += width;
        }
        return Json::object()
            .set("line", Json::number(static_cast<int64_t>(line)))
            .set("character", Json::number(static_cast<int64_t>(units)));
    }
    Json range(Span span, bool utf8) const {
        return Json::object()
            .set("start", position(span.start, utf8))
            .set("end", position(std::max(span.start, span.end), utf8));
    }
    // Clamps past-the-end lines/characters and rounds positions inside a scalar down.
    size_t offset(int64_t line, int64_t character, bool utf8) const {
        if (line < 0) {
            return 0;
        }
        if (static_cast<uint64_t>(line) >= starts.size()) {
            return text.size();
        }
        const auto row = static_cast<size_t>(line);
        auto at = starts[row];
        const auto end = content_end(row);
        int64_t units = 0;
        while (at < end) {
            const auto width = sequence_length(static_cast<unsigned char>(text[at]));
            const int64_t step = utf8 ? static_cast<int64_t>(width) : (width == 4 ? 2 : 1);
            if (units + step > character) {
                break;
            }
            units += step;
            at += width;
        }
        return at;
    }
    std::optional<size_t> offset(const Json* position, bool utf8) const {
        if (!position || !position->is_object()) {
            return {};
        }
        const auto line = position->integer_at("line");
        const auto character = position->integer_at("character");
        if (!line || !character) {
            return {};
        }
        return offset(*line, *character, utf8);
    }
};
std::string lower_ascii(std::string text);
std::string from_u8(const std::u8string& text);
// Display name for syntax-only work (symbols, formatting); never used to locate files.
std::string display_path(const fs::path& path);
std::string path_key(const fs::path& path);
std::optional<fs::path> uri_path(const std::string& uri);
std::string path_uri(const fs::path& path);
} // namespace crux::lsp
