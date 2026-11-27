#include "codegen/cgu.hpp"

#include "codegen/instances.hpp"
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
            if (!f.generics.empty()) {
                continue; // D115: generic bodies lower per instance (R4c c4)
            }
            result.functions.emplace(f.link_name, &f);
            if (f.async_poll) {
                // R9 step 4: an async fn's state-machine poll lowers beside it.
                result.functions.emplace(f.async_poll->link_name, f.async_poll);
            }
        }
        for (const auto& c : unit->module.constants) {
            result.constants.emplace(c.link_name, &c);
        }
        for (const auto& g : unit->module.globals) {
            if (g.c_extern) {
                result.foreign_globals.emplace(g.link_name.empty() ? g.name : g.link_name, &g);
            }
            if (g.is_static) {
                result.statics.emplace(g.link_name, &g);
            }
        }
    }
    if (optimize) {
        Cgu whole;
        whole.whole_program = true;
        whole.entry = true;
        whole.statics = true;
        for (size_t index : program.order) {
            for (const auto& f : program.units[index]->module.functions) {
                if (!f.generics.empty()) {
                    continue;
                }
                whole.fns.push_back({index, &f});
                if (f.async_poll) {
                    whole.fns.push_back({index, f.async_poll});
                }
            }
        }
        result.cgus.push_back(std::move(whole));
        place_instances(program, result);
        return result;
    }
    result.cgus.reserve(program.order.size());
    for (size_t index : program.order) {
        const auto& unit = *program.units[index];
        const auto& functions = unit.module.functions;
        // D36: a unit over bucket_bytes splits into K = ceil(bytes / bucket_bytes) buckets, a
        // function going to fnv_pair(link_name).first % K (a partition parameter, not security).
        const size_t bytes = unit.source->text.size();
        // ceil as (bytes - 1) / size + 1 (no `bytes + size - 1` overflow); max keeps K >= 1 visible
        // to the analyzer, which cannot bound the division.
        const size_t buckets = std::max<size_t>(1, bytes == 0 ? 0 : (bytes - 1) / bucket_bytes + 1);
        const size_t first = result.cgus.size();
        for (size_t bucket = 0; bucket < buckets; ++bucket) {
            Cgu cgu;
            cgu.unit = index;
            cgu.bucket = bucket;
            cgu.buckets = buckets;
            result.cgus.push_back(std::move(cgu));
        }
        for (const auto& f : functions) {
            if (!f.generics.empty()) {
                continue;
            }
            const size_t bucket = static_cast<size_t>(fnv_pair(f.link_name).first % buckets);
            result.cgus[first + bucket].fns.push_back({index, &f});
            if (f.async_poll) {
                result.cgus[first + bucket].fns.push_back({index, f.async_poll});
            }
        }
        if (buckets > 1) {
            // Empty buckets are dropped, except that a unit without any function keeps its
            // (empty) bucket 0, so every unit still has a CGU. H4.3: a unit that declares a
            // static also keeps bucket 0, which defines it.
            const bool any_function = !functions.empty();
            const bool has_static =
                std::any_of(unit.module.globals.begin(), unit.module.globals.end(),
                            [](const auto& g) { return g.is_static; });
            const auto begin = result.cgus.begin() + static_cast<std::ptrdiff_t>(first);
            const auto kept = std::remove_if(begin, result.cgus.end(), [&](const Cgu& cgu) {
                return cgu.fns.empty() && (any_function || cgu.bucket != 0) &&
                       !(has_static && cgu.bucket == 0);
            });
            result.cgus.erase(kept, result.cgus.end());
        }
        // H4.3: the unit's first kept CGU defines its statics. A bucketed unit of only generic
        // functions and no static can have no CGU left (its instances live in the users' CGUs).
        if (first < result.cgus.size()) {
            result.cgus[first].statics = true;
        }
    }
    // The entry point (and the fault hooks) go to the first CGU of unit 0.
    for (auto& cgu : result.cgus) {
        if (cgu.unit == 0) {
            cgu.entry = true;
            break;
        }
    }
    place_instances(program, result);
    // R4d d1: a vtable (emitted in whichever CGU coerces `&T` to `&I`) points at T's
    // conformance methods, so they are `hidden`. The set depends only on the conformance's own
    // unit, so a cached object of that unit stays valid.
    for (const auto& [key, met] : program.conformance_methods) {
        if (met.first && met.first->generics.empty()) {
            result.exported.insert(met.first);
        }
    }
    for (const auto& unit : program.units) {
        for (const auto& f : unit->module.functions) {
            if (f.conformance_statement && f.generics.empty()) {
                result.exported.insert(&f);
            }
        }
    }
    return result;
}
} // namespace crux
