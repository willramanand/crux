#include "codegen/cgu.hpp"

#include "crux.hpp"

namespace crux {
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
        Cgu cgu;
        cgu.unit = index;
        const auto& functions = program.units[index]->module.functions;
        cgu.fns.reserve(functions.size());
        for (const auto& f : functions) {
            cgu.fns.push_back({index, &f});
        }
        result.cgus.push_back(std::move(cgu));
    }
    return result;
}
} // namespace crux
