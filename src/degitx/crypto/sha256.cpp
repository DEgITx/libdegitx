// SHA-256, written from FIPS 180-4 §6.2, with kernels for the x86 SHA extensions and the ARMv8
// SHA-256 instructions, chosen once at run time.

#include <degitx/core/assert.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/endian.hpp>
#include <degitx/core/platform/cpu_features.hpp>
#include <degitx/crypto/detail/block_hash.hpp>
#include <degitx/crypto/platform/sha_isa.hpp>
#include <degitx/crypto/sha256.hpp>

#include <bit>
#include <utility>

namespace degitx::crypto {
namespace {

using State = std::array<std::uint32_t, 8>;

// The first 32 bits of the fractional parts of the cube roots of the first 64 primes.
constexpr std::array<std::uint32_t, 64> kRoundConstants{
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

// All kernels compress `count` whole blocks at `blocks` into `state`.
using Kernel = void (*)(State& state, const std::byte* blocks, std::size_t count) noexcept;

// --- Portable --------------------------------------------------------------------------------

inline std::uint32_t big_sigma0(std::uint32_t x) noexcept {
    return std::rotr(x, 2) ^ std::rotr(x, 13) ^ std::rotr(x, 22);
}
inline std::uint32_t big_sigma1(std::uint32_t x) noexcept {
    return std::rotr(x, 6) ^ std::rotr(x, 11) ^ std::rotr(x, 25);
}
inline std::uint32_t small_sigma0(std::uint32_t x) noexcept {
    return std::rotr(x, 7) ^ std::rotr(x, 18) ^ (x >> 3U);
}
inline std::uint32_t small_sigma1(std::uint32_t x) noexcept {
    return std::rotr(x, 17) ^ std::rotr(x, 19) ^ (x >> 10U);
}

// One round. Instead of shifting eight variables, callers rotate the argument order: after
// step(a, ..., h), the next round is step(h, a, ..., g). This order of the additions and this
// form of majority measured fastest with MSVC, GCC and Clang alike (noise-c's spelling of it
// was 10% faster than others with GCC and Clang).
inline void step(std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t& d,
                 std::uint32_t e, std::uint32_t f, std::uint32_t g, std::uint32_t& h,
                 std::uint32_t constant_plus_word) noexcept {
    const std::uint32_t t1 = h + constant_plus_word + big_sigma1(e) + (g ^ (e & (f ^ g)));
    const std::uint32_t t2 = big_sigma0(a) + ((a & b) ^ (a & c) ^ (b & c));
    d += t1;
    h = t1 + t2;
}

void compress_portable(State& state, const std::byte* blocks, std::size_t count) noexcept {
    for (; count != 0; --count, blocks += Sha256::kBlockSize) {
        // The whole schedule up front: the rounds then never wait for it, which beats extending
        // a ring of 16 words as the rounds go.
        std::array<std::uint32_t, 64> w; // NOLINT(cppcoreguidelines-pro-type-member-init)
        for (std::size_t i = 0; i < 16; ++i) {
            w[i] = read_be<std::uint32_t>(blocks + (4 * i));
        }
        for (std::size_t i = 16; i < w.size(); ++i) {
            w[i] = w[i - 16] + small_sigma0(w[i - 15]) + w[i - 7] + small_sigma1(w[i - 2]);
        }
        std::uint32_t a = state[0];
        std::uint32_t b = state[1];
        std::uint32_t c = state[2];
        std::uint32_t d = state[3];
        std::uint32_t e = state[4];
        std::uint32_t f = state[5];
        std::uint32_t g = state[6];
        std::uint32_t h = state[7];
        for (std::size_t t = 0; t < w.size(); t += 8) {
            step(a, b, c, d, e, f, g, h, kRoundConstants[t] + w[t]);
            step(h, a, b, c, d, e, f, g, kRoundConstants[t + 1] + w[t + 1]);
            step(g, h, a, b, c, d, e, f, kRoundConstants[t + 2] + w[t + 2]);
            step(f, g, h, a, b, c, d, e, kRoundConstants[t + 3] + w[t + 3]);
            step(e, f, g, h, a, b, c, d, kRoundConstants[t + 4] + w[t + 4]);
            step(d, e, f, g, h, a, b, c, kRoundConstants[t + 5] + w[t + 5]);
            step(c, d, e, f, g, h, a, b, kRoundConstants[t + 6] + w[t + 6]);
            step(b, c, d, e, f, g, h, a, kRoundConstants[t + 7] + w[t + 7]);
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }
}

// --- x86 SHA extensions ----------------------------------------------------------------------
//
// The instructions keep the state as two vectors, ABEF and CDGH (a in the top lane), and the
// message schedule as four vectors of four words. Each group of four rounds uses one schedule
// vector, then extends the vectors for the group four ahead (sha256msg1 / sha256msg2).
// Intel, "New Instructions Supporting the Secure Hash Algorithm on Intel Architecture
// Processors" (2013), describes the layout.
// Vectors are kept in plain arrays: std::array<__m128i, N> drops the vector type's attributes
// (GCC -Wignored-attributes); the same goes for the ARM kernel below.

#if DEGITX_HAS_X86_SHA
// The kernels exist to use the SHA instructions, which have no portable spelling.
// NOLINTBEGIN(portability-simd-intrinsics)

template <std::size_t Group>
DEGITX_TARGET_X86_SHA DEGITX_FORCEINLINE void x86_group(__m128i& abef, __m128i& cdgh,
                                                        __m128i (&w)[4]) noexcept {
    const __m128i current = w[Group % 4];
    const __m128i constants =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(kRoundConstants.data() + (4 * Group)));
    const __m128i input = _mm_add_epi32(current, constants);
    cdgh = _mm_sha256rnds2_epu32(cdgh, abef, input);
    if constexpr (Group >= 3 && Group <= 14) {
        __m128i& next = w[(Group + 1) % 4];
        next = _mm_add_epi32(next, _mm_alignr_epi8(current, w[(Group + 3) % 4], 4));
        next = _mm_sha256msg2_epu32(next, current);
    }
    abef = _mm_sha256rnds2_epu32(abef, cdgh, _mm_shuffle_epi32(input, 0x0E));
    if constexpr (Group >= 1 && Group <= 12) {
        __m128i& previous = w[(Group + 3) % 4];
        previous = _mm_sha256msg1_epu32(previous, current);
    }
}

template <std::size_t... Group>
DEGITX_TARGET_X86_SHA DEGITX_FORCEINLINE void
x86_rounds(__m128i& abef, __m128i& cdgh, __m128i (&w)[4],
           std::index_sequence<Group...> /*groups*/) noexcept {
    (x86_group<Group>(abef, cdgh, w), ...);
}

DEGITX_TARGET_X86_SHA void compress_x86(State& state, const std::byte* blocks,
                                        std::size_t count) noexcept {
    // Big-endian words: reverse the bytes of each 32-bit lane.
    const __m128i byte_swap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
    const __m128i dcba = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state.data()));
    const __m128i hgfe = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state.data() + 4));
    const __m128i cdab = _mm_shuffle_epi32(dcba, 0xB1);
    const __m128i efgh = _mm_shuffle_epi32(hgfe, 0x1B);
    __m128i abef = _mm_alignr_epi8(cdab, efgh, 8);
    __m128i cdgh = _mm_blend_epi16(efgh, cdab, 0xF0);
    for (; count != 0; --count, blocks += Sha256::kBlockSize) {
        const __m128i abef_start = abef;
        const __m128i cdgh_start = cdgh;
        __m128i w[4]; // NOLINT(cppcoreguidelines-pro-type-member-init)
        for (std::size_t i = 0; i < 4; ++i) {
            w[i] = _mm_shuffle_epi8(
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(blocks + (16 * i))), byte_swap);
        }
        x86_rounds(abef, cdgh, w, std::make_index_sequence<16>{});
        abef = _mm_add_epi32(abef, abef_start);
        cdgh = _mm_add_epi32(cdgh, cdgh_start);
    }
    const __m128i feba = _mm_shuffle_epi32(abef, 0x1B);
    const __m128i dchg = _mm_shuffle_epi32(cdgh, 0xB1);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(state.data()), _mm_blend_epi16(feba, dchg, 0xF0));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(state.data() + 4), _mm_alignr_epi8(dchg, feba, 8));
}

