// Prints what tests/test_layout.py checks against clang: each target's triple and datalayout
// (src/target.cpp), and an LLVM IR body asking LLVM for the alloc size and ABI alignment of a
// corpus of IR types, with IrTypes' own answers as `; expect` lines. Lowering bakes these sizes
// into literal memcpy lengths (fast-builds step 6 (e)), so they must match every datalayout.
#include "lowering/builder.hpp"
#include "target.hpp"

#include <cstdio>
#include <exception>
#include <string>
#include <vector>

using namespace crux::lowering;

int main() {
    try {
        for (const auto& target : crux::target_descriptions()) {
            std::printf("target %s %s\n", target.llvm_triple, target.llvm_datalayout);
        }
        IrTypes t;
        const std::vector<IrType> scalars = {t.i1(),  t.i8(),  t.integer(16),
                                             t.i32(), t.i64(), t.integer(128),
                                             t.f32(), t.f64(), t.ptr()};
        std::vector<IrType> corpus = scalars;
        for (auto a : scalars) {
            corpus.push_back(t.array(3, a));
            corpus.push_back(t.literal({t.i1(), a}, true)); // optional
            corpus.push_back(t.literal({t.i8(), a, t.i8()}, false));
            corpus.push_back(t.array(2, t.literal({a, t.i8()}, false)));
            for (auto b : scalars) {
                corpus.push_back(t.literal({a, b}, false));
                corpus.push_back(t.literal({t.i8(), t.literal({a, b}, false)}, false));
                corpus.push_back(
                    t.literal({t.i32(), t.literal({a}, false), t.literal({b}, false)}, true));
            }
        }
        corpus.push_back(t.literal({}, false));
        corpus.push_back(t.literal({t.i8(), t.literal({}, false), t.i64()}, false));
        corpus.push_back(t.array(0, t.i64()));
        corpus.push_back(t.array(5, t.array(3, t.i1())));
        for (size_t i = 0; i < corpus.size(); ++i) {
            const auto text = corpus[i].text();
            std::printf("; expect %zu %llu %llu %s\n", i,
                        static_cast<unsigned long long>(t.alloc_size(corpus[i])),
                        static_cast<unsigned long long>(t.alignment(corpus[i])), text.c_str());
            std::printf("define i64 @size%zu() {\n  %%p = getelementptr %s, ptr null, i64 1\n"
                        "  %%v = ptrtoint ptr %%p to i64\n  ret i64 %%v\n}\n",
                        i, text.c_str());
            std::printf("define i64 @align%zu() {\n"
                        "  %%p = getelementptr { i8, %s }, ptr null, i64 0, i32 1\n"
                        "  %%v = ptrtoint ptr %%p to i64\n  ret i64 %%v\n}\n",
                        i, text.c_str());
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "layout-probe: %s\n", error.what());
        return 1;
    }
    return 0;
}
