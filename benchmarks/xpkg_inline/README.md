# xpkg_inline: cross-package inlining bench (G0.3)

Runtime bench for `docs/architecture/xpkg-inline.md`. `app` calls the same helpers three ways:
same module (`_m`), other module of the same package (`_l`, `src/local.cx`), and a path dependency
(`_p`, package `pa`). `std_*` rows time std helpers (utf8 validate, `StringView.trim_end`,
SipHash13) called from user code.

Run (paired A/B on one host minute, min of 15; the host is shared, compare ratios only):

    crux build --manifest-path benchmarks/xpkg_inline/app/crux.toml --release --offline
    for i in $(seq 1 15); do benchmarks/xpkg_inline/app/.crux/build/release/app.exe; done \
      | awk '{if(!($1 in m)||$2<m[$1])m[$1]=$2} END{for(k in m)print k,m[k]}'

Each line prints `<case> <µs> us <checksum>`. Gates (§7): `scan_p / scan_m <= 1.05`, `std_*` within
1.05 of the baseline compiler. Obj guards for the same shapes live in `tests/test_project.py`
(`test_xpkg_inline_*`).
