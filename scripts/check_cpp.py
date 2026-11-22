"""Formatting and clang-tidy gate using the configured host compilation database."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def cmake_cache(build):
    path=build/"CMakeCache.txt"
    if not path.exists(): return {}
    values={}
    for line in path.read_text(encoding="utf-8").splitlines():
        if line and not line.startswith(("#","//")) and "=" in line:
            key,value=line.split("=",1); values[key.split(":",1)[0]]=value
    return values


def find_tool(name, override, cache):
    if override:
        path=Path(override).expanduser()
        if path.is_file(): return str(path.resolve())
        resolved=shutil.which(override)
        if resolved: return resolved
        raise RuntimeError(f"tool not found: {override}")
    candidates=[]
    configured=cache.get("CRUX_CLANG") or cache.get("COVAL_CLANG") or cache.get("CAIRN_CLANG")  # rename-crux:keep
    if configured:
        directory=Path(configured).parent
        candidates.extend((directory/(name+".exe"), directory/(name+"-23"), directory/name))
    if os.name=="nt":
        candidates.append(Path(os.environ.get("ProgramFiles","C:/Program Files"))/"LLVM/bin"/(name+".exe"))
    else:
        candidates.append(ROOT/"build-linux-tools/root/usr/bin"/(name+"-23"))
    for candidate in candidates:
        if candidate.is_file(): return str(candidate)
    for candidate in (name+"-23",name):
        resolved=shutil.which(candidate)
        if resolved: return resolved
    raise RuntimeError(f"{name} is missing; install LLVM 23 tools or use scripts/setup-linux-quality.sh on Ubuntu")


# Headers the build generates (not configure): clang-tidy cannot parse sources without them.
GENERATED_HEADERS=("generated/build_id.hpp",)
BUILD_FIRST="run the build first (scripts/build.ps1 -SkipTests or scripts/build-linux.sh --skip-tests)"


def ensure_generated(build):
    """Build missing generated headers (Ninja file targets; a stale build.ninja is regenerated
    first, which also refreshes compile_commands.json), else fail with a clear message."""
    missing=[name for name in GENERATED_HEADERS if not (build/name).is_file()]
    if not missing: return
    print(f"Generating {', '.join(missing)} in {build}",flush=True)
    cmake=shutil.which("cmake")
    result=subprocess.run([cmake,"--build",str(build),"--target",*missing],cwd=ROOT) if cmake else None
    still=[name for name in GENERATED_HEADERS if not (build/name).is_file()]
    if result is None or result.returncode or still:
        raise RuntimeError(f"missing generated header {build/(still or missing)[0]}; {BUILD_FIRST}")


def run(command, env=None):
    result=subprocess.run(command,cwd=ROOT,env=env)
    if result.returncode:
        raise RuntimeError(f"{Path(command[0]).name} failed (exit {result.returncode})")


def tidy_files(command, sources, build, env, root=ROOT):
    """Runs clang-tidy (`command` + source + -p build) on every source, then raises once naming
    every failing file, not just the first: one red file used to hide the rest."""
    failed=[]
    for source in sources:
        print(f"Checking {source.relative_to(root)}",flush=True)
        result=subprocess.run([*command,str(source),"-p",str(build),"--quiet"],cwd=root,env=env)
        if result.returncode: failed.append(source.relative_to(root).as_posix())
    if failed:
        raise RuntimeError(f"clang-tidy failed in {len(failed)} file(s):\n"+"\n".join(f"  {name}" for name in failed))


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir",type=Path,default=ROOT/("build" if os.name=="nt" else "build-linux"))
    parser.add_argument("--fix-format",action="store_true",help="format project C++ files before checking")
    parser.add_argument("--require-committed",action="store_true",help="pre-push mode: check the exact committed source")
    selection=parser.add_mutually_exclusive_group()
    selection.add_argument("--format-only",action="store_true")
    selection.add_argument("--tidy-only",action="store_true")
    parser.add_argument("--clang-format")
    parser.add_argument("--clang-tidy")
    args=parser.parse_args()
    if args.require_committed and args.fix_format:
        parser.error("--fix-format cannot be combined with --require-committed")
    if args.require_committed:
        checked_paths=["src","tests",".clang-format",".clang-tidy","CMakeLists.txt","scripts/check_cpp.py","scripts/check-cpp.ps1",".githooks/pre-push"]
        result=subprocess.run(["git","diff","--quiet","HEAD","--",*checked_paths],cwd=ROOT)
        if result.returncode:
            raise RuntimeError("commit or stash C++/quality configuration changes before pushing; the gate must check the committed source")
        untracked=subprocess.check_output(["git","ls-files","--others","--exclude-standard","--","src","tests"],cwd=ROOT,text=True)
        if untracked.strip(): raise RuntimeError("untracked source files must be committed before pushing")
    build=args.build_dir.resolve(); cache=cmake_cache(build)
    project_files=sorted(path for directory in (ROOT/"src",ROOT/"tests") for path in directory.rglob("*") if path.is_file())
    sources=[path for path in project_files if path.suffix.lower() in {".cpp",".cc",".cxx"}]
    headers=[path for path in project_files if path.suffix.lower() in {".h",".hpp",".hh",".hxx"} or path.name.endswith((".h.in",".hpp.in"))]
    if not args.tidy_only:
        formatter=find_tool("clang-format",args.clang_format,cache)
        run([formatter,"--version"])
        if args.fix_format: run([formatter,"-i","--style=file",*map(str,sources+headers)])
        run([formatter,"--dry-run","--Werror","--style=file",*map(str,sources+headers)])
    if not args.format_only:
        if not (build/"compile_commands.json").is_file():
            raise RuntimeError(f"missing {build/'compile_commands.json'}; {BUILD_FIRST}")
        ensure_generated(build)
        tidy=find_tool("clang-tidy",args.clang_tidy,cache)
        run([tidy,"--version"])
        env=dict(os.environ)
        if os.name=="nt" and cache.get("CRUX_HOST_INCLUDE"):
            env["INCLUDE"]=cache["CRUX_HOST_INCLUDE"]
        tidy_files([tidy],sources,build,env)
    if args.format_only: print("C++ formatting checks passed.")
    elif args.tidy_only: print("clang-tidy checks passed.")
    else: print("C++ formatting and clang-tidy checks passed.")


if __name__=="__main__":
    try: main()
    except (OSError,RuntimeError) as error:
        print(error,file=sys.stderr); sys.exit(1)
