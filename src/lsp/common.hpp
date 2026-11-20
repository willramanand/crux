#pragma once
// Shared includes and namespace aliases of the language server (src/lsp/*).
#include "config.hpp"
#include "formatter.hpp"
#include "lsp.hpp"
#include "lsp_json.hpp"
#include "project.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace crux::lsp {
namespace fs = std::filesystem;
namespace cp = crux::project;
} // namespace crux::lsp
