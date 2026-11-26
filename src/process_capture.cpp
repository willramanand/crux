#include "crux.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <optional>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace crux {
namespace {
using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
File temporary() {
    FILE* file = nullptr;
#ifdef _WIN32
    if (::tmpfile_s(&file)) {
        throw std::runtime_error("cannot create a temporary tool-output stream");
    }
#else
    file = std::tmpfile();
#endif
    if (!file) {
        throw std::runtime_error("cannot create a temporary tool-output stream");
    }
    return File(file, &std::fclose);
}
int descriptor(FILE* file) {
#ifdef _WIN32
    return _fileno(file);
#else
    return fileno(file);
#endif
}
int duplicate(int fd) {
#ifdef _WIN32
    return _dup(fd);
#else
    return dup(fd);
#endif
}
int redirect(int from, int to) {
#ifdef _WIN32
    return _dup2(from, to);
#else
    return dup2(from, to);
#endif
}
void close_descriptor(int fd) {
#ifdef _WIN32
    _close(fd);
#else
    close(fd);
#endif
}
class Restore {
    int output, error;

  public:
    Restore() : output(duplicate(1)), error(duplicate(2)) {
        if (output < 0 || error < 0) {
            if (output >= 0) {
                close_descriptor(output);
            }
            if (error >= 0) {
                close_descriptor(error);
            }
            throw std::runtime_error("cannot preserve tool output descriptors");
        }
    }
    Restore(const Restore&) = delete;
    Restore& operator=(const Restore&) = delete;
    Restore(Restore&&) = delete;
    Restore& operator=(Restore&&) = delete;
    ~Restore() {
        std::fflush(nullptr);
        redirect(output, 1);
        redirect(error, 2);
        close_descriptor(output);
        close_descriptor(error);
    }
};
std::string contents(FILE* file, size_t limit, bool& truncated, bool tail) {
    bool skipped = false;
    if (tail) {
        // Start `limit` bytes before the end (the whole stream when it fits).
        if (std::fseek(file, 0, SEEK_END) != 0) {
            throw std::runtime_error("cannot seek captured tool output");
        }
        const long size = std::ftell(file);
        if (size < 0) {
            throw std::runtime_error("cannot size captured tool output");
        }
        const auto length = static_cast<size_t>(size);
        const size_t skip = length > limit ? length - limit : 0;
        skipped = skip > 0;
        truncated = truncated || skipped;
        // H1.6b: one byte before the cut too, so a cut exactly at a line start keeps that line.
        if (std::fseek(file, static_cast<long>(skipped ? skip - 1 : 0), SEEK_SET) != 0) {
            throw std::runtime_error("cannot seek captured tool output");
        }
    } else if (std::fseek(file, 0, SEEK_SET) != 0) {
        throw std::runtime_error("cannot seek captured tool output");
    }
    std::array<char, 4096> buffer{};
    std::string result;
    const size_t read_limit = skipped ? limit + 1 : limit;
    while (!std::feof(file) && !std::ferror(file)) {
        const auto count = std::fread(buffer.data(), 1, buffer.size(), file);
        const auto available = read_limit - result.size();
        result.append(buffer.data(), std::min(count, available));
        if (count > available) {
            truncated = true;
            break;
        }
        if (count == 0) {
            break;
        }
    }
    if (std::ferror(file)) {
        throw std::runtime_error("cannot read captured tool output");
    }
    if (tail && skipped) {
        // The cut may land mid-line or mid UTF-8 sequence: start at the next line, or, with no
        // line break in the tail, at the next UTF-8 lead byte, so the kept text stays valid.
        // result[0] is the byte before the cut (not part of the kept tail).
        const auto line = result.find('\n');
        size_t start = line == std::string::npos ? 1 : line + 1;
        if (line == std::string::npos) {
            while (start < result.size() &&
                   (static_cast<unsigned char>(result[start]) & 0xC0) == 0x80) {
                ++start;
            }
        }
        result.erase(0, start);
    }
    return result;
}
// Saves fd 0 and points it at `file` for the child; restored on scope exit.
class InputRedirect {
    int saved = -1;

