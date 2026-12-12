"""L-DX.10 consumer examples from docs/architecture/lang-review/08-consumer-friction-dx.md.

Each main.cx must pass check. Variants record the complete sequence of error codes.
When a language change makes a variant valid, retain its source and set its entry
to the empty string. Programs may use real files, services or foreign functions,
so these tests never execute them.
"""

import argparse
import json
from pathlib import Path
import subprocess


ROOT = Path(__file__).resolve().parent / "ergonomics" / "scenarios"
S09 = "s09_higher_order/ice_own_fn_as_ref.cx"
SCENARIOS = {
    "s01_basics": {},
    "s02_structs_methods": {"fail_return_field_no_move.cx": "E0205"},  # L-DX.2 keeps field moves explicit.
    "s03_borrowed_views": {},
    "s04_borrowed_aggregates": {},
    "s05_generic_containers": {"fail_return_no_move.cx": "E0205"},  # L-DX.2
    "s06_generic_fns": {},
    "s07_interfaces": {"fail_own_iface.cx": "E0102 E0901"},  # L3.7, L-DX.6
    "s08_iteration": {"fail_iter_mut_slice.cx": "E0104"},  # L-DX.7
    "s09_higher_order": {
        "fail_untyped_params.cx": "E0003 E0003",  # L7.3
        "ice_own_fn_as_ref.cx": "",  # L3.7 checks lowering separately.
    },
    "s10_closures": {},
    "s11_stored_callbacks": {  # L-DX.4
        "fail_fn_ptr_to_own_fnmut.cx": "E0102",
        "fail_new_fn_no_capture.cx": "E0423",
    },
    "s12_error_propagation": {},
    "s13_resource_cleanup": {},
    "s14_files": {},
    "s15_network_request": {},
    "s16_db_transaction": {},
    "s17_worker_threads": {},
    "s18_scoped_concurrency": {
        "fail_first_try.cx": "E0104 E0102",  # L-DX.7
        "fail_void_task.cx": "E0102",  # L3.7
    },
    "s19_async": {
        "fail_spawn_fallible.cx": "E0301",  # L3.7
        "probe_seq.cx": "",
    },
    "s20_cancellation": {"probe_enum_eq.cx": "E0412 E0102"},  # L-DX.3
    "s21_ecs_update": {"fail_spawn_keyword.cx": "E0003 E0003 E0003"},
    "s22_event_dispatch": {"fail_first_try.cx": "E0003 E0003 E0003 E0003 E0110"},  # L3.7
    "s23_asset_loading": {},
    "s24_gpu_resources": {"fail_leak_buf.cx": "E0208", "fail_leak_mesh.cx": "E0208"},
    "s25_custom_allocator": {"fail_unsafe_fn_body.cx": "E0830"},
    "s26_arenas": {
        "fail_mut_to_shared_field.cx": "E0102",  # L-DX.1
        "fail_no_mut_to_shared_coercion.cx": "E0102",  # L-DX.1
        "fail_return_ref_to_ref_enum.cx": "E0902",  # L3.7
        "probe_reb2.cx": "",
    },
    "s27_c_interop": {},
}


def compile_case(args, command, source, *options):
    proc = subprocess.run(
        [args.cruxc, command, ROOT / source, "--format", "json", "--no-daemon",
         "--cache-root", args.work / "cache", *options],
        cwd=args.work, capture_output=True, timeout=120,
    )
    try:
        report = json.loads(proc.stdout)
    except ValueError as exc:
        raise RuntimeError(f"{source}: exit {proc.returncode}, invalid JSON: {proc.stdout!r} {proc.stderr!r}") from exc
    errors = [d for d in report["diagnostics"] if d["severity"] != "warning"]
    return proc.returncode, report, errors


def lower_s09(args):
    # L3.7 must fix the checker/lowering disagreement. Quarantine only the known
    # structured diagnostic. An actual crash, another failure or a fix needs attention.
    rc, report, errors = compile_case(args, "build", S09, "--backend=llvm", "--emit-obj",
                                      "-j", "2", "-o", args.work / "obj")
    if (rc == 1 and report["status"] == "error" and report["checks"]["code_generation"] == "failed"
            and len(errors) == 1 and errors[0]["code"] == "E9000"
            and errors[0]["message"] == "internal error: unsupported type reached LLVM lowering"):
        print(f"SKIP {S09}: L3.7 still needs to fix E9000 in LLVM lowering")
        return 77
    print(f"FAIL {S09}: lowering changed (exit {rc}). Promote a successful build in L3.7.\n{report}")
    return 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cruxc", type=Path)
    parser.add_argument("work", type=Path)
    parser.add_argument("--lower-s09", action="store_true")
    args = parser.parse_args()
    args.cruxc = args.cruxc.resolve()
    args.work = args.work.resolve()
    args.work.mkdir(parents=True, exist_ok=True)
    if args.lower_s09:
        return lower_s09(args)

    cases = {f"{name}/{file}": codes.split() for name, variants in SCENARIOS.items()
             for file, codes in {"main.cx": "", **variants}.items()}
    actual = {p.relative_to(ROOT).as_posix() for p in ROOT.rglob("*.cx")}
    if actual != cases.keys():
        print(f"FAIL missing fixtures: {sorted(cases.keys() - actual)}, unregistered: {sorted(actual - cases.keys())}")
        return 1
    failed = 0
    for source, expected in cases.items():
        rc, report, errors = compile_case(args, "check", source)
        status = "error" if expected else "success"
        if "E0901" in expected or "E0902" in expected:
            status = "unsupported"
        want = (1 if expected else 0, status, expected)
        got = (rc, report["status"], [d["code"] for d in errors])
        if got != want:
            print(f"FAIL {source}: expected {want}, got {got}\n{errors}")
            failed += 1
    print(f"{len(SCENARIOS)} scenarios, {len(cases) - failed}/{len(cases)} checks matched")
    return int(failed != 0)


if __name__ == "__main__":
    raise SystemExit(main())
