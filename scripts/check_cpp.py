"""Formatting and clang-tidy gate using the configured host compilation database."""
import argparse
import os
from pathlib import Path
import re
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


BUILD_FIRST="run the build first (scripts/build.ps1 -SkipTests or scripts/build-linux.sh --skip-tests)"


def ensure_generated(build):
    """Build missing generated headers (Ninja file targets; a stale build.ninja is regenerated
    first, which also refreshes compile_commands.json), else fail with a clear message."""
    # Multi-config compilation databases have one command per source and
    # configuration. Each command searches a different generated directory.
    configs=cmake_cache(build).get("CMAKE_CONFIGURATION_TYPES","").split(";")
    headers=[(Path("generated")/config/"build_id.hpp").as_posix() for config in configs]
    missing=[name for name in headers if not (build/name).is_file()]
    if not missing: return
    print(f"Generating {', '.join(missing)} in {build}",flush=True)
    cmake=shutil.which("cmake")
    result=subprocess.run([cmake,"--build",str(build),"--target",*missing],cwd=ROOT) if cmake else None
    still=[name for name in headers if not (build/name).is_file()]
    if result is None or result.returncode or still:
        raise RuntimeError(f"missing generated header {build/(still or missing)[0]}; {BUILD_FIRST}")


def run(command, env=None):
    result=subprocess.run(command,cwd=ROOT,env=env)
    if result.returncode:
        raise RuntimeError(f"{Path(command[0]).name} failed (exit {result.returncode})")


def default_tidy_jobs():
    """CRUX_TIDY_JOBS, else half the logical CPUs (clang-tidy is one thread per file; the host is shared)."""
    configured=os.environ.get("CRUX_TIDY_JOBS")
    if configured:
        jobs=int(configured)
        if jobs<1: raise RuntimeError(f"CRUX_TIDY_JOBS={configured}: must be >= 1")
        return jobs
    return max(1,(os.cpu_count() or 2)//2)


def tidy_files(command, sources, build, env, root=ROOT, jobs=1):
    """Runs clang-tidy (`command` + source + -p build) on every source, `jobs` at a time, then raises
    once naming every failing file, not just the first: one red file used to hide the rest.
    Largest sources start first (checker.cpp alone is ~1/3 of the serial time) so the pool drains
    evenly; each file's output is buffered and printed whole, in start order (T2, D-T2.1)."""
    import concurrent.futures
    ordered=sorted(sources,key=lambda path: -path.stat().st_size)  # stable: equal sizes keep their order
    def check(source):
        result=subprocess.run([*command,str(source),"-p",str(build),"--quiet"],cwd=root,env=env,
                              stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
        return result.returncode,result.stdout.decode("utf-8",errors="replace")
    failed=[]
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1,jobs)) as pool:
        futures=[pool.submit(check,source) for source in ordered]
        for source,future in zip(ordered,futures):
            code,output=future.result()
            print(f"Checking {source.relative_to(root)}",flush=True)
            if output: sys.stdout.write(output if output.endswith("\n") else output+"\n")
            sys.stdout.flush()
            if code: failed.append(source.relative_to(root).as_posix())
    if failed:
        raise RuntimeError(f"clang-tidy failed in {len(failed)} file(s):\n"+"\n".join(f"  {name}" for name in failed))


# Files whose change can alter the tidy result of any source: the step scope falls back to every source.
# Any CMakeLists.txt or *.cmake counts too (compile flags / definitions land in compile_commands.json).
TIDY_GLOBAL_INPUTS={".clang-tidy","CMakeLists.txt","scripts/check_cpp.py"}


def global_tidy_input(name):
    return name in TIDY_GLOBAL_INPUTS or name.endswith(("/CMakeLists.txt",".cmake"))


INCLUDE=re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]',re.M)


def changed_scope(sources,ref,root=ROOT):
    """Sources to tidy in step mode: changed sources, plus every source that includes (directly or through other
    project headers) a changed header. Any global tidy input changed -> all sources."""
    base=subprocess.check_output(["git","merge-base",ref,"HEAD"],cwd=root,text=True).strip()
    changed={line.strip() for line in subprocess.check_output(["git","diff","--name-only",base,"--"],cwd=root,text=True).splitlines() if line.strip()}
    changed|={line.strip() for line in subprocess.check_output(["git","ls-files","--others","--exclude-standard","--","src","tests"],cwd=root,text=True).splitlines() if line.strip()}
    if any(global_tidy_input(name) for name in changed):
        print(f"clang-tidy scope: all {len(sources)} sources (global tidy input changed since {ref})")
        return sources
    project=[path for directory in (root/"src",root/"tests") for path in directory.rglob("*") if path.is_file()]
    includes={}
    for path in project:
        if path.suffix.lower() in {".cpp",".cc",".cxx",".h",".hpp",".hh",".hxx",".in"}:
            includes[path]={Path(name).name for name in INCLUDE.findall(path.read_text(encoding="utf-8",errors="replace"))}
    dirty={Path(name).name for name in changed if Path(name).suffix.lower() in {".h",".hpp",".hh",".hxx",".in"}}
    grew=True
    while grew:  # headers that include a dirty header are dirty too
        grew=False
        for path,names in includes.items():
            if path.suffix.lower()!=".cpp" and path.name not in dirty and names&dirty:
                dirty.add(path.name); grew=True
    picked=[path for path in sources if path.relative_to(root).as_posix() in changed or includes.get(path,set())&dirty]
    print(f"clang-tidy scope: {len(picked)} of {len(sources)} sources (changed since {ref})")
    return picked


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir",type=Path,default=ROOT/("build" if os.name=="nt" else "build-linux"))
    parser.add_argument("--fix-format",action="store_true",help="format project C++ files before checking")
    parser.add_argument("--require-committed",action="store_true",help="pre-push mode: check the exact committed source")
    selection=parser.add_mutually_exclusive_group()
    selection.add_argument("--format-only",action="store_true")
    selection.add_argument("--tidy-only",action="store_true")
    parser.add_argument("--changed-since",metavar="REF",help="step mode: clang-tidy only sources changed since the merge base "
                        "with REF, plus sources that include a changed header (format still checks every file; .githooks/pre-push passes the pushed range's base)")
    parser.add_argument("--clang-format")
    parser.add_argument("--clang-tidy")
    parser.add_argument("--jobs",type=int,help="clang-tidy processes at once (default $CRUX_TIDY_JOBS, else half the CPUs)")
    args=parser.parse_args()
    if args.jobs is not None and args.jobs<1: parser.error("--jobs must be >= 1")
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
        jobs=args.jobs or default_tidy_jobs()
        print(f"clang-tidy jobs: {jobs}",flush=True)
        tidy_files([tidy],changed_scope(sources,args.changed_since) if args.changed_since else sources,build,env,jobs=jobs)
    if args.format_only: print("C++ formatting checks passed.")
    elif args.tidy_only: print("clang-tidy checks passed.")
    else: print("C++ formatting and clang-tidy checks passed.")


if __name__=="__main__":
    try: main()
    except (OSError,RuntimeError) as error:
        print(error,file=sys.stderr); sys.exit(1)
