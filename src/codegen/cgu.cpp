#include "codegen/cgu.hpp"

#include "crux.hpp"

#include <algorithm>

namespace crux {
namespace {
// D36: the source size one bucket covers.
constexpr size_t bucket_bytes = 65536;
} // namespace
Partition partition(const Program& program, bool optimize) {
    Partition result;
    for (const auto& unit : program.units) {
        for (const auto& f : unit->module.functions) {
            result.functions.emplace(f.link_name, &f);
        }
        for (const auto& c : unit->module.constants) {
            result.constants.emplace(c.link_name, &c);
        }
    }
    if (optimize) {
        Cgu whole;
        whole.whole_program = true;
        whole.entry = true;
        for (size_t index : program.order) {
            for (const auto& f : program.units[index]->module.functions) {
                whole.fns.push_back({index, &f});
            }
        }
        result.cgus.push_back(std::move(whole));
        return result;
    }
    result.cgus.reserve(program.order.size());
    for (size_t index : program.order) {
        const auto& unit = *program.units[index];
        const auto& functions = unit.module.functions;
        // D36: a unit over bucket_bytes splits into K = ceil(bytes / bucket_bytes) buckets, a
        // function going to fnv_pair(link_name).first % K (a partition parameter, not security).
        const size_t bytes = unit.source->text.size();
        const size_t buckets =
            bytes > bucket_bytes ? bytes / bucket_bytes + (bytes % bucket_bytes != 0 ? 1 : 0) : 1;
        const size_t first = result.cgus.size();
        for (size_t bucket = 0; bucket < buckets; ++bucket) {
            Cgu cgu;
            cgu.unit = index;
            cgu.bucket = bucket;
            cgu.buckets = buckets;
            result.cgus.push_back(std::move(cgu));
        }
        for (const auto& f : functions) {
            const size_t bucket =
                buckets == 1 ? 0 : static_cast<size_t>(fnv_pair(f.link_name).first % buckets);
            result.cgus[first + bucket].fns.push_back({index, &f});
        }
        if (buckets > 1) {
            // Empty buckets are dropped; a unit without functions keeps its (empty) bucket 0, so
            // every unit still has a CGU.
            const auto begin = result.cgus.begin() + static_cast<std::ptrdiff_t>(first);
            const auto kept = std::remove_if(begin, result.cgus.end(), [](const Cgu& cgu) {
                return cgu.fns.empty() && cgu.bucket != 0;
            });
            result.cgus.erase(kept, result.cgus.end());
            if (result.cgus.size() > first + 1 && result.cgus[first].fns.empty()) {
                result.cgus.erase(begin);
            }
        }
    }
    // The entry point (and the fault hooks) go to the first CGU of unit 0.
    for (auto& cgu : result.cgus) {
        if (cgu.unit == 0) {
            cgu.entry = true;
            break;
        }
    }
    return result;
}
} // namespace crux
