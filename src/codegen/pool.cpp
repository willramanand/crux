#include "codegen/pool.hpp"

#include "crash.hpp"
#include "crux.hpp"
#include "stack.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sched.h>
#endif
#endif

namespace crux {
namespace fs = std::filesystem;

namespace {
thread_local bool in_pool_task = false;

struct PoolTaskGuard {
    bool previous;
    PoolTaskGuard() : previous(in_pool_task) {
        in_pool_task = true;
    }
    ~PoolTaskGuard() {
        in_pool_task = previous;
    }
};

std::optional<size_t> env_jobs_override() {
    if (const auto forced = clynx_env("JOBS")) {
        if (const auto parsed = parse_count(*forced); parsed && *parsed > 0) {
            return *parsed;
        }
    }
    return std::nullopt;
}

size_t headroom_budget() {
    const size_t avail = available_cpus();
    if (avail >= 16) {
        return avail - 4;
    }
    if (avail >= 8) {
        return avail - 2;
    }
    if (avail >= 4) {
        return avail - 1;
    }
    return avail;
}

size_t compute_physical_cpus() {
#ifdef _WIN32
    DWORD len = 0;
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len) &&
        GetLastError() == ERROR_INSUFFICIENT_BUFFER && len > 0) {
        std::vector<uint8_t> buffer(len);
        if (GetLogicalProcessorInformationEx(
                RelationProcessorCore,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &len)) {
            size_t cores = 0;
            size_t offset = 0;
            while (offset < len) {
                const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                    buffer.data() + offset);
                if (info->Relationship == RelationProcessorCore) {
                    ++cores;
                }
                if (info->Size == 0) {
                    break;
                }
                offset += info->Size;
            }
            if (cores > 0) {
                return cores;
            }
        }
    }
#elif defined(__linux__)
    std::ifstream in("/proc/cpuinfo");
    if (in) {
        std::set<std::pair<int, int>> cores;
        int phys_id = -1;
        int core_id = -1;
        std::string line;
        auto flush = [&] {
            if (phys_id >= 0 && core_id >= 0) {
                cores.emplace(phys_id, core_id);
            }
            phys_id = -1;
            core_id = -1;
        };
        while (std::getline(in, line)) {
            if (line.empty()) {
                flush();
                continue;
            }
            const auto colon = line.find(':');
            if (colon == std::string::npos) {
                continue;
            }
            std::string_view key(line.data(), colon);
            while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) {
                key.remove_suffix(1);
            }
            std::string_view val(line.data() + colon + 1, line.size() - colon - 1);
            while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) {
                val.remove_prefix(1);
            }
            if (key == "physical id") {
                if (const auto n = parse_count(std::string(val))) {
                    phys_id = static_cast<int>(*n);
                }
            } else if (key == "core id") {
                if (const auto n = parse_count(std::string(val))) {
                    core_id = static_cast<int>(*n);
                }
            }
        }
        flush();
        if (!cores.empty()) {
            return cores.size();
        }
    }
#endif
    return available_cpus();
}

bool jobserver_disabled() {
    const auto val = environment_value("CRUX_INTERNAL_JOBSERVER");
    return val && (*val == "0" || *val == "off");
}

size_t max_global_jobs(bool& custom) {
    if (const auto env = clynx_env("MAX_GLOBAL_JOBS"); env && !env->empty()) {
        if (const auto parsed = parse_count(*env); parsed && *parsed > 0) {
            custom = true;
            return std::clamp<size_t>(*parsed, 1, 1024);
        }
    }
    custom = false;
    const size_t avail = available_cpus();
    const size_t headroom = avail > 2 ? avail - 2 : avail;
    return std::max<size_t>(1, std::min(headroom, physical_cpus()));
}

fs::path default_jobserver_dir(bool custom, size_t cap) {
    if (const auto override_dir = environment_value("CRUX_INTERNAL_JOBSERVER_DIR");
        override_dir && !override_dir->empty()) {
        return fs::path(*override_dir);
    }
    const std::string leaf =
        custom ? ("clynx-jobserver-v1-" + std::to_string(cap)) : std::string("clynx-jobserver-v1");
#ifdef _WIN32
    if (const auto local = environment_value("LOCALAPPDATA"); local && !local->empty()) {
        return fs::path(*local) / "clynx" / leaf;
    }
    std::error_code ec;
    const fs::path temp = fs::temp_directory_path(ec);
    if (ec || temp.empty()) {
        return {};
    }
    return temp / leaf;
#else
    if (const auto xdg = environment_value("XDG_RUNTIME_DIR"); xdg && !xdg->empty()) {
        return fs::path(*xdg) / leaf;
    }
    if (const auto home = environment_value("HOME"); home && !home->empty()) {
        return fs::path(*home) / ".cache" / "clynx" / (leaf + "-" + std::to_string(::geteuid()));
    }
    return fs::path("/tmp") / (leaf + "-" + std::to_string(::geteuid()));
#endif
}

