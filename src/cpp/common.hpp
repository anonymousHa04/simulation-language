// Shared helpers: xorshift32 RNG, bit formatting, FNV-1a, monotonic clock.
#pragma once
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace bench {

struct XorShift32 {
    uint32_t state;
    explicit XorShift32(uint32_t seed) : state(seed) {}
    inline uint32_t next() {
        uint32_t x = state;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        state = x;
        return x;
    }
    inline double f64() { return static_cast<double>(next() >> 8) / 16777216.0; }
};

inline std::string bits(double d) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%016llx",
                  static_cast<unsigned long long>(std::bit_cast<uint64_t>(d)));
    return buf;
}

inline std::string fmt(const char* f, double d) {
    char buf[64];
    std::snprintf(buf, sizeof buf, f, d);
    return buf;
}

inline uint32_t fnv1a32(const uint8_t* p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}
inline uint32_t fnv1a32(std::string_view s) {
    return fnv1a32(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

inline int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace bench