// NOLINTEND(portability-simd-intrinsics)
#endif // DEGITX_HAS_X86_SHA

// --- ARMv8 SHA-256 instructions --------------------------------------------------------------
//
// The state is a b c d / e f g h as two vectors in natural order. Each group of four rounds
// uses one schedule vector, then extends it for the group four ahead (sha256su0 / sha256su1).

#if DEGITX_HAS_ARM_SHA
// NOLINTBEGIN(portability-simd-intrinsics): as above

template <std::size_t Group>
DEGITX_TARGET_ARM_SHA DEGITX_FORCEINLINE void arm_group(uint32x4_t& abcd, uint32x4_t& efgh,
                                                        uint32x4_t (&w)[4]) noexcept {
    const uint32x4_t current = w[Group % 4];
    const uint32x4_t input = vaddq_u32(current, vld1q_u32(kRoundConstants.data() + (4 * Group)));
    if constexpr (Group < 12) {
        w[Group % 4] = vsha256su1q_u32(vsha256su0q_u32(current, w[(Group + 1) % 4]),
                                       w[(Group + 2) % 4], w[(Group + 3) % 4]);
    }
    const uint32x4_t abcd_before = abcd;
    abcd = vsha256hq_u32(abcd, efgh, input);
    efgh = vsha256h2q_u32(efgh, abcd_before, input);
}

