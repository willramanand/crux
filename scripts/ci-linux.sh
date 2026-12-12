#!/usr/bin/env bash
# Linux x64 Release build and one Fast shard. Only write to a fresh scratch tree.
set -euo pipefail
version=${1:-}
case "$version" in
  23.1.6) shard=0; digest=59e14234f145927f982b50627e8bafaf2fca50151b7d973d6a0b40796ddcfe9a ;;
  23.1.7) shard=1; digest=bfee2ae6c504a25959214f4af7bfaa7e29b4aaef54f98f59daa3385449c5baf0 ;;
  *) echo 'Usage: ci-linux.sh 23.1.6|23.1.7' >&2; exit 2 ;;
esac
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
pwsh=$(command -v pwsh) || { echo 'PowerShell 7 is required for the gate tests' >&2; exit 1; }
work=$(mktemp -d "${RUNNER_TEMP:-/tmp}/crux-ci.XXXXXXXX")
echo "Linux x64 Release, Clang $version, Fast shard $shard in $work"
cd "$work"

# A local archive directory permits a repeat without another download. Always
# check the digest of the local copy and never execute a downloaded installer.
fetch() {
  local name=$1 url=$2 hash=$3
  if [[ -n "${CRUX_CI_DOWNLOADS:-}" ]]; then
    cp -- "$CRUX_CI_DOWNLOADS/$name" "$name"
  else
    curl --fail --silent --show-error --location --proto '=https' --proto-redir '=https' \
      --retry 2 --max-time 600 --output "$name" "$url"
  fi
  echo "$hash  $name" | sha256sum --check -
}

bundle="LLVM-$version-Linux-X64"
fetch "llvm-$version.tar.zst" \
  "https://github.com/llvm/llvm-project/releases/download/llvmorg-$version/$bundle.tar.zst" "$digest"
zstd -dc --long=30 "llvm-$version.tar.zst" | tar -xf - --wildcards \
  "$bundle"/bin/{clang,clang++,clang-23,ld.lld,lld,lldb,lldb-server,lldb-argdumper} \
  "$bundle"/bin/llvm-{ar,ranlib,nm,config,symbolizer,dwarfdump,objdump,objcopy,readobj} \
  "$bundle"/lib/{'libLLVM*.a','libPolly*.a','libclang.so*','liblldb.so*','python3.14/*','clang/*'}
bin="$work/$bundle/bin"
lib="$work/$bundle/lib"
export PATH="$bin:$PATH"
# The runtime benchmark also looks for Ubuntu's versioned tool beside clang.
ln -s llvm-objdump "$bin/llvm-objdump-23"

# The releases ship static LLVM components. Produce the shared library cruxc
# opens by absolute path. Keep the C entry points, but omit standalone drivers
# that would register duplicate command line options when the library loads.
"$bin/llvm-config" --link-static --libnames > components
read -r -a libraries < components
"$bin/clang++" -fuse-ld=lld -shared -Wl,-z,defs \
  -Wl,--whole-archive "${libraries[@]/#/$lib/}" -Wl,--no-whole-archive \
  -lrt -ldl -lm -l:libz.so.1 -l:libzstd.so.1 -l:libxml2.so.2 -o "$lib/libLLVM-23.so"

# LLDB's embedded interpreter requires 3.14. Isolate it from the system Python
# that runs CTest and the vendor recipes.
fetch python.tar.gz \
  'https://github.com/actions/python-versions/releases/download/3.14.11-48195171397/python-3.14.11-linux-24.04-x64.tar.gz' \
  ded22299dc644bb22b77e27ab224515d19b8488b8bae5693b1504c1fe0926636
mkdir python
tar -xzf python.tar.gz -C python
{
  echo '#!/usr/bin/env bash'
  printf 'export PYTHONHOME=%q LD_LIBRARY_PATH=%q\n' "$work/python" "$work/python/lib"
  printf "exec %q \"\$@\"\n" "$bin/lldb"
} > "$work/lldb"
chmod +x "$work/lldb"
"$work/lldb" -b -o "script import lldb,sys;print(sys.version)" -o quit

export CRUX_CLANG="$bin/clang" CRUX_CXX="$bin/clang++" CRUX_LLVM_VERSION="$version"
export CRUX_LLVM_AR="$bin/llvm-ar" CRUX_LLVM_NM="$bin/llvm-nm"
export CRUX_BUILD_JOBS=2 CRUX_VENDOR_CACHE="$work/build/vendor-cache"
cmake -S "$repo" -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCRUX_PWSH="$pwsh" \
  -DCMAKE_CXX_COMPILER="$CRUX_CXX" -DCRUX_CLANG="$CRUX_CLANG" -DCRUX_LLVM_VERSION="$version" \
  -DCRUX_LLVM_AR="$CRUX_LLVM_AR" -DCRUX_LLVM_NM="$CRUX_LLVM_NM" \
  -DCRUX_LLD="$bin/ld.lld" -DCRUX_LLDB="$work/lldb" -DCRUX_LLVM_SYMBOLIZER="$bin/llvm-symbolizer" \
  -DCRUX_LLVM_LIBRARY="$lib/libLLVM-23.so" -DCRUX_LIBCLANG_LIBRARY="$lib/libclang.so"
cmake --build build --parallel "$CRUX_BUILD_JOBS"
python3 -I "$repo/scripts/stage_vendors.py" "$work/build" --fetch
python3 -I "$repo/scripts/ci_linux_fast.py" "$work/build" "$shard"