bool ensure_safe_lock_dir(const fs::path& dir) {
    if (dir.empty()) {
        return false;
    }
#ifdef _WIN32
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
           (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
#else
    std::error_code ec;
    if (const auto parent = dir.parent_path(); !parent.empty()) {
        fs::create_directories(parent, ec);
        if (ec) {
            return false;
        }
    }
    const bool created = ::mkdir(dir.c_str(), 0700) == 0;
    if (!created && errno != EEXIST) {
        return false;
    }
    if (created) {
        (void)::chmod(dir.c_str(), 0700);
    }
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
        return false;
    }
    if ((st.st_mode & 0022) != 0) {
        if (::chmod(dir.c_str(), 0700) != 0 || ::lstat(dir.c_str(), &st) != 0 ||
            !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid() || (st.st_mode & 0022) != 0) {
            return false;
        }
    }
    return true;
#endif
}

// True when `dir` is our own directory that stays group / other writable after chmod 0700:
// a filesystem without POSIX modes (WSL /mnt/c, some network mounts) reports 0777 whatever chmod
// sets, so ensure_safe_lock_dir refuses it and the jobserver is off.
bool lock_dir_not_private([[maybe_unused]] const fs::path& dir) {
#ifdef _WIN32
    return false;
#else
    struct stat st{};
    return !dir.empty() && ::lstat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
           st.st_uid == ::geteuid() && (st.st_mode & 0022) != 0;
#endif
}

#ifdef _WIN32
using LockHandle = HANDLE;
inline LockHandle invalid_lock_handle() noexcept {
    return INVALID_HANDLE_VALUE;
}

LockHandle open_slot_file(const fs::path& path) {
    HANDLE h =
        CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

bool try_lock_slot_file(LockHandle h) {
    OVERLAPPED ov{};
    return LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov) != 0;
}

void unlock_slot_file(LockHandle h) {
    OVERLAPPED ov{};
    UnlockFileEx(h, 0, 1, 0, &ov);
}

void close_slot_file(LockHandle h) {
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
}
#else
using LockHandle = int;
inline LockHandle invalid_lock_handle() noexcept {
    return -1;
}