template <std::size_t... Group>
DEGITX_TARGET_ARM_SHA DEGITX_FORCEINLINE void
arm_rounds(uint32x4_t& abcd, uint32x4_t& efgh, uint32x4_t (&w)[4],
           std::index_sequence<Group...> /*groups*/) noexcept {
    (arm_group<Group>(abcd, efgh, w), ...);
}

DEGITX_TARGET_ARM_SHA void compress_arm(State& state, const std::byte* blocks,
                                        std::size_t count) noexcept {
    uint32x4_t abcd = vld1q_u32(state.data());
    uint32x4_t efgh = vld1q_u32(state.data() + 4);
    for (; count != 0; --count, blocks += Sha256::kBlockSize) {
        const uint32x4_t abcd_start = abcd;
        const uint32x4_t efgh_start = efgh;
        uint32x4_t w[4]; // NOLINT(cppcoreguidelines-pro-type-member-init)
        for (std::size_t i = 0; i < 4; ++i) {
            // Big-endian words: reverse the bytes of each 32-bit lane.
            w[i] = vreinterpretq_u32_u8(
                vrev32q_u8(vld1q_u8(reinterpret_cast<const std::uint8_t*>(blocks + (16 * i)))));
        }
        arm_rounds(abcd, efgh, w, std::make_index_sequence<16>{});
        abcd = vaddq_u32(abcd, abcd_start);
        efgh = vaddq_u32(efgh, efgh_start);
    }
    vst1q_u32(state.data(), abcd);
    vst1q_u32(state.data() + 4, efgh);
}

// NOLINTEND(portability-simd-intrinsics)
#endif // DEGITX_HAS_ARM_SHA

// --- Selection -------------------------------------------------------------------------------

Kernel select_kernel() noexcept {
#if DEGITX_HAS_X86_SHA
    const degitx::detail::CpuFeatures& cpu = degitx::detail::cpu_features();
    if (cpu.sha && cpu.ssse3 && cpu.sse41) {
        return &compress_x86;
    }
#elif DEGITX_HAS_ARM_SHA
    if (degitx::detail::cpu_features().arm_sha2) {
        return &compress_arm;
    }
#endif
    return &compress_portable;
}

// A function-local static rather than a global: other static initializers may hash before this
// translation unit's globals would be initialized.
Kernel kernel() noexcept {
    static const Kernel kKernel = select_kernel();
    return kKernel;
}

} // namespace

void Sha256::update(std::span<const std::byte> data) noexcept {
    detail::absorb(
        buffer_, buffered_, length_, data,
        [this](const std::byte* blocks, std::size_t count) { kernel()(state_, blocks, count); });
}

Sha256::Digest Sha256::finish() noexcept {
    detail::pad_and_finish<kBlockSize, 8>(
        buffer_, buffered_, length_,
        [this](const std::byte* blocks, std::size_t count) { kernel()(state_, blocks, count); });
    Digest digest; // NOLINT(cppcoreguidelines-pro-type-member-init)
    for (std::size_t i = 0; i < state_.size(); ++i) {
        write_be(digest.data() + (4 * i), state_[i]);
    }
    reset();
    return digest;
}

Sha256::Digest Sha256::hash(std::span<const std::byte> data) noexcept {
    Sha256 hasher;
    hasher.update(data);
    return hasher.finish();
}

namespace detail {

void sha256_compress(std::array<std::uint32_t, 8>& state,
                     std::span<const std::byte> blocks) noexcept {
    DEGITX_ASSERT(blocks.size() % Sha256::kBlockSize == 0);
    kernel()(state, blocks.data(), blocks.size() / Sha256::kBlockSize);
}

void sha256_compress_portable(std::array<std::uint32_t, 8>& state,
                              std::span<const std::byte> blocks) noexcept {
    DEGITX_ASSERT(blocks.size() % Sha256::kBlockSize == 0);
    compress_portable(state, blocks.data(), blocks.size() / Sha256::kBlockSize);
}

bool sha256_is_hardware() noexcept {
    return kernel() != &compress_portable;
}

} // namespace detail
} // namespace degitx::crypto