  public:
    explicit InputRedirect(FILE* file) {
        if (!file) {
            return;
        }
        saved = duplicate(0);
        if (saved < 0 || redirect(descriptor(file), 0) < 0) {
            if (saved >= 0) {
                close_descriptor(saved);
            }
            throw std::runtime_error("cannot redirect tool input");
        }
    }
    InputRedirect(const InputRedirect&) = delete;
    InputRedirect& operator=(const InputRedirect&) = delete;
    InputRedirect(InputRedirect&&) = delete;
    InputRedirect& operator=(InputRedirect&&) = delete;
    ~InputRedirect() {
        if (saved >= 0) {
            redirect(saved, 0);
            close_descriptor(saved);
        }
    }
};
// Removes the named variables from this process's environment (the child inherits what is left)
// and puts the old values back on scope exit.
class EnvironmentScrub {
    std::vector<std::pair<std::string, std::optional<std::string>>> saved;

    static void set(const std::string& name, const std::optional<std::string>& value) {
#ifdef _WIN32
        _putenv_s(name.c_str(), value ? value->c_str() : ""); // an empty value removes it
#else
        if (value) {
            ::setenv(name.c_str(), value->c_str(), 1);
        } else {
            ::unsetenv(name.c_str());
        }
#endif
    }

  public:
    EnvironmentScrub(const std::vector<std::string>* names,
                     const std::vector<std::pair<std::string, std::string>>* values) {
        if (names) {
            for (const auto& name : *names) {
                saved.emplace_back(name, environment_value(name.c_str()));
                set(name, std::nullopt);
            }
        }
        if (values) {
            for (const auto& [name, value] : *values) {
                saved.emplace_back(name, environment_value(name.c_str()));
                set(name, value);
            }
        }
    }
    EnvironmentScrub(const EnvironmentScrub&) = delete;
    EnvironmentScrub& operator=(const EnvironmentScrub&) = delete;
    EnvironmentScrub(EnvironmentScrub&&) = delete;
    EnvironmentScrub& operator=(EnvironmentScrub&&) = delete;
    ~EnvironmentScrub() {
        for (const auto& [name, value] : saved) {
            set(name, value);
        }
    }
};
} // namespace
ProcessOutput
capture_process(const std::vector<std::string>& arguments, size_t limit, bool tail,
                unsigned timeout_ms, const std::string* input,
                const std::vector<std::string>* unset_environment,
                const std::vector<std::pair<std::string, std::string>>* set_environment) {
    // The project driver is serial. Parallel scheduling needs child-local redirection,
    // rather than changing this process's descriptors while other threads may write.
    auto output = temporary(), error = temporary();
    File source(nullptr, &std::fclose);
    if (input) {
        source = temporary();
        if (std::fwrite(input->data(), 1, input->size(), source.get()) != input->size() ||
            std::fflush(source.get()) != 0 || std::fseek(source.get(), 0, SEEK_SET) != 0) {
            throw std::runtime_error("cannot prepare tool input");
        }
    }
    std::cout.flush();
    std::cerr.flush();
    std::fflush(nullptr);
    int status;
    {
        Restore restore;
        InputRedirect redirect_input(source.get());
        EnvironmentScrub scrub(unset_environment, set_environment);
        if (redirect(descriptor(output.get()), 1) < 0 || redirect(descriptor(error.get()), 2) < 0) {
            throw std::runtime_error("cannot redirect tool output");
        }
        status = process(arguments, timeout_ms);
    }
    ProcessOutput result{status, {}, {}};
    result.out = contents(output.get(), limit, result.truncated, tail);
    result.err = contents(error.get(), limit, result.truncated, tail);
    return result;
}
} // namespace crux