LockHandle open_slot_file(const fs::path& path) {
    int fd = -1;
    do {
        fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return -1;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool try_lock_slot_file(LockHandle fd) {
    int status = 0;
    do {
        status = ::flock(fd, LOCK_EX | LOCK_NB);
    } while (status != 0 && errno == EINTR);
    return status == 0;
}

void unlock_slot_file(LockHandle fd) {
    int status = 0;
    do {
        status = ::flock(fd, LOCK_UN);
    } while (status != 0 && errno == EINTR);
}

void close_slot_file(LockHandle fd) {
    if (fd >= 0) {
        ::close(fd);
    }
}
#endif

struct SlotState {
    LockHandle handle = invalid_lock_handle();
    bool in_use = false;
    bool unusable = false;
};
} // namespace

struct Jobserver::Impl {
    fs::path dir;
    size_t cap = 0;
    bool custom = false;
    bool active = false;
    std::mutex mutex;
    std::atomic<size_t> next_hint{0};
    std::vector<SlotState> slots;

    Impl(fs::path dir_in, size_t cap_in, bool custom_in)
        : dir(std::move(dir_in)), cap(cap_in), custom(custom_in),
          active(cap_in > 0 && ensure_safe_lock_dir(dir)), slots(active ? cap_in : 0) {}

    ~Impl() {
        for (auto& slot : slots) {
            if (slot.handle != invalid_lock_handle()) {
                if (slot.in_use) {
                    unlock_slot_file(slot.handle);
                }
                close_slot_file(slot.handle);
                slot.handle = invalid_lock_handle();
            }
        }
    }

    bool try_lock_slot(size_t k) {
        auto& slot = slots[k];
        if (slot.in_use || slot.unusable) {
            return false;
        }
        if (slot.handle == invalid_lock_handle()) {
            slot.handle = open_slot_file(dir / ("slot-" + std::to_string(k) + ".lock"));
            if (slot.handle == invalid_lock_handle()) {
                slot.unusable = true;
                return false;
            }
        }
        if (try_lock_slot_file(slot.handle)) {
            slot.in_use = true;
            return true;
        }
        return false;
    }
};

Jobserver::Jobserver(fs::path dir, size_t capacity, bool custom_cap)
    : impl(std::make_unique<Impl>(std::move(dir), capacity, custom_cap)) {}

Jobserver::~Jobserver() = default;

size_t Jobserver::capacity() const noexcept {
    return impl ? impl->cap : 0;
}

bool Jobserver::enabled() const noexcept {
    return impl && impl->active;
}

bool Jobserver::custom_capacity() const noexcept {
    return impl && impl->custom;
}

std::optional<size_t> Jobserver::try_acquire_one() {
    if (!enabled() || impl->cap == 0) {
        return std::nullopt;
    }
    std::lock_guard lock(impl->mutex);
    const size_t start = impl->next_hint.fetch_add(1, std::memory_order_relaxed) % impl->cap;
    for (size_t offset = 0; offset < impl->cap; ++offset) {
        const size_t k = (start + offset) % impl->cap;
        if (impl->try_lock_slot(k)) {
            return k;
        }
    }
    return std::nullopt;
}

void Jobserver::release_one(size_t k) {
    if (!enabled()) {
        return;
    }
    std::lock_guard lock(impl->mutex);
    if (k < impl->slots.size() && impl->slots[k].handle != invalid_lock_handle() &&
        impl->slots[k].in_use) {
        unlock_slot_file(impl->slots[k].handle);
        impl->slots[k].in_use = false;
    }
}

namespace {
Jobserver& default_jobserver() {
    static Jobserver instance = []() {
        if (jobserver_disabled()) {
            return Jobserver(fs::path{}, 0, false);
        }
        bool custom = false;
        const size_t cap = max_global_jobs(custom);
        return Jobserver(default_jobserver_dir(custom, cap), cap, custom);
    }();
    static const bool warned = [] {
        if (jobserver_disabled() || instance.enabled() || instance.capacity() == 0) {
            return false;
        }
        bool custom = false;
        const size_t cap = max_global_jobs(custom);
        const fs::path dir = default_jobserver_dir(custom, cap);
        if (!lock_dir_not_private(dir)) {
            return false;
        }
        // Refusing a shared dir is right (another user could hold every slot), but silently
        // dropping the global job cap surprises: say why, once per process.
        std::fprintf(stderr,
                     "warning: jobserver directory %s stays writable by others after chmod 0700 "
                     "(filesystem without POSIX modes?); the cross-process job limit is off\n",
                     dir.string().c_str());
        return true;
    }();
    (void)warned;
    return instance;
}
} // namespace

JobserverSlot::JobserverSlot(size_t wanted) : JobserverSlot(default_jobserver(), wanted) {}

JobserverSlot::JobserverSlot(Jobserver& srv, size_t wanted) : server(&srv) {
    if (wanted == 0) {
        return;
    }
    if (!server->enabled()) {
        fallback_count = wanted;
        return;
    }
    auto& impl = *server->impl;
    const size_t target = std::min(wanted, impl.cap);
    held.reserve(target);
    std::lock_guard lock(impl.mutex);
    for (size_t k = 0; k < impl.cap && held.size() < target; ++k) {
        if (impl.try_lock_slot(k)) {
            held.push_back(k);
        }
    }
}

JobserverSlot::~JobserverSlot() {
    if (!server || !server->enabled() || held.empty()) {
        return;
    }
    auto& impl = *server->impl;
    std::lock_guard lock(impl.mutex);
    for (const size_t k : held) {
        if (k < impl.slots.size() && impl.slots[k].handle != invalid_lock_handle() &&
            impl.slots[k].in_use) {
            unlock_slot_file(impl.slots[k].handle);
            impl.slots[k].in_use = false;
        }
    }
}

size_t JobserverSlot::count() const noexcept {
    return server && server->enabled() ? held.size() : fallback_count;
}

namespace {
std::atomic<size_t> frontend_jobs{0};

struct SlotLease {
    Jobserver& server;
    std::optional<size_t> slot;
    explicit SlotLease(Jobserver& s) noexcept : server(s) {}
    ~SlotLease() {
        if (slot) {
            server.release_one(*slot);
        }
    }
    SlotLease(const SlotLease&) = delete;
    SlotLease& operator=(const SlotLease&) = delete;
};

std::vector<std::exception_ptr> run_pool_impl(bool frontend_stack, bool bypass_jobserver,
                                              size_t workers, size_t count,
                                              const std::function<bool(size_t)>& task) {
    std::vector<std::exception_ptr> errors(count);
    std::atomic<size_t> next{0};
    // Lowest failed index so far (SIZE_MAX: none); only ever lowered.
    std::atomic<size_t> lowest_failed{SIZE_MAX};
    const auto fail = [&](size_t index) {
        size_t seen = lowest_failed.load();
        while (index < seen && !lowest_failed.compare_exchange_weak(seen, index)) {}
    };
    const auto drain = [&] {
        for (;;) {
            const size_t index = next.fetch_add(1);
            // Indexes come in increasing order and lowest_failed only falls, so once past it
            // every later index is too.
            if (index >= count || index > lowest_failed.load()) {
                return;
            }
            bool ok = false;
            try {
                ok = task(index);
            } catch (...) {
                errors[index] = std::current_exception();
            }
            if (!ok) {
                fail(index);
            }
        }
    };
    const size_t requested = std::min(workers, count);
    if (requested <= 1 || in_pool_task) {
        drain();
        return errors;
    }
    Jobserver& server = default_jobserver();
    // Respect explicit `-j N` unless CLYNX_MAX_GLOBAL_JOBS / CRUX_MAX_GLOBAL_JOBS was explicitly
    // set; internal selftests can also pass bypass_jobserver=true.
    const bool explicit_user_jobs = frontend_jobs.load(std::memory_order_relaxed) > 0;
    const bool throttle =
        !bypass_jobserver && server.enabled() && (!explicit_user_jobs || server.custom_capacity());
    if (!throttle) {
        const std::function<void(size_t)> worker = [&](size_t) {
            const CrashGuard::ThreadScope scope;
            const PoolTaskGuard task_guard;
            drain();
        };
        const size_t started = frontend_stack ? run_on_frontend_threads(requested, worker)
                                              : run_on_worker_threads(requested, worker);
        if (started == 0) {
            drain();
        }
        return errors;
    }

    // Dynamic per-worker jobserver acquisition with a single-poller waiter queue: worker 0 always
    // runs (implicit forward-progress slot) and tries best-effort slot accounting; among workers
    // 1..requested-1, at most one worker polls `try_acquire_one()` with exponential backoff
    // (2ms -> 4ms -> 8ms -> 16ms -> 32ms) while all other waiters sleep on `wait_cv` at 0% CPU.
    // On acquiring a slot, the poller immediately notifies one sleeping waiter to cascade-claim
    // any remaining free slots or take over polling.
    std::mutex wait_mutex;
    std::condition_variable wait_cv;
    bool poller_active = false;
    std::atomic<bool> batch_done{false};
    const auto work_finished = [&]() noexcept {
        if (batch_done.load(std::memory_order_acquire)) {
            return true;
        }
        const size_t cur = next.load(std::memory_order_relaxed);
        const size_t fail_at = lowest_failed.load(std::memory_order_relaxed);
        return cur >= count || cur > fail_at;
    };
    const auto finish_notify = [&] {
        {
            std::lock_guard lock(wait_mutex);
            batch_done.store(true, std::memory_order_release);
        }
        wait_cv.notify_all();
    };
    // Reserve worker 0's best-effort slot before waking workers 1..requested-1 so extra workers
    // cannot claim all `cap` slots before worker 0 starts (which would let `cap + 1` workers run
    // concurrently in this process). Worker 0 takes ownership of the lease and releases it as soon
    // as it finishes draining; if no thread starts (started == 0), the calling thread releases it
    // after the serial fallback.
    SlotLease worker0_lease(server);
    worker0_lease.slot = server.try_acquire_one();
    const std::function<void(size_t)> worker = [&](size_t worker_index) {
        const CrashGuard::ThreadScope scope;
        const PoolTaskGuard task_guard;
        SlotLease lease(server);
        if (worker_index == 0) {
            lease.slot = worker0_lease.slot;
            worker0_lease.slot.reset();
            drain();
            finish_notify();
            return;
        }
        {
            std::unique_lock lock(wait_mutex);
            wait_cv.wait(lock, [&] { return work_finished() || !poller_active; });
            if (work_finished()) {
                return;
            }
            poller_active = true;
        }
        unsigned wait_ms = 2;
        while (!work_finished()) {
            lease.slot = server.try_acquire_one();
            if (lease.slot) {
                {
                    std::lock_guard lock(wait_mutex);
                    poller_active = false;
                }
                wait_cv.notify_one();
                drain();
                finish_notify();
                return;
            }
            std::unique_lock lock(wait_mutex);
            wait_cv.wait_for(lock, std::chrono::milliseconds(wait_ms),
                             [&] { return work_finished(); });
            wait_ms = std::min<unsigned>(wait_ms * 2, 32);
        }
        {
            std::lock_guard lock(wait_mutex);
            poller_active = false;
        }
        wait_cv.notify_all();
    };
    const size_t started = frontend_stack ? run_on_frontend_threads(requested, worker)
                                          : run_on_worker_threads(requested, worker);
    if (started == 0) {
        // No thread could start (constrained host, or the stack-thread fault): the calling
        // thread does all the work, still in index order.
        drain();
    }
    return errors;
}
} // namespace

std::vector<std::exception_ptr> run_pool(size_t workers, size_t count,
                                         const std::function<bool(size_t)>& task) {
    return run_pool_impl(false, false, workers, count, task);
}

std::vector<std::exception_ptr> run_frontend_pool(size_t workers, size_t count,
                                                  const std::function<bool(size_t)>& task) {
    return run_pool_impl(true, false, workers, count, task);
}

std::vector<std::exception_ptr> run_pool_unthrottled(size_t workers, size_t count,
                                                     const std::function<bool(size_t)>& task) {
    return run_pool_impl(false, true, workers, count, task);
}

size_t available_cpus() {
    const size_t hardware = std::max<size_t>(1, std::thread::hardware_concurrency());
#ifdef _WIN32
    // One processor group: the process mask is the whole answer. Several groups (> 64 logical
    // CPUs): the mask covers one group only, so the hardware count stands.
    DWORD_PTR process = 0;
    DWORD_PTR system = 0;
    if (GetActiveProcessorGroupCount() == 1 &&
        GetProcessAffinityMask(GetCurrentProcess(), &process, &system) && process != 0) {
        return std::min(hardware,
                        static_cast<size_t>(std::popcount(static_cast<uint64_t>(process))));
    }
#elif defined(__linux__)
    // taskset / cgroup cpusets; hardware_concurrency (get_nprocs) ignores them. More CPUs than
    // a cpu_set_t holds -> EINVAL -> the hardware count.
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof set, &set) == 0) {
        const int allowed = CPU_COUNT(&set);
        if (allowed > 0) {
            return std::min(hardware, static_cast<size_t>(allowed));
        }
    }
