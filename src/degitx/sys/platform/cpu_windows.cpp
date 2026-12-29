#include <degitx/core/platform.hpp>
#include <degitx/sys/cpu.hpp>
#include <degitx/sys/error.hpp>
#include <degitx/sys/platform/cpu_platform.hpp>
#include <degitx/sys/platform/windows.hpp>
#include <degitx/sys/thread.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <span>
#include <vector>

namespace degitx::sys {
namespace {

constexpr int kGroupSize = 64; // logical CPUs per processor group (bits in KAFFINITY)

// The variable-length records of GetLogicalProcessorInformationEx, 8-byte aligned.
std::vector<std::uint64_t> processor_records(LOGICAL_PROCESSOR_RELATIONSHIP relationship) {
    DWORD length = 0;
    ::GetLogicalProcessorInformationEx(relationship, nullptr, &length);
    if (::GetLastError() != ERROR_INSUFFICIENT_BUFFER || length == 0) {
        return {};
    }
    std::vector<std::uint64_t> buffer((length + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t));
    if (::GetLogicalProcessorInformationEx(
            relationship, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data()),
            &length) == 0) {
        return {};
    }
    buffer.resize((length + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t));
    return buffer;
}

template <class Visit>
void for_each_record(const std::vector<std::uint64_t>& buffer, Visit visit) {
    const auto* bytes = reinterpret_cast<const std::byte*>(buffer.data());
    const std::size_t size = buffer.size() * sizeof(std::uint64_t);
    for (std::size_t offset = 0; offset < size;) {
        const auto* record =
            reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(bytes + offset);
        if (record->Size == 0) {
            break;
        }
        visit(*record);
        offset += record->Size;
    }
}

struct Cache {
    BYTE level;
    PROCESSOR_CACHE_TYPE type;
    std::uint64_t size;
    WORD group;
    KAFFINITY mask;
};

} // namespace

void detail::detect_cpu_features(CpuInfo& info) {
#if DEGITX_ARCH_X86_FAMILY
    detect_x86_features(info);
#else
    info.arch = CpuArch::arm64;
    info.brand = registry_string("HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                                 "ProcessorNameString");
    CpuFeatureSet& f = info.features;
    const auto present = [](DWORD feature) {
        return ::IsProcessorFeaturePresent(feature) != 0;
    };
    f.set(CpuFeature::neon, present(PF_ARM_V8_INSTRUCTIONS_AVAILABLE));
    f.set(CpuFeature::crc32, present(PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE));
    const bool crypto = present(PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE);
    f.set(CpuFeature::aes, crypto);
    f.set(CpuFeature::pmull, crypto);
    f.set(CpuFeature::sha1, crypto);
    f.set(CpuFeature::sha2, crypto);
    f.set(CpuFeature::atomics, present(PF_ARM_V81_ATOMIC_INSTRUCTIONS_AVAILABLE));
    f.set(CpuFeature::dotprod, present(PF_ARM_V82_DP_INSTRUCTIONS_AVAILABLE));
#ifdef PF_ARM_SVE_INSTRUCTIONS_AVAILABLE
    f.set(CpuFeature::sve, present(PF_ARM_SVE_INSTRUCTIONS_AVAILABLE));
#endif
#ifdef PF_ARM_SVE2_INSTRUCTIONS_AVAILABLE
    f.set(CpuFeature::sve2, present(PF_ARM_SVE2_INSTRUCTIONS_AVAILABLE));
#endif
#endif
}

void detail::detect_cpu_topology(CpuInfo& info) {
    const std::vector<std::uint64_t> records = processor_records(RelationAll);
    std::vector<Cache> caches;
    for_each_record(records, [&](const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX& record) {
        if (record.Relationship == RelationProcessorCore) {
            CpuCore core;
            core.efficiency_class = record.Processor.EfficiencyClass;
            // GroupMask is declared with one element and really holds GroupCount.
            const GROUP_AFFINITY* first = &record.Processor.GroupMask[0];
            const std::span<const GROUP_AFFINITY> masks(first, record.Processor.GroupCount);
            for (const GROUP_AFFINITY& affinity : masks) {
                for (int bit = 0; bit < kGroupSize; ++bit) {
                    if (((affinity.Mask >> static_cast<unsigned>(bit)) & 1U) != 0) {
                        core.logical_cpus.push_back((affinity.Group * kGroupSize) + bit);
                    }
                }
            }
            info.cores.push_back(std::move(core));
        } else if (record.Relationship == RelationCache) {
            const CACHE_RELATIONSHIP& cache = record.Cache;
            caches.push_back({.level = cache.Level,
                              .type = cache.Type,
                              .size = cache.CacheSize,
                              .group = cache.GroupMask.Group,
                              .mask = cache.GroupMask.Mask});
        }
    });
    if (info.cores.empty()) {
        return;
    }
    // Caches as seen by the first CPU of a fastest core.
    const CpuCore* fastest = &info.cores.front();
    for (const CpuCore& core : info.cores) {
        if (core.efficiency_class > fastest->efficiency_class) {
            fastest = &core;
        }
    }
    if (fastest->logical_cpus.empty()) {
        return;
    }
    const int cpu = fastest->logical_cpus.front();
    for (const Cache& cache : caches) {
        if (cache.group != cpu / kGroupSize ||
            ((cache.mask >> static_cast<unsigned>(cpu % kGroupSize)) & 1U) == 0) {
            continue;
        }
        if (cache.level == 1 && (cache.type == CacheData || cache.type == CacheUnified)) {
            info.caches.l1d = cache.size;
        } else if (cache.level == 2) {
            info.caches.l2 = cache.size;
        } else if (cache.level == 3) {
            info.caches.l3 = cache.size;
        }
    }
}

Status set_current_thread_affinity(std::span<const int> cpus) {
    if (cpus.empty()) {
        return Error{Errc::invalid_argument, "thread affinity: no CPUs given"};
    }
    const int group = cpus.front() / kGroupSize;
    KAFFINITY mask = 0;
    for (const int cpu : cpus) {
        if (cpu < 0 || cpu / kGroupSize != group) {
            return Error{Errc::invalid_argument,
                         std::format("thread affinity: CPU {} is negative or in another "
                                     "processor group than CPU {}",
                                     cpu, cpus.front())};
        }
        mask |= KAFFINITY{1} << static_cast<unsigned>(cpu % kGroupSize);
    }
    GROUP_AFFINITY affinity{};
    affinity.Mask = mask;
    affinity.Group = static_cast<WORD>(group);
    if (::SetThreadGroupAffinity(::GetCurrentThread(), &affinity, nullptr) == 0) {
        return last_os_error().with_context("SetThreadGroupAffinity");
    }
    return {};
}

std::optional<int> current_cpu() noexcept {
    PROCESSOR_NUMBER number{};
    ::GetCurrentProcessorNumberEx(&number);
    return (number.Group * kGroupSize) + number.Number;
}

} // namespace degitx::sys
