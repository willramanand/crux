#include "codegen/cgu.hpp"

#include "codegen/instances.hpp"
#include "crux.hpp"

#include <algorithm>

namespace crux {
namespace {
// D36: the source size one bucket covers.
constexpr size_t bucket_bytes = 65536;
} // namespace
O2Cgus o2_cgus() {
    // D-P2.30: per-module CGUs by default; read once (a build partitions twice: emit + build).
    static const O2Cgus value = [] {
        const auto raw = environment_value("CRUX_INTERNAL_O2_CGUS");
        return raw && *raw == "whole" ? O2Cgus::whole : O2Cgus::module;
    }();
    return value;
}
const char* o2_cgus_name(O2Cgus strategy) {
    return strategy == O2Cgus::whole ? "whole" : "module";
}
InstancePlacement instance_placement() {
    // Read once (a build partitions more than once: emit + build).
    static const InstancePlacement value = [] {
        const auto raw = environment_value("CRUX_INTERNAL_INSTANCES");
        return raw && *raw == "copies" ? InstancePlacement::copies : InstancePlacement::owned;
    }();
    return value;
}
Partition partition(const Program& program, int opt_level) {
    Partition result;
    const bool optimize = opt_level > 0;
    const bool whole_program = optimize && o2_cgus() == O2Cgus::whole;
    // P2 b7 / R10: per-unit CGUs own instances (`O0`, `O1`, and `O2` per-module); `O2` still
    // imports small bodies/instances as `internal` copies for cross-unit inlining, while `O1`
    // skips cross-unit body copying for fast compile and clean early cutoff.
    result.instances_owned = !whole_program && instance_placement() == InstancePlacement::owned;
    const bool cross_unit = opt_level >= 2 && o2_cgus() == O2Cgus::module;
    for (size_t index = 0; index < program.units.size(); ++index) {
        const auto& unit = program.units[index];
        auto add_fn = [&](const Function& f) {
            if (!f.generics.empty()) {
                return; // D115: generic bodies lower per instance (R4c c4)
            }
            result.functions.emplace(f.link_name, &f);
            if (cross_unit) {
                result.function_units.emplace(&f, index);
            }
            if (f.async_poll) {
                // R9 step 4: an async fn's state-machine poll lowers beside it.
                result.functions.emplace(f.async_poll->link_name, f.async_poll);
            }
        };
        for (const auto& f : unit->module.functions) {
            add_fn(f);
        }
        for (const auto& fp : unit->module.synthesized_methods) {
            add_fn(*fp);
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
    if (whole_program) {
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
            for (const auto& fp : program.units[index]->module.synthesized_methods) {
                const auto& f = *fp;
                if (!f.generics.empty()) {
                    continue;
                }
                whole.fns.push_back({index, &f});
            }
        }
        result.cgus.push_back(std::move(whole));
        place_instances(program, result);
        return result;
    }
    result.cgus.reserve(program.order.size());
    if (cross_unit) {
        result.unit_buckets.assign(program.units.size(), 1);
        result.std_units.resize(program.units.size(), false);
        for (size_t index = 0; index < program.units.size(); ++index) {
            result.std_units[index] = program.units[index]->shipped_std;
        }
    }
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
        if (cross_unit) {
            result.unit_buckets[index] = buckets;
        }
        for (size_t bucket = 0; bucket < buckets; ++bucket) {
            Cgu cgu;
            cgu.unit = index;
            cgu.bucket = bucket;
            cgu.buckets = buckets;
            result.cgus.push_back(std::move(cgu));
        }
        if (buckets == 1) {
            for (const auto& f : functions) {
                if (!f.generics.empty()) {
                    continue;
                }
                result.cgus[first].fns.push_back({index, &f});
                if (f.async_poll) {
                    result.cgus[first].fns.push_back({index, f.async_poll});
                }
            }
            for (const auto& fp : unit.module.synthesized_methods) {
                const auto& f = *fp;
                if (!f.generics.empty()) {
                    continue;
                }
                result.cgus[first].fns.push_back({index, &f});
            }
        } else {
            // R10.3: greedy LPT bin-packing by function source span weight across `buckets` keeps
            // bucketed units balanced (no hash-modulo tail stragglers) while preserving
            // declaration order inside each bucket and deterministic CGU assignment.
            struct BucketItem {
                const Function* fn;
                size_t order;
                size_t weight;
            };
            std::vector<BucketItem> items;
            items.reserve(functions.size() + unit.module.synthesized_methods.size());
            const auto span_weight = [](const Function& f) -> size_t {
                return f.span.end > f.span.start ? f.span.end - f.span.start : 0;
            };
            const auto add_item = [&](const Function& f) {
                if (!f.generics.empty()) {
                    return;
                }
                size_t w = span_weight(f) + 64;
                if (f.async_poll) {
                    w += span_weight(*f.async_poll);
                }
                items.push_back({&f, items.size(), w});
            };
            for (const auto& f : functions) {
                add_item(f);
            }
            for (const auto& fp : unit.module.synthesized_methods) {
                add_item(*fp);
            }
            std::vector<size_t> order(items.size());
            for (size_t i = 0; i < items.size(); ++i) {
                order[i] = i;
            }
            std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                if (items[a].weight != items[b].weight) {
                    return items[a].weight > items[b].weight;
                }
                return items[a].order < items[b].order;
            });
            std::vector<size_t> bucket_weights(buckets, 0);
            std::vector<size_t> assigned(items.size(), 0);
            for (const size_t i : order) {
                const auto best = std::min_element(bucket_weights.begin(), bucket_weights.end());
                const size_t bucket = static_cast<size_t>(best - bucket_weights.begin());
                assigned[i] = bucket;
                bucket_weights[bucket] += items[i].weight;
            }
            for (size_t i = 0; i < items.size(); ++i) {
                const Function* f = items[i].fn;
                auto& dest = result.cgus[first + assigned[i]].fns;
                dest.push_back({index, f});
                if (f->async_poll) {
                    dest.push_back({index, f->async_poll});
                }
            }
        }
        if (buckets > 1) {
            // Empty buckets are dropped, except that a unit without any function keeps its
            // (empty) bucket 0, so every unit still has a CGU. H4.3: a unit that declares a
            // static also keeps bucket 0, which defines it.
            const bool any_function =
                !functions.empty() || !unit.module.synthesized_methods.empty();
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
    if (cross_unit) {
        result.cross_unit_inline = true;
        for (size_t i = 0; i < result.instances.size(); ++i) {
            result.function_units.emplace(result.instances[i].get(), result.instance_units[i]);
            result.instance_indices.emplace(result.instances[i].get(), i);
        }
    }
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
        for (const auto& fp : unit->module.synthesized_methods) {
            if (fp->conformance_statement && fp->generics.empty()) {
                result.exported.insert(fp.get());
            }
        }
    }
    return result;
}
} // namespace crux
