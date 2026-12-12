# Linux vendor staging

An empty build directory has no vendored archives beside the compiler. On Ubuntu x64 the
SQLite 3.54.1 build also rejects 31 Linux imports. In c-ares 1.34.5, 89 translation units
fail without the Linux feature definitions. Both failures precede the std library tests.

`scripts/vendor_c.py` will select additional recipe imports from the object format reported
for each archive by the existing LLVM symbol check. The same decision applies at build time
and in the standalone check, including cross builds. Keep the common import list unchanged.
The c-ares recipe will supply the Linux feature definitions directly from the pinned release.
Do not run the upstream configuration scripts.

The staging command will validate the cache and build the eleven libraries used by the std
library in dependency order. It will stage the checked archives, license notices and dependency
files under the build directory, using a bounded number of workers. Fetching missing archives
requires an explicit option. Linux tests need the resulting `vendor-stage` beside `cruxc`.

Check the allow-lists with positive and negative COFF and ELF fixtures. Run SQLite and c-ares
offline smoke and clash tests, build and stage from a clean directory, and run the std
documentation examples. The final Linux gate runs the full suite with the staged compiler.
