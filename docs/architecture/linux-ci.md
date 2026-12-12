# Linux push checks

The Linux release build has broken on changes that passed the Windows checks.
On each branch push, run the Release build from G12 and the Fast CTest selection
from G2 in two Ubuntu 24.04 x64 jobs. The older patch is the documented Linux
baseline. Check the next patch separately so that a working local installation
does not hide an incompatible update.

## Design

- `.github/workflows/linux.yml` limits each job's lifetime, cancels superseded
  runs on the same branch and grants read access to repository contents.
- `scripts/ci-linux.sh` uses a fresh directory outside the source tree. Check
  every toolchain archive before extraction. Explicitly select the compiler,
  linker, debugger, shared libraries and archive tools from the same release.
  Build all targets and stage the eleven standard library dependencies through
  the same verified recipes used by local Linux builds.
- Split the Fast tests between the patches. Verify the union against CTest's
  own inventory, require nonempty shards and exercise native and LLVM code
  generation with both toolchains. The three Fast-only compiler smoke shards
  require `-C Fast` in addition to the label filter.

## Local reproduction

On Ubuntu 24.04 x64, use Bash, curl, zstd, GNU tar, CMake 3.26 or newer,
Ninja, the native GCC and libc development files, Python 3.11 or newer,
PowerShell 7, and the system zlib, zstd and libxml2 shared libraries. Run each command in a separate
job or one at a time.

```bash
bash scripts/ci-linux.sh 23.1.6
bash scripts/ci-linux.sh 23.1.7
```

Each invocation prints its scratch directory under `RUNNER_TEMP` or `/tmp`.
Keep that directory outside the checkout. Hosted runners discard it when the
job ends. An optional absolute `CRUX_CI_DOWNLOADS` directory can supply
`llvm-23.1.6.tar.zst`, `llvm-23.1.7.tar.zst` and `python.tar.gz` under those
names. The vendor recipes still need network access on a cold build.

## Toolchain pins

Use the Linux X64 Zstandard archives from the upstream LLVM releases
[23.1.6](https://github.com/llvm/llvm-project/releases/tag/llvmorg-23.1.6)
and [23.1.7](https://github.com/llvm/llvm-project/releases/tag/llvmorg-23.1.7).
The Ubuntu package feed rotates old patch releases. The release archives keep
both available. They supply static LLVM components, so the script links those
components into the shared library that the compiler loads. LLDB alone uses
the [Ubuntu 24.04 x64 Python 3.14.11 runtime](https://github.com/actions/python-versions/releases/tag/3.14.11-48195171397).
No host installation changes are needed.

When moving the pins, check the release asset digests, the interpreter version
required by LLDB and the sanitizer archive names. Update the workflow matrix
and script together. Keep the exact Clang version check in CMake. Verify
both Fast selections and run the full Linux suite before moving the baseline.

## Verification

Build from both pinned archives on Ubuntu x64. Run both Fast selections, compare
their test names with the unfiltered Fast list and check that a bad hash and
unsupported version stop before extraction. Confirm both hosted jobs after the
first push. Keep the full Linux suite as a separate gate. Its last build and test
directories used 41 GiB, above the [standard hosted runner disk allowance](https://docs.github.com/en/actions/reference/runners/github-hosted-runners).

## Implementation notes

Ubuntu puts the architecture in the ASan archive name. Upstream puts it in the
directory. The link capture accepts both. The Linux panic path checks for the
public libFuzzer driver because upstream makes its internal presence marker
local. The existing project test checks that a panic still leaves an artifact.

On Ubuntu 24.04 under WSL, both Release builds and cold vendor stages succeeded.
The first run used 6.5 and 5.4 GiB including toolchain downloads. The hosted
image also includes PowerShell. Require both PowerShell tests to prevent a local
run without them from hiding a platform difference. The Fast list then has 158
names. Both jobs run the LLVM, s09 lowering, ASan and vendor staging checks and
split the remaining tests. The optional editor grammar test reports a skip when
its npm packages are absent. Hosted timings and runner compatibility still need
confirmation on the first push.