#endif
    return hardware;
}

size_t physical_cpus() {
    static const size_t count = std::max<size_t>(1, compute_physical_cpus());
    return count;
}

size_t default_workers(size_t count) {
    if (const auto env_jobs = env_jobs_override()) {
        return std::max<size_t>(1, std::min(*env_jobs, count));
    }
    const size_t budget = std::clamp<size_t>(std::min(physical_cpus(), headroom_budget()), 1, 10);
    return std::max<size_t>(1, std::min(budget, count));
}

size_t default_codegen_workers(size_t count, int opt_level, size_t explicit_jobs) {
    if (explicit_jobs > 0) {
        return std::max<size_t>(1, std::min(explicit_jobs, count));
    }
    if (const auto env_jobs = env_jobs_override()) {
        return std::max<size_t>(1, std::min(*env_jobs, count));
    }
    const size_t phys_headroom = std::min(physical_cpus(), headroom_budget());
    const size_t cap = opt_level <= 0 ? size_t{10} : phys_headroom;
    const size_t budget = std::clamp<size_t>(phys_headroom, 1, cap);
    return std::max<size_t>(1, std::min(budget, count));
}

void set_frontend_jobs(size_t jobs) {
    frontend_jobs.store(jobs);
}

size_t frontend_workers(size_t count) {
    size_t jobs = frontend_jobs.load();
    if (const auto forced = clynx_env("FRONTEND_THREADS")) {
        if (const auto parsed = parse_count(*forced); parsed && *parsed > 0) {
            jobs = *parsed;
        }
    }
    return jobs ? std::max<size_t>(1, std::min(jobs, count)) : default_workers(count);
}
} // namespace crux
