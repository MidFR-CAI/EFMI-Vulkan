#pragma once
#include <windows.h>
#include <smmintrin.h>

#include <atomic>
#include <cstdint>
#include <cstring>

#include "log.h"

namespace efmivulkan {

struct Stats {
    std::atomic<uint64_t> presents{0}, ecls{0}, maps{0};
    std::atomic<uint64_t> buffersCreated{0}, psosCreated{0};
    std::atomic<uint64_t> copies{0}, copiesHashed{0}, copiesSkippedDynamic{0}, copiesOtherHeap{0};
    std::atomic<uint64_t> bytesHashed{0}, faults{0};
    std::atomic<uint64_t> devices{0};
};
inline Stats g_stats;

// After this many faults the mods stop drawing: a fault part way through a draw can
// leave the game's bindings changed, so carrying on risks a broken or crashing frame.
// F9 tries again.
constexpr uint64_t kFailSafeFaults = 16;
inline std::atomic<bool> g_failSafe{false};
inline std::atomic<uint64_t> g_faultsSinceReset{0};

inline int GuardFilter(const char* where, unsigned long code) {
    if (g_stats.faults.fetch_add(1, std::memory_order_relaxed) < 32)
        LogError("fault 0x%08lx in %s (hook kept running)", code, where);
    if (g_faultsSinceReset.fetch_add(1, std::memory_order_relaxed) + 1 == kFailSafeFaults) g_failSafe.store(true);
    return EXCEPTION_EXECUTE_HANDLER;
}

// Time spent in our own hook logic, by hook (Guard's name): what the layer costs a frame.
struct HookTime {
    std::atomic<const char*> where{nullptr};
    std::atomic<uint64_t> ticks{0}, calls{0};
};
constexpr size_t kHookTimes = 128;
inline HookTime g_hookTimes[kHookTimes];
// On with a file named "timing" in the log folder (read at start): the stats lines then say
// how long our hooks take a frame. Off, nothing is timed.
inline bool TimingOn() {
    static const bool on = GetFileAttributesW((LogDir() + L"\\timing").c_str()) != INVALID_FILE_ATTRIBUTES;
    return on;
}

inline HookTime* HookTimeOf(const char* where) {
    size_t i = (reinterpret_cast<uintptr_t>(where) >> 3) % kHookTimes;
    for (size_t n = 0; n < kHookTimes; ++n, i = (i + 1) % kHookTimes) {
        const char* at = g_hookTimes[i].where.load(std::memory_order_acquire);
        if (at == where) return &g_hookTimes[i];
        if (!at) {
            const char* expected = nullptr;
            if (g_hookTimes[i].where.compare_exchange_strong(expected, where) || expected == where) return &g_hookTimes[i];
        }
    }
    return nullptr;
}

inline uint64_t Ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<uint64_t>(t.QuadPart);
}

// Adds time to a hook's total. Summed per thread and added to the shared totals every 2048
// calls, so no atomics on each call.
inline void AddHookTime(const char* where, uint64_t ticks) {
    struct Pending {
        uint64_t ticks[kHookTimes]{}, calls[kHookTimes]{};
        uint32_t count = 0;
    };
    thread_local Pending pending;
    thread_local const char* lastWhere = nullptr;
    thread_local HookTime* last = nullptr;
    if (where != lastWhere) {
        last = HookTimeOf(where);
        lastWhere = where;
    }
    if (!last) return;
    const size_t i = static_cast<size_t>(last - g_hookTimes);
    pending.ticks[i] += ticks;
    ++pending.calls[i];
    if (++pending.count < 2048) return;
    pending.count = 0;
    for (size_t k = 0; k < kHookTimes; ++k) {
        if (!pending.calls[k]) continue;
        g_hookTimes[k].ticks.fetch_add(pending.ticks[k], std::memory_order_relaxed);
        g_hookTimes[k].calls.fetch_add(pending.calls[k], std::memory_order_relaxed);
        pending.ticks[k] = pending.calls[k] = 0;
    }
}

// The time of a scope, under a name: "  of which ..." for parts of a hook.
struct ScopeTime {
    const char* where;
    uint64_t start;
    explicit ScopeTime(const char* w) : where(w), start(TimingOn() ? Ticks() : 0) {}
    ~ScopeTime() {
        if (start) AddHookTime(where, Ticks() - start);
    }
};

// Copies from memory the game maps for the GPU (write-combined, or video memory across the
// bus), which the CPU reads uncached: small memcpy reads there cost a bus round trip each
// (48 bytes of bones took microseconds). Streaming loads read whole 64-byte lines at once.
inline void ReadGpuMemory(void* dst, const void* src, size_t bytes) {
    const uintptr_t from = reinterpret_cast<uintptr_t>(src);
    if (from % 16) {
        memcpy(dst, src, bytes);
        return;
    }
    auto* out = static_cast<uint8_t*>(dst);
    const auto* in = reinterpret_cast<const __m128i*>(src);
    size_t i = 0;
    for (; i + 64 <= bytes; i += 64, in += 4) {
        const __m128i a = _mm_stream_load_si128(const_cast<__m128i*>(in));
        const __m128i b = _mm_stream_load_si128(const_cast<__m128i*>(in + 1));
        const __m128i c = _mm_stream_load_si128(const_cast<__m128i*>(in + 2));
        const __m128i d = _mm_stream_load_si128(const_cast<__m128i*>(in + 3));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), a);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i + 16), b);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i + 32), c);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i + 48), d);
    }
    for (; i + 16 <= bytes; i += 16, ++in) _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_stream_load_si128(const_cast<__m128i*>(in)));
    if (i < bytes) {
        alignas(16) uint8_t last[16];
        _mm_store_si128(reinterpret_cast<__m128i*>(last), _mm_stream_load_si128(const_cast<__m128i*>(in)));
        memcpy(out + i, last, bytes - i);
    }
}

// Runs our own hook logic so a fault in it can never take the game down.
// The game's call to the original function always stays outside of this.
template <class F>
inline void Guard(const char* where, F&& fn) noexcept {
    const uint64_t start = TimingOn() ? Ticks() : 0;
    __try {
        fn();
    } __except (GuardFilter(where, GetExceptionCode())) {
    }
    // Nested guards count in both: the outer one's time includes the inner one's.
    if (start) AddHookTime(where, Ticks() - start);
}

}  // namespace efmivulkan
