// Transport: stdin framing (reader thread) and stdout / stderr output.
#include "transport.hpp"

#include "positions.hpp"

namespace crux::lsp {
namespace {
size_t read_input(char* buffer, size_t size) {
#ifdef _WIN32
    const int count = _read(0, buffer, static_cast<unsigned>(size));
#else
    const auto count = ::read(0, buffer, size);
#endif
    return count > 0 ? static_cast<size_t>(count) : 0;
}
std::string trim(const std::string& text) {
    const auto first = text.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}
// Returns the body length declared by one header section, or an error message.
std::variant<size_t, std::string> content_length(const std::string& headers) {
    std::optional<size_t> length;
    size_t start = 0;
    while (start < headers.size()) {
        auto end = headers.find("\r\n", start);
        if (end == std::string::npos) {
            end = headers.size();
        }
        const auto line = headers.substr(start, end - start);
        start = end + 2;
        const auto colon = line.find(':');
        if (colon == std::string::npos || colon == 0) {
            return std::string("malformed header line");
        }
        const auto name = lower_ascii(trim(line.substr(0, colon)));
        const auto value = trim(line.substr(colon + 1));
        if (name != "content-length") {
            continue;
        }
        if (length) {
            return std::string("duplicate Content-Length header");
        }
        if (value.empty() || value.size() > 12 ||
            value.find_first_not_of("0123456789") != std::string::npos) {
            return std::string("invalid Content-Length value");
        }
        const auto parsed = std::stoull(value);
        if (parsed > max_message_bytes) {
            return "Content-Length " + value + " exceeds the 16 MiB message limit";
        }
        length = static_cast<size_t>(parsed);
    }
    if (!length) {
        return std::string("missing Content-Length header");
    }
    return *length;
}
} // namespace
// What a frame counts against max_queued_bytes: its body plus a fixed per-message share, so a
// flood of empty frames is bounded too.
size_t frame_cost(const Frame& frame) {
    return frame.body.size() + 256;
}
std::string take_frames(std::string& buffer, std::vector<Frame>& batch) {
    while (true) {
        const auto header_end = buffer.find("\r\n\r\n");
        if (header_end == std::string::npos) {
            if (buffer.size() > max_header_bytes) {
                return "header section exceeds 8192 bytes";
            }
            return {};
        }
        if (header_end > max_header_bytes) {
            return "header section exceeds 8192 bytes";
        }
        const auto length = content_length(buffer.substr(0, header_end));
        if (const auto* error = std::get_if<std::string>(&length)) {
            return *error;
        }
        const auto total = header_end + 4 + std::get<size_t>(length);
        if (buffer.size() < total) {
            return {};
        }
        batch.push_back({buffer.substr(header_end + 4, total - header_end - 4), false, {}});
        buffer.erase(0, total);
    }
}
void read_messages(Inbox& inbox) {
    try {
        std::string buffer;
        std::array<char, 65536> chunk{};
        while (true) {
            const auto count = read_input(chunk.data(), chunk.size());
            if (count == 0) {
                inbox.push({Frame{{}, true, {}}});
                return;
            }
            buffer.append(chunk.data(), count);
            std::vector<Frame> batch;
            const auto fatal = take_frames(buffer, batch);
            if (!fatal.empty()) {
                batch.push_back({{}, false, fatal});
                inbox.push(std::move(batch));
                return;
            }
            if (!batch.empty()) {
                inbox.push(std::move(batch));
            }
        }
    } catch (...) {
        try {
            inbox.push({Frame{{}, false, "transport failure"}});
        } catch (...) {
            std::_Exit(exit_protocol_error);
        }
    }
}
TransportHooks transport_hooks;
void send(const Json& message) {
    const auto body = message.dump();
    if (transport_hooks.output) {
        transport_hooks.output(body);
        return;
    }
    const auto header = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    std::fwrite(header.data(), 1, header.size(), stdout);
    std::fwrite(body.data(), 1, body.size(), stdout);
    std::fflush(stdout);
}
void log(const std::string& message) {
    if (transport_hooks.log) {
        transport_hooks.log(message);
        return;
    }
    std::fprintf(stderr, "crux lsp: %s\n", message.c_str());
    std::fflush(stderr);
}
} // namespace crux::lsp
