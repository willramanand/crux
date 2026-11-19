#pragma once

// BLAKE3 hashing (fast-builds P1c 14a, D39): content fingerprints, keyed MACs for the build cache,
// and the per-user cache secret. The vendored C implementation lives in third_party/blake3.

#include "blake3.h"

#include <array>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace crux {

constexpr size_t hash_size = BLAKE3_OUT_LEN;
// A 32-byte BLAKE3 output; also the key type of keyed hashing.
using Digest = std::array<unsigned char, hash_size>;

// Streaming BLAKE3: update() any number of times, then digest(). digest() does not consume the
// state, so more input may follow and a later digest() covers everything so far.
class Hasher {
  public:
    Hasher();
    // Keyed mode (BLAKE3 keyed_hash): a MAC under `key`.
    explicit Hasher(const Digest& key);
    Hasher& update(const void* data, size_t size);
    Hasher& update(std::string_view bytes) {
        return update(bytes.data(), bytes.size());
    }
    Digest digest() const;
    std::string hex_digest() const;

  private:
    blake3_hasher state_{};
};

Digest hash_bytes(std::string_view bytes);
Digest keyed_hash(const Digest& key, std::string_view bytes);
// Lower-case hex, 2 digits per byte (64 for a Digest).
std::string to_hex(const Digest& digest);
std::string hash_hex(std::string_view bytes);

// Where the per-user cache secret lives: %LOCALAPPDATA%\crux\cache-key on Windows,
// $XDG_CACHE_HOME/crux/cache-key (absolute XDG_CACHE_HOME, else ~/.cache) elsewhere. The test-only
// CRUX_INTERNAL_CACHE_SECRET_FILE (an absolute path) overrides it.
std::filesystem::path cache_secret_path();
// The 32-byte per-user secret that keys build-cache MACs (D39). Reads cache_secret_path() when it
// holds exactly 32 bytes; otherwise (missing, or any other size) draws a fresh secret from the OS
// CSPRNG, writes it to a unique owner-only temp file next to it and publishes it by rename. A
// concurrent creator that loses the race re-reads the winner's file. Refuses (std::runtime_error)
// a directory chain below the trusted base that holds a symbolic link or junction, or a key path
// that is not a regular file.
Digest cache_secret();

} // namespace crux
