// V4 pieces shared by simworker and httpserver POST /jobs: a read-only view over bars, a dataset
// cache generating each (dataset, bars) once, and running a contiguous range of strategies.
#pragma once
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "backtest_core.hpp"

namespace v4 {

struct Bars {
    const double *high = nullptr, *low = nullptr, *close = nullptr;
    const uint32_t* volume = nullptr;
    size_t n = 0;
};

inline Bars view(const bt::Dataset& d) { return {d.high.data(), d.low.data(), d.close.data(), d.volume.data(), d.size()}; }

class DatasetCache {
public:
    // nullptr for an unknown dataset name. Generation runs once per key; concurrent callers wait.
    const bt::Dataset* get(const std::string& name, size_t bars) {
        std::shared_ptr<Entry> e;
        {
            std::lock_guard lk(mu_);
            auto& slot = map_[{name, bars}];
            if (!slot) slot = std::make_shared<Entry>();
            e = slot;
        }
        std::call_once(e->once, [&] { e->ok = bt::gen_dataset(name, bars, e->d); });
        return e->ok ? &e->d : nullptr;
    }

private:
    struct Entry {
        std::once_flag once;
        bt::Dataset d{0};
        bool ok = false;
    };
    std::mutex mu_;
    std::map<std::pair<std::string, size_t>, std::shared_ptr<Entry>> map_;
};

inline void run_range(const Bars& b, int start, int count, bt::StratResult* out) {
    for (int k = 0; k < count; ++k) out[k] = bt::run_strategy_raw(start + k, b.high, b.low, b.close, b.volume, b.n);
}

}  // namespace v4
