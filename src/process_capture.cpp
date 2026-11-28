#include "crux.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <thread>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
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
// Windows: a watched capture is a named delete-on-close file, so the watch can open its own
// descriptor (its own read position) on it; a tmpfile stream cannot be reopened. POSIX: the
// watch reads the tmpfile with pread, so any capture works.
File watched_temporary(std::wstring& path) {
#ifdef _WIN32
    for (int attempt = 0; attempt < 16; ++attempt) {
        std::array<wchar_t, L_tmpnam_s> name{};
        if (_wtmpnam_s(name.data(), name.size())) {
            break;
        }
        int fd = -1;
        if (_wsopen_s(&fd, name.data(), _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_TEMPORARY,
                      _SH_DENYNO, _S_IREAD | _S_IWRITE) != 0) {
            continue; // the name was taken meanwhile
        }
        FILE* file = _fdopen(fd, "w+b");
        if (!file) {
            _close(fd);
            break;
        }
        path = name.data();
        return File(file, &std::fclose);
    }
    throw std::runtime_error("cannot create a temporary tool-output stream");
#else
    (void)path;
    return temporary();
#endif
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
// Reads what the child appends to a capture file while it runs, through its own file position
// (Windows: its own descriptor on the named file; POSIX: pread), so the child's shared write
// position never moves.
class CaptureReader {
    int fd = -1;
#ifdef _WIN32
    bool owned = false;
#else
    off_t offset = 0;
#endif

  public:
    CaptureReader(int descriptor, const std::wstring& path) {
#ifdef _WIN32
        (void)descriptor;
        // _O_TEMPORARY = the delete share the writer's delete-on-close handle requires.
        owned =
            _wsopen_s(&fd, path.c_str(), _O_RDONLY | _O_BINARY | _O_TEMPORARY, _SH_DENYNO, 0) == 0;
        if (!owned) {
            fd = -1;
        }
#else
        (void)path;
        fd = descriptor;
#endif
    }
    CaptureReader(const CaptureReader&) = delete;
    CaptureReader& operator=(const CaptureReader&) = delete;
    CaptureReader(CaptureReader&&) = delete;
    CaptureReader& operator=(CaptureReader&&) = delete;
    ~CaptureReader() {
#ifdef _WIN32
        if (owned) {
            _close(fd);
        }
#endif
    }
    // Everything appended since the last call, handed to `watch` in chunks.
    void drain(const std::function<void(std::string_view)>& watch) {
        if (fd < 0) {
            return;
        }
        std::array<char, 16384> buffer{};
        for (;;) {
#ifdef _WIN32
            const int count = _read(fd, buffer.data(), static_cast<unsigned>(buffer.size()));
#else
            const auto count = ::pread(fd, buffer.data(), buffer.size(), offset);
#endif
            if (count <= 0) {
                return;
            }
#ifndef _WIN32
            offset += count;
#endif
            watch(std::string_view(buffer.data(), static_cast<size_t>(count)));
        }
    }
}; // The watch thread of one capture: drains the output file every 50 ms and once more after
// the child exits (joined on every exit path, a launch failure included).
class CaptureWatch {
    std::mutex mutex;
    std::condition_variable wake;
    bool finished = false;
    std::thread thread;

  public:
    CaptureWatch(int descriptor, const std::wstring& path,
                 const std::function<void(std::string_view)>& watch) {
        thread = std::thread([this, descriptor, &path, &watch] {
            CaptureReader reader(descriptor, path);
            std::unique_lock lock(mutex);
            for (;;) {
                const bool last = finished;
                lock.unlock();
                reader.drain(watch);
                lock.lock();
                if (last) {
                    return;
                }
                wake.wait_for(lock, std::chrono::milliseconds(50));
            }
        });
    }
    CaptureWatch(const CaptureWatch&) = delete;
    CaptureWatch& operator=(const CaptureWatch&) = delete;
    CaptureWatch(CaptureWatch&&) = delete;
    CaptureWatch& operator=(CaptureWatch&&) = delete;
    ~CaptureWatch() {
        {
            const std::lock_guard lock(mutex);
            finished = true;
        }
        wake.notify_all();
        thread.join();
    }
};
} // namespace
ProcessOutput
capture_process(const std::vector<std::string>& arguments, size_t limit, bool tail,
                unsigned timeout_ms, const std::string* input,
                const std::vector<std::string>* unset_environment,
                const std::vector<std::pair<std::string, std::string>>* set_environment,
                const std::function<void(std::string_view)>* watch) {
    // The project driver is serial. Parallel scheduling needs child-local redirection,
    // rather than changing this process's descriptors while other threads may write.
    std::wstring watched_path; // Windows: the watched stdout capture's name
    auto output = watch ? watched_temporary(watched_path) : temporary();
    auto error = temporary();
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
        std::optional<CaptureWatch> watching;
        if (watch) {
            watching.emplace(descriptor(output.get()), watched_path, *watch);
        }
        status = process(arguments, timeout_ms);
    }
    ProcessOutput result{status, {}, {}};
    result.out = contents(output.get(), limit, result.truncated, tail);
    result.err = contents(error.get(), limit, result.truncated, tail);
    return result;
}
} // namespace crux
