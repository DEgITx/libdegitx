#pragma once

// FNV-1a, 64 bits: the hash of names that end up in files (a type, a field, an asset path) or are
// compared with a constant known at compile time.
//
//     constexpr std::uint64_t kMeshType = fnv1a_64("mesh");
//
// The algorithm is fixed by its name and will never change, unlike hash_bytes(), which is faster
// and better but may change between versions of the library (ADR 0002). It goes one byte at a time:
// for short names, not for data. For hash tables use Hash<T>, for the identity of file contents a
// cryptographic digest (crypto::Sha256), for damaged data crc32c().

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace degitx {

inline constexpr std::uint64_t kFnv1a64Basis = 0xcbf29ce484222325ULL;

// `hash` is the result for the bytes before these, to hash a text in parts.
[[nodiscard]] constexpr std::uint64_t fnv1a_64(std::string_view text,
                                               std::uint64_t hash = kFnv1a64Basis) noexcept {
    for (const char c : text) {
        hash = (hash ^ static_cast<unsigned char>(c)) * 0x100000001b3ULL;
    }
    return hash;
}

[[nodiscard]] constexpr std::uint64_t fnv1a_64(std::span<const std::byte> bytes,
                                               std::uint64_t hash = kFnv1a64Basis) noexcept {
    for (const std::byte byte : bytes) {
        hash = (hash ^ std::to_integer<std::uint64_t>(byte)) * 0x100000001b3ULL;
    }
    return hash;
}

} // namespace degitx
