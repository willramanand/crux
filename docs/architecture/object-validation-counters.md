# Object validation counters

`crux build --timings timings.json` and `cruxc build --timings timings.json` report
the following fields in `counters`. Add `--explain-cache` to see the same three
values on standard error.

| Counter | What it measures |
| --- | --- |
| `object_bytes_reused` | Total size in bytes of the objects accepted for reuse by code generation units (CGUs). Each accepted CGU contributes once. |
| `object_digest_hits` | Number of lookups answered by the stat index. Each hit saves an object read. The caller still checks the digest against its manifest. |
| `object_bytes_streamed` | Object bytes fed to the hashers during validation. Reading a block once for two digests counts once. This includes the validated copy from the global standard library cache. |

The old `object_bytes_rehashed` field included objects whose digest came from the
stat index. Use `object_bytes_reused` for that historical series. Use
`object_bytes_streamed` to measure hashing work.

An input manifest hit reuses the executable. It counts the covered CGUs in
`cgus_reused` but skips individual object validation, so all three fields are
zero. A relink after removing the executable validates each cached object.
When all candidates pass, the reused bytes equal the streamed bytes plus the
sizes of the objects covered by stat hits. Object sizes can differ, so the hit
count alone cannot give the bytes saved.

A failed read contributes the bytes already hashed, even if the compiler must
rebuild the object. A failed local lookup followed by a successful global copy
can therefore stream more bytes than it reuses. A second read to verify a
concurrent writer's copy also counts. A one-byte probe past the expected size
does no hashing. The counters cover CGU lookup and validation in the reported
attempt. They exclude publication of new objects, manifest and executable
checks, and reads during linking. The linker has its own `link_input_bytes`.

## Reproducing the measurements

Run `scripts/benchmark_builds.py` with `--crux-counters` to keep a `counters`
array beside `samples_ms` on each live Crux row. This requires the default
`--command build`. The test command cannot produce a timings file.
Entry positions match across the two arrays. Warm-up and restore builds stay
outside the samples. The flag
also applies to a live baseline. It adds the cost of writing the timings file,
so leave it off when comparing with historical wall times.

```sh
python -I scripts/benchmark_builds.py --crux build/crux --work scratch/objects \
  --out scratch/objects.json --tools crux --sizes 10k --opts O0 --samples 1 \
  --scenarios noop,link-only,one-body,public,cold --crux-counters
```

The stat index accepts an unchanged file only after its timestamps pass the
two-second guard. Hit counts can change with build speed. The exact work gate
in `scripts/perf_gate.py` sets `CRUX_INTERNAL_NO_STAT_CACHE=1` to force streaming.
In those clean fixtures every validated object passes and the two byte counts
match. The timed gate and the benchmark command above use normal cache settings.

In a 10k run with the default backend on both systems, the executable hit
covered 21 CGUs without any object lookup. The first relink streamed all 21
objects. The later edits found the remaining objects in the stat index.
Both hosts were busy, so this table reports work only.

| Build | Windows x64 reused bytes | Linux x64 reused bytes | Digest hits on each host | Bytes streamed on each host |
| --- | ---: | ---: | ---: | --- |
| No change | 0 | 0 | 0 | 0 |
| Relink | 2,130,919 | 2,570,944 | 0 | All reused bytes |
| One body edited | 2,023,761 | 2,441,736 | 20 | 0 |
| Public edit | 1,918,133 | 2,313,840 | 19 | 0 |
| Cold build | 0 | 0 | 0 | 0 |
