// extern "C" shim over the C++ backtest kernel (src/cpp/backtest_core.hpp, used read-only) for ctypes.
// The kernel takes a bt::Dataset (std::vectors), so a dataset handle is materialized ONCE
// (tlb_cpp_dataset_wrap copies the caller's numpy buffers; tlb_cpp_dataset_gen generates natively);
// every run call then passes only the handle and output pointers (no per-call copies).
#include <cstdint>
#include <cstring>
#include <string>
#include <new>
#include "backtest_core.hpp"

extern "C" {

void* tlb_cpp_dataset_wrap(const double* high, const double* low, const double* close,
                           const uint32_t* volume, uint64_t bars) {
    auto* d = new (std::nothrow) bt::Dataset(static_cast<size_t>(bars));
    if (!d) return nullptr;
    std::memcpy(d->high.data(), high, bars * sizeof(double));
    std::memcpy(d->low.data(), low, bars * sizeof(double));
    std::memcpy(d->close.data(), close, bars * sizeof(double));
    std::memcpy(d->volume.data(), volume, bars * sizeof(uint32_t));
    return d;
}

void* tlb_cpp_dataset_gen(const char* name, uint64_t bars) {
    auto* d = new (std::nothrow) bt::Dataset(0);
    if (!d) return nullptr;
    if (!bt::gen_dataset(std::string(name), static_cast<size_t>(bars), *d)) { delete d; return nullptr; }
    return d;
}

// copy a handle's arrays out (e.g. to compare with Python's generator); any pointer may be null
void tlb_cpp_dataset_export(void* h, double* high, double* low, double* close, uint32_t* volume) {
    auto* d = static_cast<bt::Dataset*>(h);
    size_t B = d->size();
    if (high) std::memcpy(high, d->high.data(), B * sizeof(double));
    if (low) std::memcpy(low, d->low.data(), B * sizeof(double));
    if (close) std::memcpy(close, d->close.data(), B * sizeof(double));
    if (volume) std::memcpy(volume, d->volume.data(), B * sizeof(uint32_t));
}

uint64_t tlb_cpp_dataset_bars(void* h) { return static_cast<bt::Dataset*>(h)->size(); }

void tlb_cpp_dataset_free(void* h) { delete static_cast<bt::Dataset*>(h); }

// strategies [start, start+count): out_i[3k..3k+2] = trades, wins, losses; out_f[2k..2k+1] = equity, max_dd
void tlb_cpp_run_strategies(void* h, uint32_t start, uint32_t count, int64_t* out_i, double* out_f) {
    const auto& d = *static_cast<const bt::Dataset*>(h);
    for (uint32_t k = 0; k < count; ++k) {
        bt::StratResult r = bt::run_strategy(static_cast<int>(start + k), d);
        out_i[3 * k] = r.trades; out_i[3 * k + 1] = r.wins; out_i[3 * k + 2] = r.losses;
        out_f[2 * k] = r.final_equity; out_f[2 * k + 1] = r.max_dd;
    }
}

}  // extern "C"
