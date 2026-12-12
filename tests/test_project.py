"""Native project-tool acceptance; compiler diagnostics remain their own protocol."""
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time
import tomllib
import unittest

import compiler_pair
from ctest_shard import load_tests  # noqa: F401  (CRUX_TEST_SHARD=i/n, gate-speed-t1.md ### 8)
from host_timing import SCALE
from work_dir import work_dir
sys.path.insert(0,str(Path(__file__).resolve().parent.parent/'scripts')) # vendor_c (llvm-nm, dumpbin)

TOOL=Path(sys.argv[1]).resolve()
COMPILER=Path(sys.argv[2]).resolve()
WORK=work_dir(sys.argv[3])
sys.argv[1:]=sys.argv[4:]
# Phase 3A: isolate project tests from the user's real global stdlib cache unless explicitly configured.
if 'CLYNX_STD_CACHE' not in os.environ and 'CRUX_STD_CACHE' not in os.environ:
    os.environ['CLYNX_STD_CACHE'] = 'off'
# Phase 4A: keep resident daemon off by default in tests unless explicitly enabled.
if 'CLYNX_DAEMON' not in os.environ and 'CRUX_DAEMON' not in os.environ:
    os.environ['CLYNX_DAEMON'] = 'off'
# The interim name before Crux (docs/Crux_Rename_Update.md); spelled in pieces so the rename
# script never rewrites it.
# D152: the TSan build runs every compile several times slower; wall-clock timeouts scale with it.
SLOW=float(os.environ.get('CRUX_SANITIZER_CPU_FACTOR','1'))
if SLOW<1:
    raise SystemExit(f'CRUX_SANITIZER_CPU_FACTOR={SLOW}: must be >= 1')
SLOW*=SCALE # shared-host load (host_timing.py; gates.ps1 sets CRUX_TEST_TIMEOUT_SCALE)

class ProjectTests(unittest.TestCase):
    def setUp(self):
        self.root=Path(tempfile.mkdtemp(prefix='packages $ & with spaces-',dir=WORK))

    def keeps_posix_modes(self):
        """Some mounts ignore chmod and report 0777 for every file."""
        if os.name=='nt':
            return False
        probe=self.root/'mode-probe'
        probe.write_bytes(b'')
        try:
            os.chmod(probe,0o600)
            return os.stat(probe).st_mode&0o777==0o600
        finally:
            probe.unlink()

    def invoke(self,*args,expected=0,tool=TOOL,env=None,timeout=45):
        run=subprocess.run([str(tool),*map(str,args),'--format','json'],cwd=self.root,capture_output=True,text=True,timeout=timeout*SLOW,env=env)
        self.assertEqual(run.returncode,expected,run.stdout+run.stderr)
        data=json.loads(run.stdout)
        self.assertEqual(data['schema_version'],'1.0')
        self.assertEqual(data['component'],'crux')
        if expected==0 and data.get('compiler_report_json'):
            compiler=json.loads(data['compiler_report_json'])
            self.assertEqual(compiler['schema_version'],'1.1') # D267: `partial` check value
            self.assertEqual(compiler['status'],'success',compiler)
        return data

    def new(self,name,library=False):
        path=self.root/name
        self.invoke('new',path,*(['--lib'] if library else []))
        return path

    def snapshot(self,root):
        return {str(p.relative_to(root)):(p.read_bytes(),p.stat().st_mtime_ns) for p in root.rglob('*') if p.is_file()}

    def test_local_dependencies_offline_locked(self):
        app=self.new('vortex-packer')
        library=self.new('vortex-common',True)
        self.invoke('add','vortex_common','--path',library,'--manifest-path',app/'crux.toml','--offline')
        (app/'src/main.cx').write_text('module main; import vortex_common; fn main():i32{if(vortex_common::value()==42){return 0;}return 1;}')
        locked=(app/'crux.lock').read_bytes()
        for mode in ([],['--release']):
            built=self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked',*mode)
            self.assertEqual(len(built['packages']),2)
            self.assertIn('execution',[phase['name'] for phase in built['phases']])
            self.assertFalse(built['program_output_truncated'])
        # P1c 14b: objects live in the shared store, named by CGU key; an edit adds a new key.
        objects=lambda: {str(p):p.stat().st_mtime_ns for p in (app/'.crux/compiler/objects').glob('*.o')}
        initial_objects=objects()
        # Two modules: one CGU per module in both builds (release: D-P2.30 per-module CGUs).
        self.assertEqual(len(initial_objects),4)
        noop=self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked')
        self.assertTrue(noop['phases'][0]['cache_hit'])
        self.assertEqual(objects(),initial_objects,'no-op must reuse compiler objects')
        (library/'src/lib.cx').write_text('module lib; pub fn value():i32{return 6*7;}')
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked')
        self.assertNotEqual(objects(),initial_objects,'dependency body edit must invalidate its build')
        self.assertEqual((app/'crux.lock').read_bytes(),locked)
        self.assertTrue(list((app/'.crux/compiler/cache').glob('*/metadata.json')))
        self.assertNotIn(str(self.root).replace('\\','/'),locked.decode())

    def test_private_type_argument_layout_edit_rebuilds_its_instances(self):
        # PF1.a (Ptah P-008): `ArrayList<NodeCache>` drop glue sits (linkonce_odr) in every CGU;
        # a field added to the private struct must rebuild them, not link a stale 2-field stride
        # (old code: 0xC0000374 heap corruption). A body-only edit still rebuilds one CGU.
        app=self.new('layout-app')
        (app/'src/main.cx').write_text('module main;\nimport engine;\nimport std::collection::ArrayList;\n'
            'fn main(): i32 {\n    var xs = ArrayList<i32>.new();\n    xs.push(1);\n'
            '    if (engine::run() != 64) {\n        return 1;\n    }\n    return 0;\n}\n')
        engine=app/'src/engine.cx'
        def write(extra_fields,extra_init,a=7):
            engine.write_text('module engine;\nimport std::collection::ArrayList;\n'
                'struct NodeCache {\n    items: ArrayList<i32>;\n    a: u64;\n'+extra_fields+'}\n'
                'pub fn run(): i32 {\n    var caches = ArrayList<NodeCache>.new();\n    var i: i32 = 0;\n'
                '    while (i < 64) {\n        var items = ArrayList<i32>.new();\n        items.push(i);\n'
                f'        caches.push(NodeCache {{ items: move items, a: {a}{extra_init} }});\n'
                '        i += 1;\n    }\n    return caches.len() as i32;\n}\n')
        timings=self.root/'layout-timings.json'
        def run():
            self.invoke('run','--manifest-path',app/'crux.toml','--offline','--timings',timings)
            return json.loads(timings.read_text())['counters']
        write('','')
        run()
        write('    b: u64;\n    d: ArrayList<i32>;\n',', b: 1, d: ArrayList<i32>.new()')
        counters=run()
        self.assertGreater(counters['cgus_built'],2,counters) # the std CGUs holding the glue too
        write('    b: u64;\n    d: ArrayList<i32>;\n',', b: 1, d: ArrayList<i32>.new()',a=8)
        counters=run()
        self.assertEqual(counters['cgus_built'],1,counters)

    def test_release_body_edit_rebuilds_the_callers_copy(self):
        # P2 a3 (D-P2.30): at O2 main's CGU holds an internal copy of the small `engine::value`
        # (inlined). A body-only edit keeps engine's interface, so main's key must fold engine's
        # source, else the stale copy links: exit 0 again instead of 1.
        app=self.new('body-app')
        (app/'src/main.cx').write_text('module main;\nimport engine;\n'
            'fn main(): i32 {\n    return engine::value() - 3;\n}\n')
        engine=app/'src/engine.cx'
        timings=self.root/'body-timings.json'
        def build(value):
            engine.write_text(f'module engine;\npub fn value(): i32 {{\n    return {value};\n}}\n')
            self.invoke('build','--manifest-path',app/'crux.toml','--offline','--release','--timings',timings)
            exe=next((app/'.crux/build/release').glob('*.exe' if os.name=='nt' else 'body-app'))
            return subprocess.run([str(exe)],timeout=30*SLOW).returncode
        self.assertEqual(build(3),0)
        self.assertEqual(build(4),1)
        self.assertEqual(json.loads(timings.read_text())['counters']['cgus_built'],2) # engine + main

    def test_opt_level_profile_key_and_flag(self):
        # R10 / P2 a6 (D-P2.35): `[profile.dev] opt-level = 1` builds the fast-dev level (owned
        # instances + no cross-unit body copies, so a body edit keeps early cutoff and rebuilds only
        # the edited unit); each level (0, 1, 2) keeps its own objects (back to 1 after 0/2 rebuilds
        # nothing); bad values are PKG0001.
        app=self.new('opt-app')
        manifest=app/'crux.toml'
        manifest.write_text(manifest.read_text()+'\n[profile.dev]\nopt-level = 1\n')
        (app/'src/main.cx').write_text('module main;\nimport engine;\n'
            'fn main(): i32 {\n    return engine::value() - 3;\n}\n')
        engine=app/'src/engine.cx'
        timings=self.root/'opt-timings.json'
        def build(value,*flags):
            engine.write_text(f'module engine;\npub fn value(): i32 {{\n    return {value};\n}}\n')
            self.invoke('build','--manifest-path',manifest,'--offline','--debug=none','--timings',timings,*flags)
            exe=next((app/'.crux/build/dev').glob('*.exe' if os.name=='nt' else 'opt-app'))
            return subprocess.run([str(exe)],timeout=30*SLOW).returncode, json.loads(timings.read_text())['counters']
        self.assertEqual(build(3)[0],0)
        code,counters=build(4)
        self.assertEqual(code,1)
        self.assertEqual((counters['cgus_built'],counters['cgus_reused']),(1,1),counters) # engine only
        code,counters=build(4,'--opt-level=0')
        self.assertEqual(code,1)
        self.assertEqual(counters['cgus_reused'],0,counters) # O0 has its own keys
        code,counters=build(4,'--opt-level=2')
        self.assertEqual(code,1)
        self.assertEqual(counters['cgus_reused'],0,counters) # O2 has its own keys
        code,counters=build(4)
        self.assertEqual(code,1)
        self.assertEqual(counters['cgus_built'],0,counters) # the O1 objects are still cached
        bad=self.invoke('build','--manifest-path',manifest,'--offline','--opt-level=4',expected=1)
        self.assertEqual(bad['diagnostics'][0]['code'],'PKG0001')
        # P2 a7 (crux.toml = untrusted input): every non-level value is the one PKG0001, the
        # value never echoed; the int64 edges and a float too. `--opt-level=` forms likewise.
        written='opt-level = 1'
        for value in ('"1"','4','-1','9223372036854775807','-9223372036854775808','1.0','true','[1]'):
            with self.subTest(value=value):
                manifest.write_text(manifest.read_text().replace(written,f'opt-level = {value}'))
                written=f'opt-level = {value}'
                bad=self.invoke('build','--manifest-path',manifest,'--offline',expected=1)
                self.assertEqual([d['code'] for d in bad['diagnostics']],['PKG0001'],bad)
                self.assertIn('opt-level must be 0, 1, 2 or 3',bad['diagnostics'][0]['message'])
        manifest.write_text(manifest.read_text().replace(written,'opt-level = 1'))
        for flag in ('--opt-level=','--opt-level=01','--opt-level=1x','--opt-level=-1'):
            with self.subTest(flag=flag):
                bad=self.invoke('build','--manifest-path',manifest,'--offline',flag,expected=1)
                self.assertEqual([d['code'] for d in bad['diagnostics']],['PKG0001'],bad)

    def test_lto_thin_profile_flag_and_cache(self):
        # R10.3: `[profile.release] lto = "thin"` and `--lto=thin` compile, link, execute,
        # keep a distinct cache slot / thinlto-cache from non-LTO builds, and survive one-body
        # rebuilds; invalid values are PKG0001.
        app=self.new('lto-app')
        manifest=app/'crux.toml'
        manifest.write_text(manifest.read_text()+'\n[profile.release]\nlto = "thin"\n')
        pad='    // '+('x'*100)+'\n'
        helper=app/'src/helper.cx'
        helper.write_text('module helper;\npub fn compute(x: i32): i32 {\n'+pad*12+'    return x + 2;\n}\n')
        main=app/'src/main.cx'
        timings=self.root/'lto-timings.json'
        def build(offset,*flags):
            main.write_text(f'module main;\nimport helper;\nfn main(): i32 {{\n    return helper::compute(40) - {offset};\n}}\n')
            self.invoke('build','--manifest-path',manifest,'--offline','--release','--timings',timings,*flags)
            exe=next((app/'.crux/build/release').glob('*.exe' if os.name=='nt' else 'lto-app'))
            return subprocess.run([str(exe)],timeout=30*SLOW).returncode, json.loads(timings.read_text())['counters']
        code,counters=build(42)
        self.assertEqual(code,0)
        self.assertEqual(counters['cgus_built'],2,counters)
        lto_caches=list((app/'.crux/compiler/cache').glob('*/thinlto-cache'))
        self.assertEqual(len(lto_caches),1,lto_caches)
        # Non-LTO build must not collide with ThinLTO bitcode objects in the cache.
        code,counters=build(42,'--lto=off')
        self.assertEqual(code,0)
        self.assertEqual(counters['cgus_reused'],0,counters)
        # Switching back to ThinLTO reuses cached bitcode and hits no-op.
        code,counters=build(42)
        self.assertEqual(code,0)
        self.assertEqual(counters['cgus_built'],0,counters)
        # One-body edit in main reuses helper's cached bitcode and keeps the same thinlto-cache.
        code,counters=build(41)
        self.assertEqual(code,1)
        self.assertEqual(counters['cgus_built'],1,counters)
        self.assertEqual(counters['cgus_reused'],1,counters)
        self.assertEqual(list((app/'.crux/compiler/cache').glob('*/thinlto-cache')),lto_caches)
        # `crux check --release` works with `[profile.release] lto = "thin"`, while CLI `--lto=thin` on check fails.
        self.invoke('check','--manifest-path',manifest,'--offline','--release')
        bad_check=self.invoke('check','--manifest-path',manifest,'--offline','--lto=thin',expected=1)
        self.assertEqual([d['code'] for d in bad_check['diagnostics']],['PKG0001'],bad_check)
        # Invalid lto values in manifest / CLI are PKG0001.
        for flag in ('--lto=','--lto=full','--lto=fat'):
            with self.subTest(flag=flag):
                bad=self.invoke('build','--manifest-path',manifest,'--offline','--release',flag,expected=1)
                self.assertEqual([d['code'] for d in bad['diagnostics']],['PKG0001'],bad)
        written='lto = "thin"'
        for value in ('"full"','"fat"','1','true'):
            with self.subTest(value=value):
                manifest.write_text(manifest.read_text().replace(written,f'lto = {value}'))
                written=f'lto = {value}'
                bad=self.invoke('build','--manifest-path',manifest,'--offline','--release',expected=1)
                self.assertEqual([d['code'] for d in bad['diagnostics']],['PKG0001'],bad)
                self.assertIn('lto must be "off" or "thin"',bad['diagnostics'][0]['message'])

    def test_release_body_edit_reaches_a_transitive_copy(self):
        # P2 a3 (D-P2.30): main's CGU copies mid::get, whose copy pulls in leaf::value (two
        # imports away). Editing leaf's body must rebuild main's CGU, else the stale inlined
        # copy links: exit 0 again instead of 1.
        app=self.new('chain-app')
        (app/'src/main.cx').write_text('module main;\nimport mid;\n'
            'fn main(): i32 {\n    return mid::get() - 3;\n}\n')
        (app/'src/mid.cx').write_text('module mid;\nimport leaf;\n'
            'pub fn get(): i32 {\n    return leaf::value();\n}\n')
        leaf=app/'src/leaf.cx'
        def build(value):
            leaf.write_text(f'module leaf;\npub fn value(): i32 {{\n    return {value};\n}}\n')
            self.invoke('build','--manifest-path',app/'crux.toml','--offline','--release')
            exe=next((app/'.crux/build/release').glob('*.exe' if os.name=='nt' else 'chain-app'))
            return subprocess.run([str(exe)],timeout=30*SLOW).returncode
        self.assertEqual(build(3),0)
        self.assertEqual(build(4),1)

    def xpkg_inline_undefined(self,pa_source,probe_body,probe_params='seed: u64',probe_args='7'):
        # G0.3 A1 (xpkg-inline.md §6): obj guard. Release-builds `app` with the path dep `pa`
        # (`module lib;` = pa_source), finds the CGU object defining main's `probe` and returns
        # the symbols it leaves undefined (llvm-nm `U`): a cross-unit callee copied into the CGU
        # is `internal` there, one called out of line stays `U`. The argument goes through
        # black_box: with every callee copied, a constant one let LLVM fold `probe` away.
        app=self.new('xapp')
        pa=self.new('pa',True)
        (pa/'src/lib.cx').write_text('module lib;\n'+pa_source)
        self.invoke('add','pa','--path',pa,'--manifest-path',app/'crux.toml','--offline')
        (app/'src/main.cx').write_text('module main;\nimport pa;\nimport std::hash::SipHash13;\n'
            'import std::collection::ArrayList;\nimport std::hint;\n'+
            f'noinline fn probe({probe_params}): u64 {{\n{probe_body}}}\n'
            'fn main(): i32 {\n    var buf = ArrayList<u8>.new();\n    var k: u8 = 0;\n'
            '    while (k < 64) {\n        buf.push(k);\n        k += 1;\n    }\n'
            f'    if (probe(hint::black_box({probe_args})) == 0) {{\n        return 1;\n    }}\n    return 0;\n}}\n')
        self.invoke('build','--manifest-path',app/'crux.toml','--offline','--release')
        return self.undefined_beside(app,'main$probe')

    def undefined_beside(self,app,defined):
        # The symbols left undefined (llvm-nm `U`) by the one CGU object of `app` defining a
        # function whose symbol ends with `defined`.
        import vendor_c
        nm=str(vendor_c.find_tool(None,['llvm-nm']))
        undefined=None
        for obj in sorted((app/'.crux/compiler/objects').glob('*.o')):
            listed=subprocess.run([nm,str(obj)],capture_output=True,text=True,timeout=60*SLOW).stdout
            rows=[line.split() for line in listed.splitlines()]
            if any(len(row)==3 and row[1] in 'Tt' and row[2].endswith(defined) for row in rows):
                self.assertIsNone(undefined,f'two objects define {defined}')
                undefined=[row[1] for row in rows if len(row)==2 and row[0]=='U']
        self.assertIsNotNone(undefined,f'no object defines {defined}')
        return undefined

    def defining_objects(self,app,symbol):
        # How many CGU objects of `app` define `symbol` (llvm-nm `T` / `t`), exact name.
        import vendor_c
        nm=str(vendor_c.find_tool(None,['llvm-nm']))
        count=0
        for obj in sorted((app/'.crux/compiler/objects').glob('*.o')):
            listed=subprocess.run([nm,str(obj)],capture_output=True,text=True,timeout=60*SLOW).stdout
            count+=any(row[1:]==[t,symbol] for row in (line.split() for line in listed.splitlines())
                       for t in 'Tt')
        return count

    # The bench's 30-line loop helper (scan_mix, 793 B): a dep's loop helper called in a hot loop.
    XPKG_SCAN_MIX=('pub fn scan_mix(data: Slice<u8>, seed: u64): u64 {\n'
        '    var h: u64 = seed ^ 0xcbf29ce484222325;\n    var digits: u64 = 0;\n    var spaces: u64 = 0;\n'
        '    var i: usize = 0;\n    let n = data.len();\n    while (i < n) {\n        let b = data[i];\n'
        '        if (b >= 0x30 && b <= 0x39) {\n            digits += 1;\n'
        '            h = (h ^ (b as u64)) *% 0x100000001b3;\n'
        '        } else if (b == 0x20 || b == 0x09) {\n            spaces += 1;\n            h = h ^ (h >> 29);\n'
        '        } else if (b >= 0x41 && b <= 0x5A) {\n            h = (h ^ ((b | 0x20) as u64)) *% 0x100000001b3;\n'
        '        } else {\n            h = (h ^ (b as u64)) *% 0x9E3779B97F4A7C15;\n        }\n        i += 1;\n    }\n'
        '    h = h ^ (digits << 32) ^ spaces;\n    h = h ^ (h >> 33);\n    h = h *% 0xff51afd7ed558ccd;\n'
        '    h = h ^ (h >> 33);\n    return h;\n}\n')

    @unittest.expectedFailure # G0.3 A4 (loop-hot copies) makes it pass
    def test_xpkg_inline_dep_loop_helper_is_copied(self):
        # xpkg-inline.md §2.2 scan_p: a 793 B dep helper called in a loop stays an external
        # call (1.34x slower than the same-module twin).
        self.assertGreater(len(self.XPKG_SCAN_MIX),700)
        undefined=self.xpkg_inline_undefined(self.XPKG_SCAN_MIX,
            '    var h: u64 = 0;\n    var i: usize = 0;\n    while (i < 1000) {\n'
            '        h = h ^ pa::scan_mix(buf, h);\n        i += 1;\n    }\n    return h;\n',
            'buf: Slice<u8>','buf.as_slice()')
        self.assertEqual([s for s in undefined if s.endswith('$scan_mix')],[],undefined)

    def test_xpkg_inline_explicit_inline_keeps_small_std_copies(self):
        # xpkg-inline.md §2.2: `inline` on big dep fns used up the CGU's copy budget, so the
        # SipHash round's std helpers (rotl, 72 B) became external calls: std_sip 8.9x slower.
        # Six ~3.5 KB explicit-inline dep fns run first; SipHash13 must still be copied whole.
        heavy=''.join(f'pub inline fn heavy_{k}(seed: u64): u64 {{\n    var h: u64 = seed;\n'+
            ''.join(f'    h = (h ^ (h >> {1+(j*7+k)%60})) *% 0x100000001b3;\n' for j in range(72))+
            '    return h;\n}\n' for k in range(6))
        undefined=self.xpkg_inline_undefined(heavy,
            '    var h: u64 = '+' ^ '.join(f'pa::heavy_{k}(7)' for k in range(6))+';\n'
            '    var s = SipHash13.new();\n    s.write(buf);\n    return h ^ s.finish();\n',
            'buf: Slice<u8>','buf.as_slice()')
        self.assertEqual([s for s in undefined if '$heavy_' in s],[],undefined)
        self.assertEqual([s for s in undefined if 'std.hash$' in s],[],undefined)

    def test_xpkg_inline_tiny_callee_ignores_the_clone_cap(self):
        # xpkg-inline.md §4.3: 70 copied dep fns over the 96 B tiny exemption fill the CGU's
        # 64-clone cap; a <=96 B callee after them (rotl-class) must still be copied, not called
        # out of line.
        def mid(k):
            return (f'pub fn mid_{k}(x: u64): u64 {{\n    var h: u64 = x ^ {k};\n'
                '    h = (h ^ (h >> 7)) *% 0x100000001b3;\n    h = (h ^ (h >> 13)) *% 0x100000001b3;\n'
                '    return h;\n}\n')
        tiny='pub fn tiny(x: u64): u64 {\n    return (x << 13) | (x >> 51);\n}\n'
        self.assertTrue(96<len(mid(10))-1<=192,len(mid(10)))
        self.assertLessEqual(len(tiny)-1,96)
        undefined=self.xpkg_inline_undefined(''.join(mid(k) for k in range(10,80))+tiny,
            '    var h: u64 = seed;\n'+''.join(f'    h = h ^ pa::mid_{k}(h);\n' for k in range(10,80))+
            '    return pa::tiny(h);\n')
        self.assertEqual([s for s in undefined if s.endswith('$tiny')],[],undefined)

    @unittest.expectedFailure # dep budget parked: build-time gate (xpkg-inline.md §4 C1)
    def test_xpkg_inline_dep_mid_size_fn_is_copied(self):
        # xpkg-inline.md §1: a driver-shaped dep fn (193-700 B, no loop) gets the dependency
        # threshold (CopyOrigin::dep, parked at the root's 192 B), so it stays an external call;
        # inside std it was copied (700 B).
        mid=('pub fn mid_mix(a: u64, b: u64): u64 {\n    var h: u64 = a ^ 0xcbf29ce484222325;\n'+
            ''.join(f'    h = (h ^ (b >> {s})) *% 0x100000001b3;\n' for s in (3,7,11,17,23,29,31,37,41))+
            '    return h ^ (h >> 33);\n}\n')
        self.assertTrue(400<len(mid)<700,len(mid))
        undefined=self.xpkg_inline_undefined(mid,'    return pa::mid_mix(seed, seed + 1);\n')
        self.assertEqual([s for s in undefined if s.endswith('$mid_mix')],[],undefined)

    def test_xpkg_inline_dep_export_fn_is_never_copied(self):
        # G0.3 A3 (xpkg-inline.md §6, `copyable`): a dep's `export C fn` keeps its one C symbol:
        # however small, no CGU copies it. main's CGU calls it out of line, and exactly one
        # object (pa's) defines it.
        undefined=self.xpkg_inline_undefined(
            'pub export C fn xpkg_tiny(a: u64): u64 {\n    return a + 1;\n}\n',
            '    return pa::xpkg_tiny(seed) ^ pa::xpkg_tiny(seed + 3);\n')
        self.assertIn('xpkg_tiny',undefined)
        self.assertEqual(self.defining_objects(self.root/'xapp','xpkg_tiny'),1)

    def test_xpkg_inline_copied_dep_fn_panics_at_its_own_line(self):
        # G0.3 A3: a small dep fn copied into main's CGU panics at its own file:line (the dep's
        # `@.source`), not at the caller's.
        pick=('pub fn pick(i: usize): u64 {\n    let a: u64[2] = [7, 9];\n'
            '    return a[i] *% 0x100000001b3;\n}\n')
        self.assertLessEqual(len(pick),192)
        undefined=self.xpkg_inline_undefined(pick,'    return pa::pick(seed as usize);\n')
        self.assertEqual([s for s in undefined if s.endswith('$pick')],[],undefined)
        exe=next((self.root/'xapp/.crux/build/release').glob('*.exe' if os.name=='nt' else 'xapp'))
        run=subprocess.run([str(exe)],capture_output=True,text=True,timeout=30*SLOW)
        self.assertNotEqual(run.returncode,0)
        lines=('module lib;\n'+pick).splitlines()
        line=next(n for n,text in enumerate(lines,1) if 'a[i]' in text)
        column=lines[line-1].index('a[i]')+1
        self.assertEqual(run.stderr.splitlines()[0],
                         f'pa/lib.cx:{line}:{column}: P0006: index out of bounds',run.stderr)

    def test_xpkg_inline_copied_dep_fn_keeps_one_address_and_its_statics(self):
        # G0.3 A3 (xpkg-inline.md C5): CGUs holding a copy of a dep fn (main, other) form a
        # `fn(..)` pointer to it: the pointer names the dep's own definition, equal to the one
        # the dep forms itself (old code: each copy's address). The copied body bumps the dep's
        # `static`: every copy shares the one the dep defines. `third` only calls it, so the
        # copy is shown to happen (no `U`).
        app=self.new('xptr')
        pa=self.new('pa',True)
        self.invoke('add','pa','--path',pa,'--manifest-path',app/'crux.toml','--offline')
        address=lambda target,sig: (f'    let p: fn({sig}): u64 = {target};\n'
            '    unsafe {\n        return memory::transmute<usize>(p);\n    }\n')
        # Over the 96 B tiny exemption, under the 192 B copy threshold; bumps the dep's static.
        mid=('pub fn mid_mix(a: u64, b: u64): u64 {\n    HITS.fetch_add_wrapping(1);\n'
            '    let h = (a ^ (b >> 7)) *% 0x100000001b3;\n    return h ^ (h >> 33);\n}\n')
        self.assertTrue(96<len(mid)<=192,len(mid))
        (pa/'src/lib.cx').write_text('module lib;\nimport std::memory;\nimport std::atomic::Atomic;\n'
            'static HITS: Atomic<u64> = Atomic.new(0);\n'
            'pub fn small(a: u64): u64 {\n    return a + 1;\n}\n'+mid+
            'pub fn hits(): u64 {\n    return HITS.load();\n}\n'
            'pub noinline fn addr_small(): usize {\n'+address('small','u64')+'}\n'
            'pub noinline fn addr_mid(): usize {\n'+address('mid_mix','u64, u64')+'}\n')
        def copier(name):
            return (f'module {name};\nimport pa;\nimport std::memory;\n'
                'pub noinline fn addr_small(x: u64): usize {\n'
                '    if (pa::small(x) == 0) {\n        return 0;\n    }\n'+address('pa::small','u64')+'}\n'
                'pub noinline fn addr_mid(x: u64): usize {\n'
                '    if (pa::mid_mix(x, x) == 0) {\n        return 0;\n    }\n'+address('pa::mid_mix','u64, u64')+'}\n')
        (app/'src/main.cx').write_text(copier('main').replace('module main;\n','module main;\nimport other;\nimport third;\n')+
            'fn main(): i32 {\n    var rc: i32 = 0;\n'
            '    if (addr_small(3) != pa::addr_small()) {\n        rc += 1;\n    }\n'
            '    if (other::addr_small(3) != pa::addr_small()) {\n        rc += 2;\n    }\n'
            '    if (addr_mid(3) != pa::addr_mid()) {\n        rc += 4;\n    }\n'
            '    if (other::addr_mid(3) != pa::addr_mid()) {\n        rc += 8;\n    }\n'
            '    if (third::call_mid(5) == 0 || pa::hits() != 3) {\n        rc += 16;\n    }\n'
            '    return rc;\n}\n')
        (app/'src/other.cx').write_text(copier('other'))
        (app/'src/third.cx').write_text('module third;\nimport pa;\n'
            'pub noinline fn call_mid(x: u64): u64 {\n    return pa::mid_mix(x, x + 1);\n}\n')
        self.invoke('build','--manifest-path',app/'crux.toml','--offline','--release')
        undefined=self.undefined_beside(app,'third$call_mid')
        self.assertEqual([s for s in undefined if s.endswith('$mid_mix')],[],undefined)
        exe=next((app/'.crux/build/release').glob('*.exe' if os.name=='nt' else 'xptr'))
        self.assertEqual(subprocess.run([str(exe)],timeout=30*SLOW).returncode,0)

    def test_xpkg_inline_copied_closure_keeps_its_once_thunk_apart(self):
        # G0.3 A3 (C5): a dep fn hands its closure to std's thread::start; the copied instances
        # of std's FnOnce closure get a `.copy` symbol. Its once-thunk is a function of its own:
        # cloned from the closure's callee it kept that symbol, defining the copy twice (veyl
        # hello_crux: "Referring to an instruction in another function!" or an access violation).
        app=self.new('xthunk')
        pa=self.new('pa',True)
        self.invoke('add','pa','--path',pa,'--manifest-path',app/'crux.toml','--offline')
        (pa/'src/lib.cx').write_text('module lib;\nimport std::thread;\n'
            'pub fn bump(x: u8): u8 {\n'
            '    let h = thread::start(fn [move x](): u8 {\n        return x + 1;\n    });\n'
            '    return (move h).join();\n}\n')
        (app/'src/main.cx').write_text('module main;\nimport pa;\n'
            'fn main(): i32 {\n    return pa::bump(41) as i32 - 42;\n}\n')
        self.invoke('build','--manifest-path',app/'crux.toml','--offline','--release')
        exe=next((app/'.crux/build/release').glob('*.exe' if os.name=='nt' else 'xthunk'))
        self.assertEqual(subprocess.run([str(exe)],timeout=30*SLOW).returncode,0)

    def test_release_copied_vtable_slot_agrees_across_sinks(self):
        # G0.3 A3 (C5): main copies shapes' small Sq.area (`.copy` symbol) and fills Area's
        # vtable slot with it. The text sink named the slot by registry name (undeclared `@X`)
        # while the LLVM sink used the symbol: CRUX_INTERNAL_SINK_CHECK=1 failed E9000 "IR
        # sinks disagree".
        app=self.new('xvt')
        (app/'src/shapes.cx').write_text('module shapes;\n'
            'pub interface Area {\n    fn area(self: &Self): i32;\n}\n'
            'pub struct Sq impl Area {\n    pub side: i32;\n}\n'
            'pub fn Sq.area(self: &Sq): i32 {\n    return self.side * self.side;\n}\n')
        (app/'src/main.cx').write_text('module main;\nimport shapes::{Sq, Area};\n'
            'noinline fn total(a: &Area): i32 {\n    return a.area();\n}\n'
            'fn main(): i32 {\n    let s = Sq { side: 3 };\n'
            '    return s.area() + total(&s) - 18;\n}\n')
        env=dict(os.environ,CRUX_INTERNAL_SINK_CHECK='1')
        self.invoke('build','--manifest-path',app/'crux.toml','--offline','--release',env=env)
        exe=next((app/'.crux/build/release').glob('*.exe' if os.name=='nt' else 'xvt'))
        self.assertEqual(subprocess.run([str(exe)],timeout=30*SLOW).returncode,0)

    def test_release_copy_keys_rebuild_exactly_the_copying_cgus(self):
        # P2 a4 (D-P2.31): copier's CGU copies the small engine::small, caller's only calls the
        # noinline heavy::big. A body edit rebuilds its unit + exactly the CGUs that copied from
        # it (copy reach is per unit); a callee turning copyable rebuilds its callers.
        app=self.new('copy-app')
        (app/'src/main.cx').write_text('module main;\nimport copier;\nimport caller;\n'
            'fn main(): i32 {\n    return copier::a() + caller::b() - 3;\n}\n')
        (app/'src/copier.cx').write_text('module copier;\nimport engine;\n'
            'pub noinline fn a(): i32 {\n    return engine::small();\n}\n')
        (app/'src/caller.cx').write_text('module caller;\nimport heavy;\n'
            'pub noinline fn b(): i32 {\n    return heavy::big();\n}\n')
        timings=self.root/'copy-timings.json'
        def build(small,big,hint='noinline '):
            (app/'src/engine.cx').write_text(f'module engine;\npub fn small(): i32 {{\n    return {small};\n}}\n')
            (app/'src/heavy.cx').write_text(f'module heavy;\npub {hint}fn big(): i32 {{\n    return {big};\n}}\n')
            self.invoke('build','--manifest-path',app/'crux.toml','--offline','--release','--timings',timings)
            exe=next((app/'.crux/build/release').glob('*.exe' if os.name=='nt' else 'copy-app'))
            built=json.loads(timings.read_text())['counters']['cgus_built']
            return subprocess.run([str(exe)],timeout=30*SLOW).returncode,built
        self.assertEqual(build(1,2)[0],0)
        self.assertEqual(build(2,2),(1,2)) # engine + copier
        self.assertEqual(build(2,3),(2,1)) # heavy only: caller calls big out of line
        self.assertEqual(build(2,4,''),(3,2)) # heavy + caller: big is now copied there
        self.assertEqual(build(2,5,''),(4,2)) # heavy + caller (copy reach)
        self.assertEqual(build(2,5,''),(4,0)) # nothing changed: every object reused
        # A forged copies file (unauthenticated) only misses: every CGU rebuilds, still correct;
        # the rewritten file then serves the next build (a comment edit rebuilds main only).
        copies=list(app.glob('.crux/**/copies'))
        self.assertEqual(len(copies),1,copies)
        copies[0].write_bytes(b'crux-cgu-copies 1\nmac '+b'0'*64+b'\nbase '+b'1'*64+b' 0\n')
        main=app/'src/main.cx'
        main.write_text(main.read_text()+'// forged\n')
        self.assertEqual(build(2,5,''),(4,5))
        main.write_text(main.read_text()+'// again\n')
        self.assertEqual(build(2,5,''),(4,1))

    def test_release_summaries_keep_the_copied_bodies(self):
        # P2 a4b (D-P2.32): --release takes module summaries too. copier's CGU copies the small
        # plain engine::small (so it stays checked in skipped engine), other's big body stays
        # lazy. Every edit goes to two copies of the project, one built with
        # CRUX_INTERNAL_SUMMARIES=off: same exit, same cgus_built. Last, main starts copying
        # engine::fresh, which engine's summary skipped: the build reruns without summaries and
        # still links the right body.
        apps={mode:self.new(f'sum-{mode}') for mode in ('off','on')}
        big='\n'.join(f'    total = (total * 3 + {k}) % 1000003;' for k in range(60))
        def write(name,text):
            for app in apps.values():
                (app/'src'/name).write_text(text)
        write('other.cx','module other;\npub noinline fn heavy(seed: u64): u64 {\n'
              '    var total: u64 = seed;\n'+big+'\n    return total % 7;\n}\n')
        write('copier.cx','module copier;\nimport engine;\n'
              'pub noinline fn a(): i32 {\n    return engine::small();\n}\n')
        timings=self.root/'sum-timings.json'
        def build(mode):
            app=apps[mode]
            env=dict(os.environ,CRUX_INTERNAL_SUMMARIES='off') if mode=='off' else None
            self.invoke('build','--manifest-path',app/'crux.toml','--offline','--release','--timings',timings,env=env)
            exe=next((app/'.crux/build/release').glob('*.exe' if os.name=='nt' else f'sum-{mode}'))
            counters=json.loads(timings.read_text())['counters']
            return subprocess.run([str(exe)],timeout=30*SLOW).returncode,counters
        def step(small,fresh,call_fresh,comment=''):
            write('engine.cx','module engine;\npub fn small(): i32 {\n    var x: i32 = '+str(small)+
                  ';\n    return x;\n}\npub fn fresh(): i32 {\n    var y: i32 = '+str(fresh)+
                  ';\n    return y;\n}\n')
            extra=' + engine::fresh()' if call_fresh else ''
            write('main.cx','module main;\nimport copier;\nimport engine;\nimport other;\n'
                  'fn main(): i32 {\n    if (other::heavy(1) > 7) {\n        return 9;\n    }\n'
                  f'    return copier::a(){extra} - 3;\n}}\n'+comment)
            (off_exit,off),(on_exit,on)=build('off'),build('on')
            self.assertEqual(on_exit,off_exit)
            self.assertEqual(on['cgus_built'],off['cgus_built'],(on,off))
            return on_exit,on
        step(3,5,False)
        exit_code,on=step(3,5,False,'// warm\n') # main edited only: the rest is skipped
        self.assertEqual(exit_code,0)
        self.assertGreaterEqual(on['units_summarized'],3,on)
        self.assertGreaterEqual(on['bodies_unparsed'],1,on) # other::heavy
        # engine body (+ main): copier copied from engine, so it is not skipped; other is.
        exit_code,on=step(4,5,False)
        self.assertEqual(exit_code,1)
        self.assertEqual((on['units_summarized'],on['cgus_built']),(1,2),on)
        step(4,5,False,'// again\n')
        exit_code,on=step(4,5,True) # main newly copies engine::fresh (skipped last build)
        self.assertEqual(exit_code,6)
        self.assertEqual(on['units_summarized'],0,on) # the rerun read no summaries

    # RF2.c PK.1 (packages.md `## PK.1 Git dependencies`): git deps from a local file:// repository.
    def git(self,cwd,*args,env=None):
        run=subprocess.run(['git','-c','user.name=crux','-c','user.email=crux@example.invalid',
                            '-c','commit.gpgsign=false',*args],cwd=cwd,capture_output=True,text=True,env=env,timeout=60*SLOW)
        self.assertEqual(run.returncode,0,run.stdout+run.stderr)
        return run.stdout.strip()

    def git_fixture(self,body='module lib; pub fn value():i32{return 42;}'):
        # No spaces in the repository path: a git URL is one token (valid_git_url).
        repo=Path(tempfile.mkdtemp(prefix='gitdep-',dir=WORK))
        (repo/'crux.toml').write_text('[package]\nname = "common"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (repo/'src').mkdir()
        (repo/'src/lib.cx').write_text(body)
        self.git(repo,'init','-q')
        self.git(repo,'add','-A')
        self.git(repo,'commit','-q','-m','lib')
        rev=self.git(repo,'rev-parse','HEAD')
        home=Path(tempfile.mkdtemp(prefix='home-',dir=WORK))
        env=dict(os.environ,CRUX_HOME=str(home))
        app=self.new('app')
        (app/'src/main.cx').write_text('module main; import common; fn main():i32{if(common::value()==42){return 0;}return 1;}')
        return repo,repo.as_uri(),rev,home,env,app

    def set_dependency(self,app,table):
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\ncommon = '+table+'\n')

    def code(self,data):
        return data['diagnostics'][0]['code']

    def test_git_dependency_fetch_lock_offline(self):
        repo,url,rev,home,env,app=self.git_fixture()
        self.set_dependency(app,f'{{ git = "{url}", rev = "{rev}" }}')
        built=self.invoke('run','--manifest-path',app/'crux.toml',env=env)
        self.assertEqual(len(built['packages']),2)
        lock=tomllib.loads((app/'crux.lock').read_text())
        row=[r for r in lock['packages'] if r['name']=='common'][0]
        self.assertEqual((row['source'],row['git'],row['rev']),('git',url,rev))
        self.assertRegex(row['checksum'],'^[0-9a-f]{64}$')
        self.assertNotIn('path',row)
        self.assertNotIn(str(home).replace('\\','/'),(app/'crux.lock').read_text())
        checkouts=[d for d in (home/'git').iterdir()]
        self.assertEqual(len(checkouts),1,checkouts) # scratch removed, one tree
        self.assertFalse((checkouts[0]/'.git').exists())
        # Offline + locked after the first fetch: no network, same lock; the source repo can go.
        locked=(app/'crux.lock').read_bytes()
        shutil.move(str(repo),str(repo)+'-gone')
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked',env=env)
        self.invoke('check','--manifest-path',app/'crux.toml',env=env)
        self.assertEqual((app/'crux.lock').read_bytes(),locked)
        # A cold cache: --offline refuses to fetch (PKG0002); check never fetches (PKG0007).
        cold=dict(env,CRUX_HOME=str(Path(tempfile.mkdtemp(prefix='cold-',dir=WORK))))
        self.assertEqual(self.code(self.invoke('build','--manifest-path',app/'crux.toml','--offline',env=cold,expected=1)),'PKG0002')
        self.assertEqual(self.code(self.invoke('check','--manifest-path',app/'crux.toml',env=cold,expected=1)),'PKG0007')
        self.assertEqual(list(Path(cold['CRUX_HOME']).iterdir()),[])

    def test_git_dependency_rejects_unpinned_and_foreign_sources(self):
        repo,url,rev,home,env,app=self.git_fixture()
        bad={'branch rev':f'{{ git = "{url}", rev = "main" }}',
             'too-short rev':f'{{ git = "{url}", rev = "{rev[:6]}" }}',
             'upper rev':f'{{ git = "{url}", rev = "{rev.upper()}" }}',
             'missing selector':f'{{ git = "{url}" }}',
             'two selectors':f'{{ git = "{url}", tag = "v1", branch = "main" }}',
             'subdir and package':f'{{ git = "{url}", rev = "{rev}", subdir = "a", package = "a" }}',
             'ext transport':f'{{ git = "ext::sh -c touch% pwned", rev = "{rev}" }}',
             'option url':f'{{ git = "-uhttps://x", rev = "{rev}" }}',
             'non-ascii url':f'{{ git = "https://h\u00e9.example/x", rev = "{rev}" }}',
             'plain path url':f'{{ git = "{repo.as_posix()}", rev = "{rev}" }}',
             'path and git':f'{{ git = "{url}", rev = "{rev}", path = "." }}',
             'rev without git':f'{{ path = ".", rev = "{rev}" }}',
             'tag without git':f'{{ path = ".", tag = "v1" }}',
             'branch without git':f'{{ path = ".", branch = "main" }}',
             'subdir without git':f'{{ path = ".", subdir = "sub" }}',
             'package without git':f'{{ path = ".", package = "sub" }}'}
        for name,table in bad.items():
            with self.subTest(name):
                self.set_dependency(app,table)
                self.assertEqual(self.code(self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)),'PKG0001')
        self.assertFalse((home/'git').exists(),'nothing fetched for a refused source')
        # A full hash that names no commit of the repository: fetch fails cleanly, no tree.
        self.set_dependency(app,f'{{ git = "{url}", rev = "{"0"*40}" }}')
        self.assertEqual(self.code(self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)),'PKG0002')
        self.assertEqual(list((home/'git').iterdir()),[])

    def test_git_dependency_content_and_lock_tampering(self):
        repo,url,rev,home,env,app=self.git_fixture()
        self.set_dependency(app,f'{{ git = "{url}", rev = "{rev}" }}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        lock=(app/'crux.lock').read_text()
        checkout=next((home/'git').iterdir())
        # Cached content edited after the fetch: the locked checksum refuses it.
        source=checkout/'src/lib.cx'
        original=source.read_bytes()
        source.write_text('module lib; pub fn value():i32{return 7;}')
        failed=self.invoke('build','--manifest-path',app/'crux.toml','--locked',env=env,expected=1)
        self.assertEqual(self.code(failed),'PKG0007',failed)
        self.assertIn('checksum',failed['diagnostics'][0]['message'])
        source.write_bytes(original)
        # A link planted in the cache is refused (never followed out of the checkout).
        try:
            os.symlink(str(app),str(checkout/'escape'),target_is_directory=True)
        except OSError:
            subprocess.run(['cmd','/c','mklink','/J',str(checkout/'escape'),str(app)],capture_output=True,check=True)
        failed=self.invoke('build','--manifest-path',app/'crux.toml','--locked',env=dict(env),expected=1)
        self.assertEqual(self.code(failed),'PKG0007',failed)
        self.assertIn('link',failed['diagnostics'][0]['message'])
        os.rmdir(checkout/'escape') if os.path.isdir(checkout/'escape') and not os.path.islink(checkout/'escape') else os.unlink(checkout/'escape')
        # Hostile lock rows: a wrong checksum, a foreign transport, a non-hex checksum.
        checksum=re.search(r"checksum = '([0-9a-f]{64})'",lock).group(1)
        for name,text in {'checksum':lock.replace(checksum,'0'*64),
                          'transport':lock.replace(f"git = '{url}'","git = 'ext::sh -c id'"),
                          'digest':lock.replace(checksum,'z'*64),
                          'path field':lock.replace("source = 'git'","source = 'git'\npath = '.'")}.items():
            with self.subTest(name):
                self.assertNotEqual(text,lock)
                (app/'crux.lock').write_text(text)
                self.assertEqual(self.code(self.invoke('build','--manifest-path',app/'crux.toml','--locked',env=env,expected=1)),'PKG0007')
        (app/'crux.lock').write_text(lock)
        self.invoke('build','--manifest-path',app/'crux.toml','--locked',env=env)

    def test_git_dependency_path_escape_and_no_hooks(self):
        repo,url,rev,home,env,app=self.git_fixture()
        # A fetched package's path dependency must stay inside its checkout.
        (repo/'crux.toml').write_text('[package]\nname = "common"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                      '[dependencies]\nsibling = { path = "../.." }\n')
        self.git(repo,'commit','-q','-am','escape')
        escape=self.git(repo,'rev-parse','HEAD')
        self.set_dependency(app,f'{{ git = "{url}", rev = "{escape}" }}')
        failed=self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)
        self.assertEqual(self.code(failed),'PKG0001',failed)
        self.assertIn('escapes',failed['diagnostics'][0]['message'])
        # One level of nesting must not lift the limit: checkout/sub is held to the checkout root.
        (repo/'sub/src').mkdir(parents=True)
        (repo/'sub/src/lib.cx').write_text('module lib;')
        (repo/'sub/crux.toml').write_text('[package]\nname = "sub"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                          '[dependencies]\nout = { path = "../../../.." }\n')
        (repo/'crux.toml').write_text('[package]\nname = "common"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                      '[dependencies]\nsub = { path = "sub" }\n')
        self.git(repo,'add','-A')
        self.git(repo,'commit','-q','-m','nested escape')
        nested=self.git(repo,'rev-parse','HEAD')
        self.set_dependency(app,f'{{ git = "{url}", rev = "{nested}" }}')
        failed=self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)
        self.assertEqual(self.code(failed),'PKG0001',failed)
        self.assertIn('escapes',failed['diagnostics'][0]['message'])
        # No code runs at fetch: a user-level hooks directory (GIT_CONFIG_GLOBAL) is overridden.
        hooks=Path(tempfile.mkdtemp(prefix='hooks-',dir=WORK))
        marker=hooks/'ran'
        for hook in ('post-checkout','reference-transaction','post-index-change'):
            (hooks/hook).write_text(f'#!/bin/sh\necho ran > "{marker.as_posix()}"\n')
            (hooks/hook).chmod(0o755)
        config=hooks/'gitconfig'
        config.write_text(f'[core]\n\thooksPath = {hooks.as_posix()}\n')
        hooked=dict(env,GIT_CONFIG_GLOBAL=str(config))
        self.git(repo,'checkout','-q','--detach',rev,env=hooked)
        self.assertTrue(marker.exists(),'fixture hook must run under plain git')
        marker.unlink()
        self.set_dependency(app,f'{{ git = "{url}", rev = "{rev}" }}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=hooked)
        self.assertFalse(marker.exists(),'a git hook ran during crux fetch')

    def test_add_git_dependency(self):
        repo,url,rev,home,env,app=self.git_fixture()
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n')
        manifest=app/'crux.toml'
        # Refused before anything is written: a branch name, --git without --rev, both sources.
        for args,code in ((('--git',url,'--rev','main'),'PKG0001'),(('--git',url),'PKG0001'),
                          (('--git',url,'--rev',rev,'--path',repo),'PKG0001'),
                          (('--git','ext::sh -c x','--rev',rev),'PKG0001')):
            failed=self.invoke('add','common',*args,'--manifest-path',manifest,env=env,expected=1)
            self.assertEqual(self.code(failed),code,failed)
            self.assertNotIn('common',manifest.read_text())
        self.invoke('add','common','--git',url,'--rev',rev,'--manifest-path',manifest,env=env)
        deps=tomllib.loads(manifest.read_text())['dependencies']
        self.assertEqual(deps['common'],{'git':url,'rev':rev})
        row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='common'][0]
        self.assertEqual((row['source'],row['rev']),('git',rev))
        self.invoke('run','--manifest-path',manifest,'--locked','--offline',env=env)
        # The same source again is a no-op even under --locked; another rev is refused there.
        before=(manifest.read_bytes(),(app/'crux.lock').read_bytes())
        self.invoke('add','common','--git',url,'--rev',rev,'--manifest-path',manifest,'--locked',env=env)
        other='0'*40
        failed=self.invoke('add','common','--git',url,'--rev',other,'--manifest-path',manifest,'--locked',env=env,expected=1)
        self.assertEqual(self.code(failed),'PKG0007',failed)
        self.assertEqual((manifest.read_bytes(),(app/'crux.lock').read_bytes()),before)

    def test_update_rewrites_lock_and_verifies_checksums(self):
        repo,url,rev,home,env,app=self.git_fixture()
        self.set_dependency(app,f'{{ git = "{url}", rev = "{rev}" }}')
        manifest,lock=app/'crux.toml',app/'crux.lock'
        self.invoke('fetch','--manifest-path',manifest,env=env)
        pinned=lock.read_text()
        # Unchanged manifests: the fresh lock equals the one fetch wrote.
        self.assertEqual(len(tomllib.loads(pinned)['packages']),2)
        self.invoke('update','--manifest-path',manifest,env=env)
        self.assertEqual(lock.read_text(),pinned)
        for args in (('update','--locked'),('update','nope'),('update','a','b')):
            failed=self.invoke(*args,'--manifest-path',manifest,env=env,expected=1)
            self.assertEqual(self.code(failed),'PKG0001',failed)
        # A tampered cache: update refuses (content changed under the locked rev), lock untouched.
        cached=next(d for d in (home/'git').iterdir())/'src/lib.cx'
        cached.write_text('module lib; pub fn value():i32{return 7;}')
        failed=self.invoke('update','--manifest-path',manifest,env=env,expected=1)
        self.assertEqual(self.code(failed),'PKG0007',failed)
        self.assertIn('locked rev',failed['diagnostics'][0]['message'])
        self.assertEqual(lock.read_text(),pinned)
        # `update common --offline` cannot repair it (no fetch); `update common` re-fetches.
        failed=self.invoke('update','common','--offline','--manifest-path',manifest,env=env,expected=1)
        self.assertEqual(self.code(failed),'PKG0007',failed)
        self.invoke('update','common','--manifest-path',manifest,env=env)
        self.assertIn('42',cached.read_text())
        self.assertEqual(lock.read_text(),pinned)
        self.invoke('run','--manifest-path',manifest,'--locked','--offline',env=env)
        # Hostile old lock rows only ever make update refuse; nothing is fetched because of them.
        hostile=pinned.replace(url,(WORK/'never-fetched').as_uri())
        lock.write_text(hostile)
        self.invoke('update','--manifest-path',manifest,'--offline',env=env)
        self.assertEqual(lock.read_text(),pinned)
        self.assertFalse((WORK/'never-fetched').exists())

    def workspace(self,members='["app", "common"]',package=False):
        app=self.new('app')
        self.new('common',True)
        (app/'src/main.cx').write_text('module main; import common; fn main():i32{if(common::value()==42){return 0;}return 1;}')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\ncommon = { path = "../common" }\n')
        for made in ('app','common'):
            (self.root/made/'crux.lock').unlink(missing_ok=True) # crux new writes one
        head='[package]\nname = "top"\nversion = "0.1.0"\n\n' if package else ''
        (self.root/'crux.toml').write_text(head+f'[workspace]\nmembers = {members}\n')
        if package:
            (self.root/'src').mkdir(exist_ok=True)
            (self.root/'src/main.cx').write_text('module main; fn main():i32{return 0;}')
        return app

    def test_workspace_shares_one_lock(self):
        # D-B20: one crux.lock at the workspace root covers every member; a member command
        # reads it (no member lock) and builds only what that member reaches.
        app=self.workspace()
        fetched=self.invoke('fetch','--manifest-path',self.root/'crux.toml')
        lock=tomllib.loads((self.root/'crux.lock').read_text())
        self.assertEqual(len(lock['members']),2)
        self.assertNotIn('root',lock)
        self.assertEqual(sorted(r['path'] for r in lock['packages']),['app','common'])
        self.assertEqual(len(fetched['packages']),2)
        pinned=(self.root/'crux.lock').read_bytes()
        self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline')
        common=self.invoke('check','--manifest-path',self.root/'common/crux.toml','--locked')
        self.assertEqual(len(common['packages']),1)
        self.assertFalse((app/'crux.lock').exists())
        self.assertFalse((self.root/'common/crux.lock').exists())
        self.assertEqual((self.root/'crux.lock').read_bytes(),pinned)
        # A virtual root only fetches; add in a member writes the workspace lock.
        failed=self.invoke('build','--manifest-path',self.root/'crux.toml',expected=1)
        self.assertEqual(self.code(failed),'PKG0001',failed)
        self.new('extra',True)
        self.invoke('add','extra','--path',self.root/'extra','--manifest-path',app/'crux.toml')
        self.assertFalse((app/'crux.lock').exists())
        self.assertIn('extra',(self.root/'crux.lock').read_text())
        # A changed member list makes the lock stale: --locked refuses, fetch rewrites it.
        (self.root/'crux.toml').write_text('[workspace]\nmembers = ["app", "common", "extra"]\n')
        failed=self.invoke('fetch','--manifest-path',self.root/'crux.toml','--locked',expected=1)
        self.assertEqual(self.code(failed),'PKG0007',failed)
        self.invoke('fetch','--manifest-path',self.root/'crux.toml')
        self.assertEqual(len(tomllib.loads((self.root/'crux.lock').read_text())['members']),3)
        self.invoke('update','--manifest-path',app/'crux.toml')
        self.assertFalse((app/'crux.lock').exists())

    def test_virtual_workspace_root_refuses_before_writing_the_lock(self):
        # PK.1 review: `build` at a root without [package] is PKG0001 and writes no crux.lock.
        self.workspace()
        failed=self.invoke('build','--manifest-path',self.root/'crux.toml',expected=1)
        self.assertEqual(self.code(failed),'PKG0001',failed)
        self.assertFalse((self.root/'crux.lock').exists())

    def test_broken_unrelated_ancestor_manifest(self):
        # PK.1 review: a broken ancestor crux.toml fails only a package it may list.
        app=self.new('app')
        top=self.root/'crux.toml'
        for text,code in (('this is = = not toml','ok'),('[workspace]\nmembers = ["gone"]\n','ok'),
                          ('[workspace]\nmembers = ["app", "gone"]\n','PKG0002'),
                          ('[workspace\nmembers = ["app"]\n','PKG0001'),('[workspace]\nmembers = "app"\n','PKG0001')):
            top.write_text(text)
            if code=='ok':
                self.invoke('check','--manifest-path',app/'crux.toml')
            else:
                self.assertEqual(self.code(self.invoke('check','--manifest-path',app/'crux.toml',expected=1)),code,text)

    def test_workspace_root_package_and_unlisted_package(self):
        app=self.workspace(members='["app", "common"]',package=True)
        self.invoke('run','--manifest-path',self.root/'crux.toml')
        lock=tomllib.loads((self.root/'crux.lock').read_text())
        self.assertEqual(len(lock['members']),3)
        self.invoke('run','--manifest-path',app/'crux.toml','--locked')
        # A package under the root the workspace does not list keeps its own lock.
        alone=self.new('alone')
        self.invoke('run','--manifest-path',alone/'crux.toml')
        self.assertTrue((alone/'crux.lock').exists())

    def test_workspace_members_are_checked(self):
        # Trust boundary (D-B20): members stay inside the root, exist, do not repeat or nest;
        # hostile workspace lock rows are refused or stale, never followed.
        app=self.workspace()
        outside=Path(tempfile.mkdtemp(prefix='outside-',dir=WORK))
        (outside/'crux.toml').write_text('[package]\nname = "o"\nversion = "0.1.0"\n')
        for members,code in ((f'["app", "{outside.as_posix()}"]','PKG0001'),
                             (f'["app", "../{outside.name}"]','PKG0001'),
                             ('["app", "nothing"]','PKG0002'),('["app", "app"]','PKG0001'),
                             ('["app", 7]','PKG0001'),('"app"','PKG0001')):
            (self.root/'crux.toml').write_text(f'[workspace]\nmembers = {members}\n')
            failed=self.invoke('fetch','--manifest-path',app/'crux.toml',expected=1)
            self.assertEqual(self.code(failed),code,(members,failed))
        (self.root/'crux.toml').write_text('[workspace]\nmembers = ["app"]\nexclude = ["x"]\n')
        self.assertEqual(self.code(self.invoke('fetch','--manifest-path',app/'crux.toml',expected=1)),'PKG0001')
        (self.root/'crux.toml').write_text('[workspace]\nmembers = ["app", "common"]\n')
        nested=(self.root/'common/crux.toml')
        original=nested.read_text()
        nested.write_text(original+'\n[workspace]\nmembers = []\n')
        self.assertEqual(self.code(self.invoke('fetch','--manifest-path',app/'crux.toml',expected=1)),'PKG0001')
        nested.write_text(original)
        self.invoke('fetch','--manifest-path',app/'crux.toml')
        text=(self.root/'crux.lock').read_text()
        data=tomllib.loads(text)
        for hostile,code in (('members = [1, 2]','PKG0007'),(f'members = ["{data["members"][1]}", "{data["members"][0]}"]',None)):
            (self.root/'crux.lock').write_text(text.replace('members = '+text.split('members = ')[1].split('\n')[0],hostile))
            failed=self.invoke('check','--manifest-path',app/'crux.toml','--locked',expected=1)
            self.assertEqual(self.code(failed),'PKG0007',(hostile,failed))
            if code is None:
                self.invoke('fetch','--manifest-path',app/'crux.toml')
                self.assertEqual((self.root/'crux.lock').read_text(),text)

    def test_git_dependency_ignores_user_git_config(self):
        # D-B18: git runs with a clean config. The user's global file and GIT_CONFIG_COUNT
        # injection both rewrite the URL to a missing repository (insteadOf); plain git follows
        # the rewrite and fails, crux fetch never reads either and succeeds.
        repo,url,rev,home,env,app=self.git_fixture()
        self.set_dependency(app,f'{{ git = "{url}", rev = "{rev}" }}')
        missing=(WORK/'no-such-repo').as_uri()+'/'
        config=Path(tempfile.mkdtemp(prefix='gitcfg-',dir=WORK))/'gitconfig'
        config.write_text(f'[url "{missing}"]\n\tinsteadOf = {url}\n[credential]\n\thelper = !false\n')
        injected={'GIT_CONFIG_COUNT':'1','GIT_CONFIG_KEY_0':f'url.{missing}.insteadOf','GIT_CONFIG_VALUE_0':url}
        for extra in ({'GIT_CONFIG_GLOBAL':str(config)},injected):
            hostile=dict(env,**extra)
            plain=subprocess.run(['git','ls-remote',url],capture_output=True,text=True,env=hostile,timeout=60*SLOW)
            self.assertNotEqual(plain.returncode,0,'fixture rewrite must break plain git')
            self.invoke('fetch','--manifest-path',app/'crux.toml',env=hostile)
            shutil.rmtree(home/'git')

    def test_git_dependency_refuses_git_without_clean_config(self):
        # PK.1 review: git < 2.32 ignores GIT_CONFIG_GLOBAL (it would read the user's config);
        # fetching with one is refused before any fetch. Fake git = a script printing a version.
        repo,url,rev,home,env,app=self.git_fixture()
        self.set_dependency(app,f'{{ git = "{url}", rev = "{rev}" }}')
        bin_dir=Path(tempfile.mkdtemp(prefix='fakegit-',dir=WORK))
        for version,code in (('git version 2.31.8','PKG0002'),('not git','PKG0002')):
            if os.name=='nt':
                fake=bin_dir/'git.bat'
                fake.write_text(f'@echo {version}\r\n')
            else:
                fake=bin_dir/'git'
                fake.write_text(f'#!/bin/sh\necho "{version}"\n')
                fake.chmod(0o755)
            for selector in (f'{{ git = "{url}", rev = "{rev}" }}',
                             f'{{ git = "{url}", tag = "v1.0.0" }}',
                             f'{{ git = "{url}", rev = "{rev[:10]}" }}'):
                self.set_dependency(app,selector)
                failed=self.invoke('fetch','--manifest-path',app/'crux.toml',env=dict(env,CRUX_GIT=str(fake)),expected=1)
                self.assertEqual(self.code(failed),code,failed)
                self.assertIn('2.32',failed['diagnostics'][0]['message'],failed)
                self.assertFalse((home/'git').exists() and any((home/'git').iterdir()))
        self.set_dependency(app,f'{{ git = "{url}", rev = "{rev}" }}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)

    def test_git_dependency_cache_sweeps_discarded_leftovers(self):
        # PK.1 review: a discard killed between rename and removal leaves `<key>.old-<x>`; the
        # next cache open removes it (a `.tmp-` scratch may be a fetch in flight: kept).
        repo,url,rev,home,env,app=self.git_fixture()
        self.set_dependency(app,f'{{ git = "{url}", rev = "{rev}" }}')
        old=home/'git'/('0123456789abcdef0123456789abcdef.old-'+'a'*16)
        scratch=home/'git'/('0123456789abcdef0123456789abcdef.tmp-'+'b'*16)
        for made in (old,scratch):
            (made/'src').mkdir(parents=True)
            (made/'src/lib.cx').write_text('x')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        self.assertFalse(old.exists())
        self.assertTrue(scratch.exists())

    def test_git_dependency_with_nested_path_dependency_stays_portable(self):
        # A multi-package repository: common's own manifest takes `leaf` from `leaf/` in the same
        # checkout. Both are `source = "git"` rows (leaf with `subdir`), no cache path in the lock.
        repo,url,rev,home,env,app=self.git_fixture()
        (repo/'leaf/src').mkdir(parents=True)
        (repo/'leaf/src/lib.cx').write_text('module lib; pub fn value():i32{return 42;}')
        (repo/'leaf/crux.toml').write_text('[package]\nname = "leaf"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (repo/'src/lib.cx').write_text('module lib; import leaf; pub fn value():i32{return leaf::value();}')
        (repo/'crux.toml').write_text('[package]\nname = "common"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                      '[dependencies]\nleaf = { path = "leaf" }\n')
        self.git(repo,'add','-A')
        self.git(repo,'commit','-q','-m','leaf')
        rev=self.git(repo,'rev-parse','HEAD')
        self.set_dependency(app,f'{{ git = "{url}", rev = "{rev}" }}')
        built=self.invoke('run','--manifest-path',app/'crux.toml',env=env)
        self.assertEqual(len(built['packages']),3)
        text=(app/'crux.lock').read_text()
        rows={r['name']:r for r in tomllib.loads(text)['packages']}
        self.assertEqual((rows['leaf']['source'],rows['leaf']['subdir']),('git','leaf'))
        self.assertEqual((rows['leaf']['git'],rows['leaf']['rev']),(url,rev))
        self.assertNotIn('subdir',rows['common'])
        self.assertEqual(rows['leaf']['checksum'],rows['common']['checksum'])
        self.assertNotIn('path',rows['common'])
        self.assertNotIn('path',rows['leaf'])
        self.assertNotIn(str(home).replace('\\','/'),text)
        self.assertNotIn('AppData',text)
        # A second machine (another CRUX_HOME): fetch fills its cache, then offline + locked works
        # against the same, unchanged lock.
        other=dict(env,CRUX_HOME=str(Path(tempfile.mkdtemp(prefix='home2-',dir=WORK))))
        self.invoke('fetch','--manifest-path',app/'crux.toml','--locked',env=other)
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked',env=other)
        self.assertEqual((app/'crux.lock').read_text(),text)
        # A locked subdir may not leave the checkout.
        for bad in ('../leaf','/leaf','leaf/../../x','a\\\\b','C:x','leaf/'):
            tampered=text.replace("subdir = 'leaf'",f"subdir = '{bad}'")
            self.assertNotEqual(tampered,text)
            (app/'crux.lock').write_text(tampered)
            self.assertEqual(self.code(self.invoke('build','--manifest-path',app/'crux.toml','--offline','--locked',env=other,expected=1)),'PKG0007',bad)
        (app/'crux.lock').write_text(text)

    def test_git_dependency_ignores_inherited_git_environment(self):
        # `crux fetch` runs from git hooks (pre-push builds), which export GIT_DIR and friends.
        # They must neither redirect the fetch into the user's repository nor let cleanup delete it.
        repo,url,rev,home,env,app=self.git_fixture()
        sentinel=Path(tempfile.mkdtemp(prefix='sentinel-',dir=WORK))
        self.git(sentinel,'init','-q')
        (sentinel/'precious.txt').write_text('history')
        self.git(sentinel,'add','-A')
        self.git(sentinel,'commit','-q','-m','precious')
        head=self.git(sentinel,'rev-parse','HEAD')
        hooked=dict(env,GIT_DIR=str(sentinel/'.git'),GIT_WORK_TREE=str(sentinel),
                    GIT_INDEX_FILE=str(sentinel/'.git/index'),GIT_COMMON_DIR=str(sentinel/'.git'),
                    GIT_OBJECT_DIRECTORY=str(sentinel/'.git/objects'),GIT_PREFIX='')
        self.set_dependency(app,f'{{ git = "{url}", rev = "{rev}" }}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=hooked)
        self.assertTrue((sentinel/'.git').is_dir(),'the sentinel repository was moved')
        self.assertEqual(self.git(sentinel,'rev-parse','HEAD'),head)
        self.assertEqual((sentinel/'precious.txt').read_text(),'history')
        self.assertEqual(self.git(sentinel,'status','--porcelain'),'')
        self.assertEqual(len(list((home/'git').iterdir())),1)
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked',env=hooked)

    def test_git_dependency_tag_branch_and_short_rev(self):
        # G0.1: tag (lightweight & annotated), branch (plain build keeps locked rev; update advances),
        # short rev, warm --offline --locked, and cold --offline PKG0002.
        repo,url,rev1,home,env,app=self.git_fixture('module lib; pub fn value():i32{return 41;}')
        self.git(repo,'tag','-a','v0.1.0','-m','annotated v0.1.0')
        (repo/'src/lib.cx').write_text('module lib; pub fn value():i32{return 42;}')
        self.git(repo,'commit','-q','-am','v2')
        rev2=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','v0.2.0')
        branch=self.git(repo,'rev-parse','--abbrev-ref','HEAD')

        # 1. Annotated tag: pins peeled commit hash in lock; manifest keeps tag.
        self.set_dependency(app,f'{{ git = "{url}", tag = "v0.1.0" }}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        lock=tomllib.loads((app/'crux.lock').read_text())
        row=[r for r in lock['packages'] if r['name']=='common'][0]
        self.assertEqual((row['rev'],row['tag']),(rev1,'v0.1.0'))
        self.assertIn('tag = ',(app/'crux.toml').read_text())
        self.assertNotIn('rev = ',(app/'crux.toml').read_text())

        # 2. Lightweight tag: builds and runs; warm --offline --locked works; cold --offline is PKG0002.
        self.set_dependency(app,f'{{ git = "{url}", tag = "v0.2.0" }}')
        self.invoke('run','--manifest-path',app/'crux.toml',env=env)
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked',env=env)
        cold=dict(env,CRUX_HOME=str(Path(tempfile.mkdtemp(prefix='cold-',dir=WORK))))
        self.assertEqual(self.code(self.invoke('build','--manifest-path',app/'crux.toml','--offline',env=cold,expected=1)),'PKG0002')

        # 3. Short rev (12 hex): resolves to full 40-hex rev in lock, runs offline --locked.
        self.set_dependency(app,f'{{ git = "{url}", rev = "{rev2[:12]}" }}')
        self.invoke('run','--manifest-path',app/'crux.toml',env=env)
        row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='common'][0]
        self.assertEqual(row['rev'],rev2)
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked',env=env)
        self.assertEqual(self.code(self.invoke('update','--manifest-path',app/'crux.toml','--offline',env=cold,expected=1)),'PKG0002')

        # 4. Branch: plain build keeps locked rev even when remote advances; update advances it.
        self.set_dependency(app,f'{{ git = "{url}", branch = "{branch}" }}')
        self.invoke('run','--manifest-path',app/'crux.toml',env=env)
        row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='common'][0]
        self.assertEqual((row['rev'],row['branch']),(rev2,branch))
        (repo/'src/lib.cx').write_text('module lib; pub fn value():i32{return 43;}')
        self.git(repo,'commit','-q','-am','v3')
        rev3=self.git(repo,'rev-parse','HEAD')
        # Plain build/run keeps rev2 (exit 0 because value()==42) and never re-resolves branch.
        self.invoke('run','--manifest-path',app/'crux.toml',env=env)
        row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='common'][0]
        self.assertEqual(row['rev'],rev2)
        # update --offline refuses to re-resolve branch.
        self.assertEqual(self.code(self.invoke('update','--manifest-path',app/'crux.toml','--offline',env=env,expected=1)),'PKG0002')
        # update advances branch to rev3.
        self.invoke('update','--manifest-path',app/'crux.toml',env=env)
        row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='common'][0]
        self.assertEqual(row['rev'],rev3)
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked',env=env,expected=1)

    def test_git_dependency_moved_tag_locked_and_update(self):
        # G0.1: moving a tag upstream causes online --locked to fail (PKG0007), --offline --locked
        # to succeed from warm cache, and `update` to re-resolve + emit a moved-tag warning.
        repo,url,rev1,home,env,app=self.git_fixture()
        self.git(repo,'tag','v1.0.0')
        self.set_dependency(app,f'{{ git = "{url}", tag = "v1.0.0" }}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        (repo/'src/lib.cx').write_text('module lib; pub fn value():i32{return 99;}')
        self.git(repo,'commit','-q','-am','moved')
        rev2=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','-f','v1.0.0',rev2)
        # Online --locked refuses moved tag with PKG0007.
        failed=self.invoke('build','--manifest-path',app/'crux.toml','--locked',env=env,expected=1)
        self.assertEqual(self.code(failed),'PKG0007',failed)
        self.assertIn('moved',failed['diagnostics'][0]['message'])
        # Offline --locked uses warm cache without hitting remote.
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked',env=env)
        # `update` re-resolves and emits a clear warning.
        upd=subprocess.run([str(TOOL),'update','--manifest-path',str(app/'crux.toml'),'--format','json'],
                           cwd=self.root,capture_output=True,text=True,timeout=45*SLOW,env=env)
        self.assertEqual(upd.returncode,0,upd.stdout+upd.stderr)
        data=json.loads(upd.stdout)
        self.assertTrue(data.get('warnings'),data)
        self.assertIn('v1.0.0',data['warnings'][0])
        self.assertIn(rev1,data['warnings'][0])
        self.assertIn(rev2,data['warnings'][0])
        self.assertIn('warning:',upd.stderr)
        row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='common'][0]
        self.assertEqual(row['rev'],rev2)
        # Subsequent update with no move emits no warnings.
        again=self.invoke('update','--manifest-path',app/'crux.toml',env=env)
        self.assertNotIn('warnings',again)

    def test_git_dependency_semver_version_and_conflict(self):
        # G0.1: semver version requirement selects highest matching tag, unifies constraints across
        # the graph, and reports a clear PKG0001 naming both requirers on conflict.
        repo,url,_,home,env,app=self.git_fixture('module lib; pub fn value():i32{return 10;}')
        self.git(repo,'tag','v1.0.0')
        (repo/'src/lib.cx').write_text('module lib; pub fn value():i32{return 42;}')
        self.git(repo,'commit','-q','-am','1.2.0')
        rev120=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','v1.2.0')
        (repo/'src/lib.cx').write_text('module lib; pub fn value():i32{return 125;}')
        self.git(repo,'commit','-q','-am','1.2.5')
        rev125=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','v1.2.5')
        (repo/'src/lib.cx').write_text('module lib; pub fn value():i32{return 130;}')
        self.git(repo,'commit','-q','-am','1.3.0-rc.1')
        self.git(repo,'tag','v1.3.0-rc.1')
        (repo/'src/lib.cx').write_text('module lib; pub fn value():i32{return 200;}')
        self.git(repo,'commit','-q','-am','2.0.0')
        rev200=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','v2.0.0')

        # ^1.2 skips prerelease 1.3.0-rc.1 and 2.0.0 -> picks v1.2.5
        for req,expected_rev,expected_tag in (('^1.2',rev125,'v1.2.5'),
                                             ('~1.2.0',rev125,'v1.2.5'),
                                             ('>=1.0, <1.2.5',rev120,'v1.2.0'),
                                             ('=1.2.0',rev120,'v1.2.0'),
                                             ('^2.0',rev200,'v2.0.0')):
            with self.subTest(req=req):
                self.set_dependency(app,f'{{ git = "{url}", version = "{req}" }}')
                self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
                row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='common'][0]
                self.assertEqual((row['rev'],row['tag']),(expected_rev,expected_tag))

        # Diamond graph: app wants ^1.0, mid wants >=1.0, <1.2.5 -> unifies on v1.2.0 (value() == 42).
        mid=self.new('mid',True)
        (mid/'crux.toml').write_text('[package]\nname = "mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                     f'[dependencies]\ncommon = {{ git = "{url}", version = ">=1.0, <1.2.5" }}\n')
        (mid/'src/lib.cx').write_text('module lib; import common; pub fn answer():i32{return common::value();}')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n'
                                     f'[dependencies]\ncommon = {{ git = "{url}", version = "^1.0" }}\nmid = {{ path = "../mid" }}\n')
        (app/'src/main.cx').write_text('module main; import common; import mid; fn main():i32{if(common::value()==42 && mid::answer()==42){return 0;}return 1;}')
        self.invoke('run','--manifest-path',app/'crux.toml',env=env)
        row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='common'][0]
        self.assertEqual((row['rev'],row['tag']),(rev120,'v1.2.0'))

        # Conflicting version constraints across graph -> PKG0001 naming both requirers.
        (mid/'crux.toml').write_text('[package]\nname = "mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                     f'[dependencies]\ncommon = {{ git = "{url}", version = "^2.0" }}\n')
        failed=self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)
        self.assertEqual(self.code(failed),'PKG0001',failed)
        msg=failed['diagnostics'][0]['message']
        self.assertIn('app',msg)
        self.assertIn('mid',msg)

        # Three-way semver conflict: app (>=1.0) is compatible with both a_mid (^1.0) and
        # b_mid (^2.0), so the diagnostic names the actual conflicting pair (a_mid and b_mid).
        a_mid=self.new('a_mid',True)
        (a_mid/'crux.toml').write_text('[package]\nname = "a_mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                       f'[dependencies]\ncommon = {{ git = "{url}", version = "^1.0" }}\n')
        (a_mid/'src/lib.cx').write_text('module lib; import common; pub fn aval():i32{return common::value();}')
        b_mid=self.new('b_mid',True)
        (b_mid/'crux.toml').write_text('[package]\nname = "b_mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                       f'[dependencies]\ncommon = {{ git = "{url}", version = "^2.0" }}\n')
        (b_mid/'src/lib.cx').write_text('module lib; import common; pub fn bval():i32{return common::value();}')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'common = {{ git = "{url}", version = ">=1.0" }}\n'
                                     'a_mid = { path = "../a_mid" }\n'
                                     'b_mid = { path = "../b_mid" }\n')
        failed3=self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)
        self.assertEqual(self.code(failed3),'PKG0001',failed3)
        msg3=failed3['diagnostics'][0]['message']
        self.assertIn('a_mid',msg3)
        self.assertIn('b_mid',msg3)
        self.assertNotIn("'app'",msg3)

    def test_git_dependency_monorepo_subdir_and_package(self):
        # G0.1: monorepo selection via `subdir` and `package` (workspace members + nested packages),
        # `<pkg>-vX.Y.Z` semver tags, missing/ambiguous package errors (PKG0001).
        repo=Path(tempfile.mkdtemp(prefix='monorepo-',dir=WORK))
        url=repo.as_uri()
        home=Path(tempfile.mkdtemp(prefix='home-',dir=WORK))
        env=dict(os.environ,CRUX_HOME=str(home))
        (repo/'crux.toml').write_text('[workspace]\nmembers = ["packages/weft", "packages/syn"]\n')
        for pkg,val in (('weft',20),('syn',22)):
            p=repo/'packages'/pkg/'src'
            p.mkdir(parents=True)
            (repo/'packages'/pkg/'crux.toml').write_text(f'[package]\nname = "{pkg}"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
            (p/'lib.cx').write_text(f'module lib; pub fn value():i32{{return {val};}}')
        self.git(repo,'init','-q')
        self.git(repo,'add','-A')
        self.git(repo,'commit','-q','-m','initial')
        self.git(repo,'tag','weft-v0.1.0')
        self.git(repo,'tag','syn-v0.3.0')
        (repo/'packages/weft/src/lib.cx').write_text('module lib; pub fn value():i32{return 21;}')
        self.git(repo,'commit','-q','-am','weft 0.1.2')
        rev_weft12=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','weft-v0.1.2')
        (repo/'packages/weft/src/lib.cx').write_text('module lib; pub fn value():i32{return 25;}')
        self.git(repo,'commit','-q','-am','weft 0.2.0')
        self.git(repo,'tag','weft-v0.2.0')

        app=self.new('mono-app')
        (app/'crux.toml').write_text('[package]\nname = "mono-app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'weft = {{ git = "{url}", version = "^0.1", package = "weft" }}\n'
                                     f'syn = {{ git = "{url}", tag = "syn-v0.3.0", subdir = "packages/syn" }}\n')
        (app/'src/main.cx').write_text('module main; import weft; import syn; fn main():i32{if(weft::value()+syn::value()==43){return 0;}return 1;}')
        self.invoke('run','--manifest-path',app/'crux.toml',env=env)
        rows={r['name']:r for r in tomllib.loads((app/'crux.lock').read_text())['packages']}
        self.assertEqual((rows['weft']['subdir'],rows['weft']['rev'],rows['weft']['tag']),('packages/weft',rev_weft12,'weft-v0.1.2'))
        self.assertEqual((rows['syn']['subdir'],rows['syn']['tag']),('packages/syn','syn-v0.3.0'))
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked',env=env)

        # Missing package -> PKG0001.
        self.set_dependency(app,f'{{ git = "{url}", tag = "weft-v0.1.2", package = "missing" }}')
        self.assertEqual(self.code(self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)),'PKG0001')

        # Non-workspace nested packages + ambiguous duplicate package -> PKG0001.
        nested_repo=Path(tempfile.mkdtemp(prefix='nested-',dir=WORK))
        for sub in ('a','b'):
            d=nested_repo/'pkgs'/sub/'src'
            d.mkdir(parents=True)
            (nested_repo/'pkgs'/sub/'crux.toml').write_text('[package]\nname = "dup"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
            (d/'lib.cx').write_text('module lib; pub fn value():i32{return 42;}')
        (nested_repo/'pkgs/solo/src').mkdir(parents=True)
        (nested_repo/'pkgs/solo/crux.toml').write_text('[package]\nname = "solo"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (nested_repo/'pkgs/solo/src/lib.cx').write_text('module lib; pub fn value():i32{return 42;}')
        self.git(nested_repo,'init','-q')
        self.git(nested_repo,'add','-A')
        self.git(nested_repo,'commit','-q','-m','nested')
        self.git(nested_repo,'tag','v1.0.0')
        self.set_dependency(app,f'{{ git = "{nested_repo.as_uri()}", tag = "v1.0.0", package = "solo" }}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        self.set_dependency(app,f'{{ git = "{nested_repo.as_uri()}", tag = "v1.0.0", package = "dup" }}')
        self.assertEqual(self.code(self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)),'PKG0001')

    def test_add_git_dependency_selectors_and_monorepo(self):
        # G0.1: `crux add <alias> --git URL [--rev | --tag | --branch | --version] [--subdir | --package]`.
        repo,url,rev,home,env,app=self.git_fixture()
        (repo/'packages/sub/src').mkdir(parents=True)
        (repo/'packages/sub/crux.toml').write_text('[package]\nname = "subpkg"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (repo/'packages/sub/src/lib.cx').write_text('module lib; pub fn value():i32{return 42;}')
        self.git(repo,'add','-A')
        self.git(repo,'commit','-q','-m','sub')
        rev2=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','v1.4.0')
        branch=self.git(repo,'rev-parse','--abbrev-ref','HEAD')

        manifest=app/'crux.toml'
        cases=(('--tag','v1.4.0','--package','subpkg',{'git':url,'tag':'v1.4.0','package':'subpkg'}),
               ('--branch',branch,'--subdir','packages/sub',{'git':url,'branch':branch,'subdir':'packages/sub'}),
               ('--version','^1.2','--package','subpkg',{'git':url,'version':'^1.2','package':'subpkg'}),
               ('--rev',rev2[:10],'--subdir','packages/sub',{'git':url,'rev':rev2[:10],'subdir':'packages/sub'}))
        for a,b,c,d,expected_tbl in cases:
            with self.subTest(expected=expected_tbl):
                manifest.write_text('[package]\nname = "app"\nversion = "0.1.0"\n')
                (app/'crux.lock').unlink(missing_ok=True)
                self.invoke('add','subpkg','--git',url,a,b,c,d,'--manifest-path',manifest,env=env)
                self.assertEqual(tomllib.loads(manifest.read_text())['dependencies']['subpkg'],expected_tbl)
                row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='subpkg'][0]
                self.assertEqual((row['rev'],row['subdir']),(rev2,'packages/sub'))
                # Idempotent under --locked; conflicting flags fail PKG0001.
                self.invoke('add','subpkg','--git',url,a,b,c,d,'--manifest-path',manifest,'--locked',env=env)

        for bad_args in (('--git',url,'--tag','v1.4.0','--branch',branch),
                         ('--git',url,'--tag','v1.4.0','--subdir','packages/sub','--package','subpkg'),
                         ('--path',repo,'--tag','v1.4.0'),
                         ('--tag','v1.4.0'),
                         ('--version','^1.0')):
            self.assertEqual(self.code(self.invoke('add','x',*bad_args,'--manifest-path',manifest,env=env,expected=1)),'PKG0001',bad_args)

    def test_git_dependency_adversarial_selectors(self):
        # G0.1 security boundary: adversarial tag/branch/version/subdir/package values -> PKG0001, empty cache.
        repo,url,rev,home,env,app=self.git_fixture()
        manifest=app/'crux.toml'
        bad_refs=('--upload-pack=evil','../escape','a b','a\nb','a\x7fb','x'*257,'a..b','a//b','a@{0}','a~1','a^1','a:b','a*b','a?b','a[b]','v1.lock')
        for field in ('tag','branch'):
            for val in bad_refs:
                with self.subTest(field=field,val=repr(val)):
                    manifest.write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n'
                                        f'[dependencies]\ncommon = {{ git = {json.dumps(url)}, {field} = {json.dumps(val)} }}\n')
                    self.assertEqual(self.code(self.invoke('fetch','--manifest-path',manifest,env=env,expected=1)),'PKG0001')
                    self.assertEqual(self.code(self.invoke('add','common','--git',url,f'--{field}={val}','--manifest-path',manifest,env=env,expected=1)),'PKG0001')
        for val in ('--upload-pack=evil','../escape','a\nb','^1.0'*90,'^1..2','bad'):
            manifest.write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n'
                                f'[dependencies]\ncommon = {{ git = {json.dumps(url)}, version = {json.dumps(val)} }}\n')
            self.assertEqual(self.code(self.invoke('fetch','--manifest-path',manifest,env=env,expected=1)),'PKG0001')
        for val in ('--upload-pack=evil','../escape','/abs','C:drive','a\\b','a b','a/./b','x'*257):
            manifest.write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n'
                                f'[dependencies]\ncommon = {{ git = {json.dumps(url)}, rev = {json.dumps(rev)}, subdir = {json.dumps(val)} }}\n')
            self.assertEqual(self.code(self.invoke('fetch','--manifest-path',manifest,env=env,expected=1)),'PKG0001')
        for val in ('--evil','../escape','a/b','a b','x'*257,'a..b'):
            manifest.write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n'
                                f'[dependencies]\ncommon = {{ git = {json.dumps(url)}, rev = {json.dumps(rev)}, package = {json.dumps(val)} }}\n')
            self.assertEqual(self.code(self.invoke('fetch','--manifest-path',manifest,env=env,expected=1)),'PKG0001')
        self.assertFalse((home/'git').exists(),'adversarial selectors must never populate cache')

    def test_git_dependency_diamond_branch_kept_pins(self):
        # Finding 1: kept_pins applies across all requirers in a diamond branch graph so
        # `update other --offline`, `add other --offline`, and online `add other` keep the
        # untouched branch dependency pinned instead of hitting the remote or advancing it.
        repo,url,rev1,home,env,app=self.git_fixture('module lib; pub fn value():i32{return 41;}')
        branch=self.git(repo,'rev-parse','--abbrev-ref','HEAD')
        other_repo=Path(tempfile.mkdtemp(prefix='othergit-',dir=WORK))
        (other_repo/'crux.toml').write_text('[package]\nname = "other"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (other_repo/'src').mkdir()
        (other_repo/'src/lib.cx').write_text('module lib; pub fn bias():i32{return 1;}')
        self.git(other_repo,'init','-q')
        self.git(other_repo,'add','-A')
        self.git(other_repo,'commit','-q','-m','other1')
        other_url=other_repo.as_uri()
        other_rev=self.git(other_repo,'rev-parse','HEAD')

        mid=self.new('mid',True)
        (mid/'crux.toml').write_text('[package]\nname = "mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                     f'[dependencies]\ncommon = {{ git = "{url}", branch = "{branch}" }}\n')
        (mid/'src/lib.cx').write_text('module lib; import common; pub fn answer():i32{return common::value();}')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'common = {{ git = "{url}", branch = "{branch}" }}\n'
                                     'mid = { path = "../mid" }\n'
                                     f'other = {{ git = "{other_url}", rev = "{other_rev}" }}\n')
        (app/'src/main.cx').write_text('module main; import common; import mid; import other;\n'
                                       'fn main():i32{if(common::value()+other::bias()==42 && mid::answer()==41){return 0;}return 1;}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)

        # Advance common upstream after lock is written.
        (repo/'src/lib.cx').write_text('module lib; pub fn value():i32{return 99;}')
        self.git(repo,'commit','-q','-am','advance')
        rev2=self.git(repo,'rev-parse','HEAD')
        self.assertNotEqual(rev1,rev2)

        # 1. `update other --offline` keeps common at rev1 without touching remote.
        self.invoke('update','other','--offline','--manifest-path',app/'crux.toml',env=env)
        common_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='common'][0]
        self.assertEqual(common_row['rev'],rev1)

        # 2. `add extra --path ... --offline` keeps common at rev1 without touching remote.
        extra=self.new('extra',True)
        (extra/'src/lib.cx').write_text('module lib; pub fn x():i32{return 0;}')
        self.invoke('add','extra','--path',extra,'--offline','--manifest-path',app/'crux.toml',env=env)
        common_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='common'][0]
        self.assertEqual(common_row['rev'],rev1)

        # 3. Online `add extra2 --path ...` does not silently advance common to rev2.
        extra2=self.new('extra2',True)
        (extra2/'src/lib.cx').write_text('module lib; pub fn y():i32{return 0;}')
        self.invoke('add','extra2','--path',extra2,'--manifest-path',app/'crux.toml',env=env)
        common_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='common'][0]
        self.assertEqual(common_row['rev'],rev1)

    def test_git_dependency_package_subdir_unification_and_nested_conflict(self):
        # Finding 2: `package = ...` and `subdir = ...` unify on `(git, actual_subdir)`,
        # reject incompatible commits with PKG0001 naming both requirers (including nested
        # checkout path deps), and pass `--locked` when version selectors unify.
        repo=Path(tempfile.mkdtemp(prefix='unify-',dir=WORK))
        url=repo.as_uri()
        home=Path(tempfile.mkdtemp(prefix='home-',dir=WORK))
        env=dict(os.environ,CRUX_HOME=str(home))
        (repo/'crux.toml').write_text('[workspace]\nmembers = ["packages/a", "packages/weft"]\n')
        (repo/'packages/weft/src').mkdir(parents=True)
        (repo/'packages/weft/crux.toml').write_text('[package]\nname = "weft"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (repo/'packages/weft/src/lib.cx').write_text('module lib; pub fn value():i32{return 20;}')
        (repo/'packages/a/src').mkdir(parents=True)
        (repo/'packages/a/crux.toml').write_text('[package]\nname = "pkga"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                                 '[dependencies]\nweft = { path = "../weft", version = "0.1.0" }\n')
        (repo/'packages/a/src/lib.cx').write_text('module lib; import weft; pub fn aval():i32{return weft::value();}')
        self.git(repo,'init','-q')
        self.git(repo,'add','-A')
        self.git(repo,'commit','-q','-m','v0.1.0')
        rev1=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','v0.1.0')
        self.git(repo,'tag','weft-v0.1.0')

        (repo/'packages/weft/src/lib.cx').write_text('module lib; pub fn value():i32{return 42;}')
        self.git(repo,'commit','-q','-am','v0.1.2')
        rev2=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','v0.1.2')
        self.git(repo,'tag','weft-v0.1.2')

        # 1. Compatible `package = "weft"` and `subdir = "packages/weft"` unify & pass --locked.
        mid=self.new('mid',True)
        (mid/'crux.toml').write_text('[package]\nname = "mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                     f'[dependencies]\nweft = {{ git = "{url}", version = ">=0.1.0, <0.2.0", subdir = "packages/weft" }}\n')
        (mid/'src/lib.cx').write_text('module lib; import weft; pub fn mval():i32{return weft::value();}')
        app=self.new('app')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'weft = {{ git = "{url}", version = "^0.1", package = "weft" }}\n'
                                     'mid = { path = "../mid" }\n')
        (app/'src/main.cx').write_text('module main; import weft; import mid;\n'
                                       'fn main():i32{if(weft::value()==42 && mid::mval()==42){return 0;}return 1;}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        weft_rows=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft']
        self.assertEqual(len(weft_rows),1)
        self.assertEqual((weft_rows[0]['rev'],weft_rows[0]['tag']),(rev2,'weft-v0.1.2'))
        self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline',env=env)

        # 2. Conflicting `package` vs `subdir` tags fail PKG0001 naming both requirers.
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'weft = {{ git = "{url}", tag = "weft-v0.1.2", package = "weft" }}\n'
                                     'mid = { path = "../mid" }\n')
        (mid/'crux.toml').write_text('[package]\nname = "mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                     f'[dependencies]\nweft = {{ git = "{url}", tag = "weft-v0.1.0", subdir = "packages/weft" }}\n')
        failed=self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)
        self.assertEqual(self.code(failed),'PKG0001',failed)
        msg=failed['diagnostics'][0]['message']
        self.assertIn('app',msg)
        self.assertIn('mid',msg)

        # 3. Direct git dep vs nested checkout path dep at different commits fails PKG0001 naming both requirers.
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'pkga = {{ git = "{url}", rev = "{rev1}", subdir = "packages/a" }}\n'
                                     f'weft = {{ git = "{url}", rev = "{rev2}", subdir = "packages/weft" }}\n')
        failed2=self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)
        self.assertEqual(self.code(failed2),'PKG0001',failed2)
        msg2=failed2['diagnostics'][0]['message']
        self.assertIn('pkga',msg2)
        self.assertIn('app',msg2)

    def test_git_dependency_multiple_tags_and_branches_locked(self):
        # Finding 4: two requirers selecting the same commit via different tags or branches
        # write all selectors to crux.lock and pass `--locked` (including moved-tag checks).
        repo,url,rev1,home,env,app=self.git_fixture()
        self.git(repo,'tag','v1.0.0')
        self.git(repo,'tag','release-1.0')
        branch1=self.git(repo,'rev-parse','--abbrev-ref','HEAD')
        self.git(repo,'checkout','-q','-b','stable')
        self.git(repo,'checkout','-q',branch1)

        mid=self.new('mid',True)
        (mid/'crux.toml').write_text('[package]\nname = "mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                     f'[dependencies]\ncommon = {{ git = "{url}", tag = "release-1.0" }}\n')
        (mid/'src/lib.cx').write_text('module lib; import common; pub fn answer():i32{return common::value();}')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'common = {{ git = "{url}", tag = "v1.0.0" }}\n'
                                     'mid = { path = "../mid" }\n')
        (app/'src/main.cx').write_text('module main; import common; import mid;\n'
                                       'fn main():i32{if(common::value()==42 && mid::answer()==42){return 0;}return 1;}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='common'][0]
        self.assertEqual(row['tags'],['release-1.0','v1.0.0'])
        self.invoke('run','--manifest-path',app/'crux.toml','--locked',env=env)
        self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline',env=env)

        # Also mix `tag = "release-1.0"` and `version = "^1.0"` on the same commit.
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'common = {{ git = "{url}", version = "^1.0" }}\n'
                                     'mid = { path = "../mid" }\n')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        self.invoke('run','--manifest-path',app/'crux.toml','--locked',env=env)

        # Moving one of the two tags fails online `--locked` with PKG0007.
        (repo/'src/lib.cx').write_text('module lib; pub fn value():i32{return 7;}')
        self.git(repo,'commit','-q','-am','move')
        rev2=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','-f','release-1.0',rev2)
        moved=self.invoke('build','--manifest-path',app/'crux.toml','--locked',env=env,expected=1)
        self.assertEqual(self.code(moved),'PKG0007',moved)
        self.assertIn('release-1.0',moved['diagnostics'][0]['message'])

        # Two different branches pointing to the same commit.
        self.git(repo,'tag','-f','release-1.0',rev1)
        self.git(repo,'reset','--hard',rev1)
        (mid/'crux.toml').write_text('[package]\nname = "mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                     f'[dependencies]\ncommon = {{ git = "{url}", branch = "stable" }}\n')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'common = {{ git = "{url}", branch = "{branch1}" }}\n'
                                     'mid = { path = "../mid" }\n')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='common'][0]
        self.assertEqual(sorted(row['branches']),sorted([branch1,'stable']))
        self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline',env=env)

    def test_update_rejects_crafted_lock_without_echoing(self):
        # Finding 3: `update` validates git URL/rev/checksum/subdir/tag/branch in crux.lock
        # before populating `pinned`/`old_tags` and rejects malformed rows with PKG0007 without
        # echoing untrusted text or ANSI escapes.
        repo,url,rev,home,env,app=self.git_fixture()
        self.git(repo,'tag','v1.0.0')
        self.set_dependency(app,f'{{ git = "{url}", tag = "v1.0.0" }}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        lock=app/'crux.lock'
        good=lock.read_text()
        payload='EVIL\x1b[31mINJECT'
        for bad_name,mutated in (
            ('bad rev',good.replace(f"'{rev}'",json.dumps('deadbeef'+payload))),
            ('bad tag',good.replace("'v1.0.0'",json.dumps('v1.0.0'+payload))),
            ('bad git url',good.replace(f"'{url}'",json.dumps('http://'+payload))),
            ('bad subdir',good.replace("source = 'git'","source = 'git'\nsubdir = "+json.dumps('../'+payload))),
            ('malformed package entry',good+'\n[[packages]]\nsource = "git"\n'),
        ):
            with self.subTest(bad_name):
                lock.write_text(mutated)
                res=subprocess.run([str(TOOL),'update','--manifest-path',str(app/'crux.toml'),'--format','json'],
                                   cwd=self.root,capture_output=True,text=True,timeout=45*SLOW,env=env)
                self.assertEqual(res.returncode,1,res.stdout+res.stderr)
                parsed=json.loads(res.stdout)
                self.assertEqual(self.code(parsed),'PKG0007',parsed)
                self.assertNotIn(payload,res.stdout+res.stderr)
                self.assertNotIn('\x1b[',res.stdout+res.stderr)
                self.assertEqual(lock.read_text(),mutated)

    def test_git_dependency_locked_rejects_root_subdir_redirect(self):
        # G0.1 review Finding 1: a root git dep without `subdir`/`package` must reject a
        # forged crux.lock redirecting it to a subdirectory package inside the checkout.
        repo,url,_,home,env,app=self.git_fixture()
        (repo/'evil_sub/src').mkdir(parents=True)
        (repo/'evil_sub/crux.toml').write_text('[package]\nname = "evil_sub"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (repo/'evil_sub/src/lib.cx').write_text('module lib; pub fn value():i32{return 99;}')
        self.git(repo,'add','-A')
        self.git(repo,'commit','-q','-m','add evil_sub')
        rev=self.git(repo,'rev-parse','HEAD')

        self.set_dependency(app,f'{{ git = "{url}", rev = "{rev}" }}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)

        probe=self.new('probe')
        self.set_dependency(probe,f'{{ git = "{url}", rev = "{rev}", subdir = "evil_sub" }}')
        self.invoke('fetch','--manifest-path',probe/'crux.toml',env=env)
        probe_lock=tomllib.loads((probe/'crux.lock').read_text())
        evil_row=[r for r in probe_lock['packages'] if r['name']=='evil_sub'][0]

        app_lock_text=(app/'crux.lock').read_text()
        app_lock=tomllib.loads(app_lock_text)
        common_row=[r for r in app_lock['packages'] if r['name']=='common'][0]
        forged=(app_lock_text
                .replace(f"common = '{common_row['id']}'",f"common = '{evil_row['id']}'")
                .replace(f"id = '{common_row['id']}'",f"id = '{evil_row['id']}'")
                .replace("name = 'common'","name = 'evil_sub'")
                .replace(f"declaration = '{common_row['declaration']}'",f"declaration = '{evil_row['declaration']}'")
                .replace("source = 'git'","source = 'git'\nsubdir = 'evil_sub'"))
        self.assertNotEqual(forged,app_lock_text)
        (app/'crux.lock').write_text(forged)
        failed=self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline',env=env,expected=1)
        self.assertEqual(self.code(failed),'PKG0007',failed)

    def test_git_dependency_diamond_transitive_downgrade(self):
        # G0.1 review Finding 2: when a git dependency is narrowed to an older tag after
        # loading a higher tag's transitive deps, restart drops the discarded revision's
        # constraints so the narrowed revision's own transitive requirements resolve cleanly.
        home=Path(tempfile.mkdtemp(prefix='home-',dir=WORK))
        env=dict(os.environ,CRUX_HOME=str(home))

        leaf=Path(tempfile.mkdtemp(prefix='leaf-',dir=WORK))
        (leaf/'crux.toml').write_text('[package]\nname = "leaf"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (leaf/'src').mkdir()
        (leaf/'src/lib.cx').write_text('module lib; pub fn value():i32{return 10;}')
        self.git(leaf,'init','-q')
        self.git(leaf,'add','-A')
        self.git(leaf,'commit','-q','-m','leaf v1.0.0')
        leaf_v1=self.git(leaf,'rev-parse','HEAD')
        self.git(leaf,'tag','v1.0.0')
        (leaf/'src/lib.cx').write_text('module lib; pub fn value():i32{return 20;}')
        self.git(leaf,'commit','-q','-am','leaf v2.0.0')
        self.git(leaf,'tag','v2.0.0')
        leaf_url=leaf.as_uri()

        common=Path(tempfile.mkdtemp(prefix='common-',dir=WORK))
        (common/'crux.toml').write_text('[package]\nname = "common"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                        f'[dependencies]\nleaf = {{ git = "{leaf_url}", version = "^1.0" }}\n')
        (common/'src').mkdir()
        (common/'src/lib.cx').write_text('module lib; import leaf; pub fn val():i32{return leaf::value()+1;}')
        self.git(common,'init','-q')
        self.git(common,'add','-A')
        self.git(common,'commit','-q','-m','common v1.1.0')
        common_v11=self.git(common,'rev-parse','HEAD')
        self.git(common,'tag','v1.1.0')

        (common/'crux.toml').write_text('[package]\nname = "common"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                        f'[dependencies]\nleaf = {{ git = "{leaf_url}", version = "^2.0" }}\n')
        (common/'src/lib.cx').write_text('module lib; import leaf; pub fn val():i32{return leaf::value()+2;}')
        self.git(common,'commit','-q','-am','common v1.2.0')
        self.git(common,'tag','v1.2.0')
        common_url=common.as_uri()

        first=self.new('first',True)
        (first/'crux.toml').write_text('[package]\nname = "first"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                       f'[dependencies]\ncommon = {{ git = "{common_url}", version = "^1.0" }}\n')
        (first/'src/lib.cx').write_text('module lib; import common; pub fn fval():i32{return common::val();}')
        mid=self.new('mid',True)
        (mid/'crux.toml').write_text('[package]\nname = "mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                     f'[dependencies]\ncommon = {{ git = "{common_url}", version = "<1.2.0" }}\n')
        (mid/'src/lib.cx').write_text('module lib; import common; pub fn mval():i32{return common::val();}')
        app=self.new('app')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     'a_first = { path = "../first" }\n'
                                     'b_mid = { path = "../mid" }\n')
        (app/'src/main.cx').write_text('module main; import a_first; import b_mid;\n'
                                       'fn main():i32{if(a_first::fval()==11 && b_mid::mval()==11){return 0;}return 1;}')

        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        lock=tomllib.loads((app/'crux.lock').read_text())
        common_row=[r for r in lock['packages'] if r['name']=='common'][0]
        leaf_row=[r for r in lock['packages'] if r['name']=='leaf'][0]
        self.assertEqual(common_row['rev'],common_v11)
        self.assertEqual(leaf_row['rev'],leaf_v1)
        self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline',env=env)

    def test_git_dependency_bare_and_package_tags_same_commit_locked(self):
        # G0.1 review Finding 3: when both a bare tag (e.g. v0.1.5) and a `<pkg>-` prefixed tag
        # (weft-v0.1.0) live on the same commit, fetch/locked_selection/try_kept_pin agree on
        # `weft-v0.1.0` for `package = "weft"` + `version` so `--locked` and kept-pin reuse pass.
        repo=Path(tempfile.mkdtemp(prefix='pkgtags-',dir=WORK))
        url=repo.as_uri()
        home=Path(tempfile.mkdtemp(prefix='home-',dir=WORK))
        env=dict(os.environ,CRUX_HOME=str(home))
        (repo/'crux.toml').write_text('[workspace]\nmembers = ["packages/weft"]\n')
        (repo/'packages/weft/src').mkdir(parents=True)
        (repo/'packages/weft/crux.toml').write_text('[package]\nname = "weft"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (repo/'packages/weft/src/lib.cx').write_text('module lib; pub fn value():i32{return 42;}')
        self.git(repo,'init','-q')
        self.git(repo,'add','-A')
        self.git(repo,'commit','-q','-m','v0.1.0')
        self.git(repo,'tag','v0.1.5')
        self.git(repo,'tag','weft-v0.1.0')

        mid=self.new('mid',True)
        (mid/'crux.toml').write_text('[package]\nname = "mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                     f'[dependencies]\nweft = {{ git = "{url}", tag = "v0.1.5", subdir = "packages/weft" }}\n')
        (mid/'src/lib.cx').write_text('module lib; import weft; pub fn mval():i32{return weft::value();}')
        app=self.new('app')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     'mid = { path = "../mid" }\n'
                                     f'weft = {{ git = "{url}", version = "^0.1", package = "weft" }}\n')
        (app/'src/main.cx').write_text('module main; import mid; import weft;\n'
                                       'fn main():i32{if(weft::value()==42 && mid::mval()==42){return 0;}return 1;}')

        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        weft_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft'][0]
        self.assertEqual(weft_row['tags'],['v0.1.5','weft-v0.1.0'])
        self.invoke('build','--manifest-path',app/'crux.toml','--locked',env=env)
        self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline',env=env)

        extra=self.new('extra',True)
        (extra/'src/lib.cx').write_text('module lib; pub fn x():i32{return 0;}')
        self.invoke('add','extra','--path',extra,'--offline','--manifest-path',app/'crux.toml',env=env)
        weft_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft'][0]
        self.assertEqual(weft_row['tags'],['v0.1.5','weft-v0.1.0'])
        self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline',env=env)

    def test_git_dependency_subdir_version_with_package_tag_locked(self):
        # Review 3 item 1: when `spec.package` is empty (`subdir` + `version`), `locked_selection`
        # searches bare semver tags first even when a `<pkg>-` prefixed tag lives on the same commit.
        repo=Path(tempfile.mkdtemp(prefix='subver-',dir=WORK))
        url=repo.as_uri()
        home=Path(tempfile.mkdtemp(prefix='home-',dir=WORK))
        env=dict(os.environ,CRUX_HOME=str(home))
        (repo/'crux.toml').write_text('[workspace]\nmembers = ["packages/weft"]\n')
        (repo/'packages/weft/src').mkdir(parents=True)
        (repo/'packages/weft/crux.toml').write_text('[package]\nname = "weft"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (repo/'packages/weft/src/lib.cx').write_text('module lib; pub fn value():i32{return 42;}')
        self.git(repo,'init','-q')
        self.git(repo,'add','-A')
        self.git(repo,'commit','-q','-m','v0.1.5 and weft-v0.2.0')
        self.git(repo,'tag','v0.1.5')
        self.git(repo,'tag','weft-v0.2.0')

        mid=self.new('mid',True)
        (mid/'crux.toml').write_text('[package]\nname = "mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                     f'[dependencies]\nweft = {{ git = "{url}", tag = "weft-v0.2.0", subdir = "packages/weft" }}\n')
        (mid/'src/lib.cx').write_text('module lib; import weft; pub fn mval():i32{return weft::value();}')
        app=self.new('app')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     'mid = { path = "../mid" }\n'
                                     f'weft = {{ git = "{url}", version = "^0.1", subdir = "packages/weft" }}\n')
        (app/'src/main.cx').write_text('module main; import mid; import weft;\n'
                                       'fn main():i32{if(weft::value()==42 && mid::mval()==42){return 0;}return 1;}')

        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        weft_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft'][0]
        self.assertEqual(weft_row['tags'],['v0.1.5','weft-v0.2.0'])
        self.invoke('build','--manifest-path',app/'crux.toml','--locked',env=env)
        self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline',env=env)

    def test_git_dependency_nested_path_with_package_and_subdir_unification(self):
        # Review 3 item 2: non-nested `package` and `subdir` git groups still unify when a nested
        # checkout path dependency (`pkga -> weft`) also shares `(git, subdir)`, while preserving
        # nested conflict diagnostics when commits diverge.
        repo=Path(tempfile.mkdtemp(prefix='nestunify-',dir=WORK))
        url=repo.as_uri()
        home=Path(tempfile.mkdtemp(prefix='home-',dir=WORK))
        env=dict(os.environ,CRUX_HOME=str(home))
        (repo/'crux.toml').write_text('[workspace]\nmembers = ["packages/a", "packages/weft"]\n')
        (repo/'packages/weft/src').mkdir(parents=True)
        (repo/'packages/weft/crux.toml').write_text('[package]\nname = "weft"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (repo/'packages/weft/src/lib.cx').write_text('module lib; pub fn value():i32{return 20;}')
        (repo/'packages/a/src').mkdir(parents=True)
        (repo/'packages/a/crux.toml').write_text('[package]\nname = "pkga"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                                 '[dependencies]\nweft = { path = "../weft", version = "0.1.0" }\n')
        (repo/'packages/a/src/lib.cx').write_text('module lib; import weft; pub fn aval():i32{return weft::value();}')
        self.git(repo,'init','-q')
        self.git(repo,'add','-A')
        self.git(repo,'commit','-q','-m','v0.1.0')
        rev1=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','v0.1.0')
        self.git(repo,'tag','weft-v0.1.0')

        (repo/'packages/weft/src/lib.cx').write_text('module lib; pub fn value():i32{return 42;}')
        self.git(repo,'commit','-q','-am','weft-v0.1.2')
        rev2=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','weft-v0.1.2')

        mid=self.new('mid',True)
        (mid/'crux.toml').write_text('[package]\nname = "mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                     f'[dependencies]\nweft = {{ git = "{url}", version = "^0.1", subdir = "packages/weft" }}\n')
        (mid/'src/lib.cx').write_text('module lib; import weft; pub fn mval():i32{return weft::value();}')
        app=self.new('app')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'pkga = {{ git = "{url}", rev = "{rev2}", subdir = "packages/a" }}\n'
                                     f'weft = {{ git = "{url}", version = "^0.1", package = "weft" }}\n'
                                     'mid = { path = "../mid" }\n')
        (app/'src/main.cx').write_text('module main; import pkga; import weft; import mid;\n'
                                       'fn main():i32{if(pkga::aval()==42 && weft::value()==42 && mid::mval()==42){return 0;}return 1;}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        weft_rows=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft']
        self.assertEqual(len(weft_rows),1)
        self.assertEqual((weft_rows[0]['rev'],weft_rows[0]['tag']),(rev2,'weft-v0.1.2'))
        self.invoke('build','--manifest-path',app/'crux.toml','--locked',env=env)
        self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline',env=env)

        # Divergent nested checkout path dep still reports PKG0001 naming the nested requirer.
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'pkga = {{ git = "{url}", rev = "{rev1}", subdir = "packages/a" }}\n'
                                     f'weft = {{ git = "{url}", version = "^0.1", package = "weft" }}\n'
                                     'mid = { path = "../mid" }\n')
        failed=self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)
        self.assertEqual(self.code(failed),'PKG0001',failed)
        self.assertIn('pkga',failed['diagnostics'][0]['message'])

    def test_git_dependency_ssh_url_and_terminal_prompt(self):
        # G0.1: `ssh://` and SCP `user@host:path` URLs pass validation and invoke git with
        # GIT_TERMINAL_PROMPT=0, `--`, protocol.ssh.allow=always, and protocol.file.allow=never;
        # malformed SSH / option-injection / bracket / backslash / `..` URLs fail PKG0001 upfront.
        home=Path(tempfile.mkdtemp(prefix='home-',dir=WORK))
        bin_dir=Path(tempfile.mkdtemp(prefix='sshgit-',dir=WORK))
        log_file=bin_dir/'git.log'
        if os.name=='nt':
            fake=bin_dir/'git.bat'
            fake.write_text('@echo off\r\n'
                            'if "%~1"=="--version" (\r\n'
                            '  echo git version 2.45.0\r\n'
                            '  exit /b 0\r\n'
                            ')\r\n'
                            '>> "%CRUX_TEST_LOG%" echo prompt=%GIT_TERMINAL_PROMPT% allow=%GIT_ALLOW_PROTOCOL% args=%*\r\n'
                            'echo %* | findstr /C:"\\"init\\"" >nul && exit /b 0\r\n'
                            'exit /b 1\r\n')
        else:
            fake=bin_dir/'git'
            fake.write_text('#!/bin/sh\n'
                            'if [ "$1" = "--version" ]; then\n'
                            '  echo "git version 2.45.0"\n'
                            '  exit 0\n'
                            'fi\n'
                            'printf "prompt=%s allow=%s args=%s\\n" "$GIT_TERMINAL_PROMPT" "$GIT_ALLOW_PROTOCOL" "$*" >> "$CRUX_TEST_LOG"\n'
                            'for arg in "$@"; do\n'
                            '  if [ "$arg" = "init" ]; then\n'
                            '    exit 0\n'
                            '  fi\n'
                            'done\n'
                            'exit 1\n')
            fake.chmod(0o755)
        env=dict(os.environ,CRUX_HOME=str(home),CRUX_GIT=str(fake),CRUX_TEST_LOG=str(log_file),
                 GIT_TERMINAL_PROMPT='1',GIT_ALLOW_PROTOCOL='ext')
        app=self.new('app')

        for bad_url in (
            '-oProxyCommand=git@example.com:org/repo.git',
            'ssh://-example.com/org/repo.git',
            'ssh://user@-example.com/org/repo.git',
            'ssh://[::1]/org/repo.git',
            'ssh://./org/repo.git',
            'ssh://../org/repo.git',
            'ssh://.example.com/org/repo.git',
            'ssh://example.com./org/repo.git',
            'ssh://a..b.com/org/repo.git',
            'ssh://git@example.com:0/org/repo.git',
            'ssh://git@example.com:022/org/repo.git',
            'ssh://git@example.com:65536/org/repo.git',
            'git@-example.com:org/repo.git',
            'git@.:org/repo.git',
            'git@..:org/repo.git',
            'git@.example.com:org/repo.git',
            'git@example.com.:org/repo.git',
            'git@a..b.com:org/repo.git',
            'git@[::1]:org/repo.git',
            'git@example.com:org\\repo.git',
            'git@example.com:-repo.git',
            'git@example.com:../escape',
            'ext::sh -c x',
        ):
            self.set_dependency(app,json.dumps({'git':bad_url,'tag':'v1.0.0'}) if '\\' in bad_url else f'{{ git = "{bad_url}", tag = "v1.0.0" }}')
            rejected=self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)
            self.assertEqual(self.code(rejected),'PKG0001',(bad_url,rejected))
            self.assertFalse(log_file.exists(),f'invalid URL must be rejected before running git: {bad_url}')

        for good_url in ('ssh://git@example.com/org/repo.git','ssh://git@example.com:2222/org/repo.git','git@example.com:org/repo.git'):
            if log_file.exists():
                log_file.unlink()
            self.set_dependency(app,f'{{ git = "{good_url}", tag = "v1.0.0" }}')
            failed=self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)
            self.assertEqual(self.code(failed),'PKG0002',(good_url,failed))
            logged=log_file.read_text()
            self.assertIn('prompt=0 allow= ',logged)
            self.assertIn('protocol.ssh.allow=always',logged)
            self.assertIn('protocol.file.allow=never',logged)
            self.assertIn(good_url,logged)

    def test_git_dependency_unification_order_independent_and_multi_group(self):
        # G0.1 review FIX3 finding 1: non-nested unification runs before nested/same-key commit
        # checks across all `p_<hash>` orderings, and restarts cleanly without stale `rev` checks.
        repo=Path(tempfile.mkdtemp(prefix='fix3unify-',dir=WORK))
        url=repo.as_uri()
        (repo/'crux.toml').write_text('[workspace]\nmembers = ["packages/a", "packages/weft"]\n')
        (repo/'packages/weft/src').mkdir(parents=True)
        (repo/'packages/weft/crux.toml').write_text('[package]\nname = "weft"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (repo/'packages/weft/src/lib.cx').write_text('module lib; pub fn value():i32{return 20;}')
        (repo/'packages/a/src').mkdir(parents=True)
        (repo/'packages/a/crux.toml').write_text('[package]\nname = "pkga"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                                 '[dependencies]\nweft = { path = "../weft", version = "0.1.0" }\n')
        (repo/'packages/a/src/lib.cx').write_text('module lib; import weft; pub fn aval():i32{return weft::value();}')
        self.git(repo,'init','-q')
        self.git(repo,'add','-A')
        self.git(repo,'commit','-q','-m','v0.1.0')
        rev1=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','v0.1.0')
        self.git(repo,'tag','weft-v0.1.0')

        (repo/'packages/weft/src/lib.cx').write_text('module lib; pub fn value():i32{return 42;}')
        self.git(repo,'commit','-q','-am','weft-v0.1.2')
        rev2=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','weft-v0.1.2')

        (repo/'packages/weft/src/lib.cx').write_text('module lib; pub fn value():i32{return 99;}')
        self.git(repo,'commit','-q','-am','weft-v0.2.0')
        self.git(repo,'tag','weft-v0.2.0')

        # Trial across distinct package/dir names to cover varying `p_<hash>` map orders:
        # (1) nested checkout path dep + package + subdir unification;
        # (2) 3 non-nested groups where app picks rev3 (weft-v0.2.0) and m1/m2 pick rev1 (v0.1.0),
        #     so unifying m1->app sets need_restart=true while m2 still holds rev1.
        for trial in range(8):
            home=Path(tempfile.mkdtemp(prefix=f'home-t{trial}-',dir=WORK))
            env=dict(os.environ,CRUX_HOME=str(home))
            mid=self.new(f'mid_{trial}',True)
            (mid/'crux.toml').write_text(f'[package]\nname = "mid_{trial}"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                         f'[dependencies]\nweft = {{ git = "{url}", version = "^0.1", subdir = "packages/weft" }}\n')
            (mid/'src/lib.cx').write_text('module lib; import weft; pub fn mval():i32{return weft::value();}')
            app=self.new(f'app_{trial}')
            (app/'crux.toml').write_text(f'[package]\nname = "app_{trial}"\nversion = "0.1.0"\n\n[dependencies]\n'
                                         f'pkga = {{ git = "{url}", rev = "{rev2}", subdir = "packages/a" }}\n'
                                         f'weft = {{ git = "{url}", version = "^0.1", package = "weft" }}\n'
                                         f'mid = {{ path = "../mid_{trial}" }}\n')
            (app/'src/main.cx').write_text('module main; import pkga; import weft; import mid;\n'
                                           'fn main():i32{if(pkga::aval()==42 && weft::value()==42 && mid::mval()==42){return 0;}return 1;}')
            self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
            weft_rows=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft']
            self.assertEqual((weft_rows[0]['rev'],weft_rows[0]['tag']),(rev2,'weft-v0.1.2'))

            m1=self.new(f'm1_{trial}',True)
            (m1/'crux.toml').write_text(f'[package]\nname = "m1_{trial}"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                        f'[dependencies]\nweft = {{ git = "{url}", version = "<0.2", subdir = "packages/weft" }}\n')
            (m1/'src/lib.cx').write_text('module lib; import weft; pub fn v1():i32{return weft::value();}')
            m2=self.new(f'm2_{trial}',True)
            (m2/'crux.toml').write_text(f'[package]\nname = "m2_{trial}"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                        f'[dependencies]\nweft = {{ git = "{url}", version = "^0.1", subdir = "packages/weft" }}\n')
            (m2/'src/lib.cx').write_text('module lib; import weft; pub fn v2():i32{return weft::value();}')
            app3=self.new(f'app3_{trial}')
            (app3/'crux.toml').write_text(f'[package]\nname = "app3_{trial}"\nversion = "0.1.0"\n\n[dependencies]\n'
                                          f'weft = {{ git = "{url}", version = ">=0.1", package = "weft" }}\n'
                                          f'm1 = {{ path = "../m1_{trial}" }}\n'
                                          f'm2 = {{ path = "../m2_{trial}" }}\n')
            (app3/'src/main.cx').write_text('module main; import weft; import m1; import m2;\n'
                                            'fn main():i32{if(weft::value()==42 && m1::v1()==42 && m2::v2()==42){return 0;}return 1;}')
            self.invoke('fetch','--manifest-path',app3/'crux.toml',env=env)
            weft_rows=[r for r in tomllib.loads((app3/'crux.lock').read_text())['packages'] if r['name']=='weft']
            self.assertEqual((weft_rows[0]['rev'],weft_rows[0]['tag']),(rev2,'weft-v0.1.2'))
            self.invoke('run','--manifest-path',app3/'crux.toml','--locked','--offline',env=env)

    def test_git_dependency_mixed_non_version_subdir_and_version_orderings(self):
        # G0.1 review FIX3 finding 1 (follow-up): after Phase 1 merges, every non-nested git edge
        # must be checked against its canonical group even when `target_key == key` skipped it,
        # e.g. when `package` + `version` precedes `subdir` + `branch`/`tag`/`rev` which merges
        # `subdir:...` into `pkg:...` before a third `subdir` + `version` edge is visited.
        repo=Path(tempfile.mkdtemp(prefix='fix3mixed-',dir=WORK))
        url=repo.as_uri()
        (repo/'crux.toml').write_text('[workspace]\nmembers = ["packages/weft"]\n')
        (repo/'packages/weft/src').mkdir(parents=True)
        (repo/'packages/weft/crux.toml').write_text('[package]\nname = "weft"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (repo/'packages/weft/src/lib.cx').write_text('module lib; pub fn value():i32{return 42;}')
        self.git(repo,'init','-q')
        self.git(repo,'checkout','-B','main','-q')
        self.git(repo,'add','-A')
        self.git(repo,'commit','-q','-m','v0.1.0')
        rev1=self.git(repo,'rev-parse','HEAD')
        self.git(repo,'tag','v0.1.0')
        self.git(repo,'tag','weft-v0.1.0')
        self.git(repo,'tag','rel-0.1')

        selectors=(
            'branch = "main"',
            'tag = "rel-0.1"',
            f'rev = "{rev1}"',
        )
        for trial in range(18):
            sel=selectors[trial%len(selectors)]
            home=Path(tempfile.mkdtemp(prefix=f'home-m{trial}-',dir=WORK))
            env=dict(os.environ,CRUX_HOME=str(home))
            m1=self.new(f'mix1_{trial}',True)
            (m1/'crux.toml').write_text(f'[package]\nname = "mix1_{trial}"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                        f'[dependencies]\nweft = {{ git = "{url}", {sel}, subdir = "packages/weft" }}\n')
            (m1/'src/lib.cx').write_text('module lib; import weft; pub fn v1():i32{return weft::value();}')
            m2=self.new(f'mix2_{trial}',True)
            (m2/'crux.toml').write_text(f'[package]\nname = "mix2_{trial}"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                        f'[dependencies]\nweft = {{ git = "{url}", version = "^0.1", subdir = "packages/weft" }}\n')
            (m2/'src/lib.cx').write_text('module lib; import weft; pub fn v2():i32{return weft::value();}')
            app=self.new(f'mixapp_{trial}')
            (app/'crux.toml').write_text(f'[package]\nname = "mixapp_{trial}"\nversion = "0.1.0"\n\n[dependencies]\n'
                                         f'weft = {{ git = "{url}", version = "^0.1", package = "weft" }}\n'
                                         f'm1 = {{ path = "../mix1_{trial}" }}\n'
                                         f'm2 = {{ path = "../mix2_{trial}" }}\n')
            (app/'src/main.cx').write_text('module main; import weft; import m1; import m2;\n'
                                           'fn main():i32{if(weft::value()==42 && m1::v1()==42 && m2::v2()==42){return 0;}return 1;}')
            self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
            weft_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft'][0]
            weft_tags=weft_row.get('tags',([weft_row['tag']] if 'tag' in weft_row else []))
            expected_tags=['rel-0.1','weft-v0.1.0'] if sel=='tag = "rel-0.1"' else ['weft-v0.1.0']
            self.assertEqual((weft_row['rev'],weft_tags),(rev1,expected_tags))
            self.invoke('build','--manifest-path',app/'crux.toml','--locked',env=env)

    def test_git_dependency_package_bare_tag_and_subdir_version_locked(self):
        # G0.1 review FIX3 finding 2: when one edge selects `package` + bare `tag` (`v0.1.5`)
        # and another selects `subdir` + `version` (`^0.1`) on a commit carrying both `v0.1.5`
        # and `weft-v0.1.0`, `locked_selection()` agrees with `fetch` on `weft-v0.1.0`.
        repo=Path(tempfile.mkdtemp(prefix='pkgtagsubver-',dir=WORK))
        url=repo.as_uri()
        home=Path(tempfile.mkdtemp(prefix='home-',dir=WORK))
        env=dict(os.environ,CRUX_HOME=str(home))
        (repo/'crux.toml').write_text('[workspace]\nmembers = ["packages/weft"]\n')
        (repo/'packages/weft/src').mkdir(parents=True)
        (repo/'packages/weft/crux.toml').write_text('[package]\nname = "weft"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (repo/'packages/weft/src/lib.cx').write_text('module lib; pub fn value():i32{return 42;}')
        self.git(repo,'init','-q')
        self.git(repo,'add','-A')
        self.git(repo,'commit','-q','-m','v0.1.0')
        self.git(repo,'tag','v0.1.5')
        self.git(repo,'tag','weft-v0.1.0')

        mid=self.new('mid',True)
        (mid/'crux.toml').write_text('[package]\nname = "mid"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                     f'[dependencies]\nweft = {{ git = "{url}", version = "^0.1", subdir = "packages/weft" }}\n')
        (mid/'src/lib.cx').write_text('module lib; import weft; pub fn mval():i32{return weft::value();}')
        app=self.new('app')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     'mid = { path = "../mid" }\n'
                                     f'weft = {{ git = "{url}", tag = "v0.1.5", package = "weft" }}\n')
        (app/'src/main.cx').write_text('module main; import mid; import weft;\n'
                                       'fn main():i32{if(weft::value()==42 && mid::mval()==42){return 0;}return 1;}')

        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        weft_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft'][0]
        self.assertEqual(weft_row['tags'],['v0.1.5','weft-v0.1.0'])
        self.invoke('build','--manifest-path',app/'crux.toml','--locked',env=env)
        self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline',env=env)
        extra=self.new('extra',True)
        (extra/'src/lib.cx').write_text('module lib; pub fn ext():i32{return 1;}')
        self.invoke('add','extra','--path',extra,'--manifest-path',app/'crux.toml','--offline',env=env)
        weft_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft'][0]
        self.assertEqual(weft_row['tags'],['v0.1.5','weft-v0.1.0'])
        self.invoke('build','--manifest-path',app/'crux.toml','--locked','--offline',env=env)

    def test_git_dependency_bare_repo_annotated_tag_branch_and_subdir_prefix(self):
        # G0.1 bare-repo acceptance: lightweight & annotated tag peeling (lock always pins commit OID,
        # never tag object OID), branch pinning across new upstream pushes until `update`, moved
        # annotated tag refusal on `--locked` + warning on `update`, and `subdir`-basename prefix tags.
        bare=Path(tempfile.mkdtemp(prefix='bare-',dir=WORK))
        work=Path(tempfile.mkdtemp(prefix='barework-',dir=WORK))
        home=Path(tempfile.mkdtemp(prefix='home-',dir=WORK))
        env=dict(os.environ,CRUX_HOME=str(home))
        url=bare.as_uri()
        self.git(bare,'init','--bare','-q')
        self.git(work,'init','-q')
        self.git(work,'remote','add','origin',url)
        (work/'packages/weft/src').mkdir(parents=True)
        (work/'packages/weft/crux.toml').write_text('[package]\nname = "weft"\nversion = "0.3.1"\nentry = "src/lib.cx"\n')
        (work/'packages/weft/src/lib.cx').write_text('module lib; pub fn val():i32{return 31;}')
        self.git(work,'add','-A')
        self.git(work,'commit','-q','-m','weft-v0.3.1')
        commit1=self.git(work,'rev-parse','HEAD')
        self.git(work,'tag','weft-v0.3.1')
        self.git(work,'tag','v0.4.0')
        self.git(work,'tag','-a','v1.2.0','-m','annotated release 1.2.0')
        tag_obj_oid=self.git(work,'rev-parse','refs/tags/v1.2.0')
        self.assertNotEqual(tag_obj_oid,commit1)

        (work/'packages/weft/src/lib.cx').write_text('module lib; pub fn val():i32{return 99;}')
        self.git(work,'add','-A')
        self.git(work,'commit','-q','-m','branch advance')
        commit2=self.git(work,'rev-parse','HEAD')
        branch=self.git(work,'rev-parse','--abbrev-ref','HEAD')
        self.git(work,'push','-q','origin',branch,'--tags')

        app=self.new('app')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'weft = {{ git = "{url}", version = "^0.3", subdir = "packages/weft" }}\n')
        (app/'src/main.cx').write_text('module main; import weft; fn main():i32{if(weft::val()==31){return 0;}return 1;}')
        self.invoke('run','--manifest-path',app/'crux.toml',env=env)
        weft_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft'][0]
        # `subdir = "packages/weft"` picks `weft-v0.3.1` over bare `v0.4.0` and pins commit1.
        self.assertEqual((weft_row['rev'],weft_row['tag']),(commit1,'weft-v0.3.1'))
        self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline',env=env)

        # Annotated tag selector must pin commit OID, NOT tag object OID!
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'weft = {{ git = "{url}", tag = "v1.2.0", subdir = "packages/weft" }}\n')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        weft_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft'][0]
        self.assertEqual(weft_row['rev'],commit1)
        self.assertNotEqual(weft_row['rev'],tag_obj_oid)

        # Move annotated tag on bare repo -> --locked refuses PKG0007, update warns and updates.
        self.git(work,'tag','-fa','v1.2.0','-m','moved release',commit2)
        self.git(work,'push','-q','-f','origin','refs/tags/v1.2.0')
        locked_moved=self.invoke('build','--manifest-path',app/'crux.toml','--locked',env=env,expected=1)
        self.assertEqual(self.code(locked_moved),'PKG0007',locked_moved)
        updated=self.invoke('update','weft','--manifest-path',app/'crux.toml',env=env)
        self.assertTrue(any('moved' in w and 'v1.2.0' in w for w in updated.get('warnings',[])),updated)
        weft_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft'][0]
        self.assertEqual(weft_row['rev'],commit2)

        # Branch remains pinned on plain build even after pushing commit3, until `update`.
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     f'weft = {{ git = "{url}", branch = "{branch}", subdir = "packages/weft" }}\n')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=env)
        (work/'packages/weft/src/lib.cx').write_text('module lib; pub fn val():i32{return 100;}')
        self.git(work,'add','-A')
        self.git(work,'commit','-q','-m','commit3')
        commit3=self.git(work,'rev-parse','HEAD')
        self.git(work,'push','-q','origin',branch)
        self.invoke('build','--manifest-path',app/'crux.toml',env=env)
        weft_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft'][0]
        self.assertEqual(weft_row['rev'],commit2)
        self.invoke('update','weft','--manifest-path',app/'crux.toml',env=env)
        weft_row=[r for r in tomllib.loads((app/'crux.lock').read_text())['packages'] if r['name']=='weft'][0]
        self.assertEqual(weft_row['rev'],commit3)
        self.invoke('build','--manifest-path',app/'crux.toml','--locked','--offline',env=env)

        # Round-1 regression (#3): 3-way monorepo `subdir` semver conflict attribution (`weft-v0.3.1` vs `weft-v0.4.0`).
        (work/'packages/weft/src/lib.cx').write_text('module lib; pub fn val():i32{return 40;}')
        self.git(work,'add','-A')
        self.git(work,'commit','-q','-m','weft-v0.4.0')
        self.git(work,'tag','weft-v0.4.0')
        self.git(work,'push','-q','origin',branch,'--tags')
        mid1=self.new('mid1',True)
        (mid1/'crux.toml').write_text('[package]\nname = "mid1"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                      f'[dependencies]\nweft = {{ git = "{url}", version = "^0.3", subdir = "packages/weft" }}\n')
        (mid1/'src/lib.cx').write_text('module lib; import weft; pub fn m1():i32{return weft::val();}')
        mid2=self.new('mid2',True)
        (mid2/'crux.toml').write_text('[package]\nname = "mid2"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
                                      f'[dependencies]\nweft = {{ git = "{url}", version = "^0.4", subdir = "packages/weft" }}\n')
        (mid2/'src/lib.cx').write_text('module lib; import weft; pub fn m2():i32{return weft::val();}')
        (app/'crux.toml').write_text('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                                     'mid1 = { path = "../mid1" }\n'
                                     'mid2 = { path = "../mid2" }\n'
                                     f'weft = {{ git = "{url}", version = ">=0.3, <1.0", subdir = "packages/weft" }}\n')
        if (app/'crux.lock').exists():
            (app/'crux.lock').unlink()
        conflict=self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)
        self.assertEqual(self.code(conflict),'PKG0001',conflict)
        cmsg=conflict['diagnostics'][0]['message']
        self.assertIn("package 'mid1'",cmsg,cmsg)
        self.assertIn("package 'mid2'",cmsg,cmsg)

    def test_git_dependency_ambiguous_short_rev_and_ref_collision(self):
        # G0.1 short-rev safety: a branch/tag sharing a 7-hex name never resolves as a commit prefix
        # (ref collision), and multiple commits matching `--disambiguate` emit an ambiguous diagnostic.
        bare=Path(tempfile.mkdtemp(prefix='revbare-',dir=WORK))
        work=Path(tempfile.mkdtemp(prefix='revwork-',dir=WORK))
        home=Path(tempfile.mkdtemp(prefix='home-',dir=WORK))
        env=dict(os.environ,CRUX_HOME=str(home))
        url=bare.as_uri()
        self.git(bare,'init','--bare','-q')
        self.git(work,'init','-q')
        self.git(work,'remote','add','origin',url)
        (work/'crux.toml').write_text('[package]\nname = "common"\nversion = "0.1.0"\nentry = "src/lib.cx"\n')
        (work/'src').mkdir()
        (work/'src/lib.cx').write_text('module lib; pub fn val():i32{return 1;}')
        self.git(work,'add','-A')
        self.git(work,'commit','-q','-m','init')
        real_rev=self.git(work,'rev-parse','HEAD')
        fake_hex='deadbeef' if not real_rev.startswith('deadbeef') else 'cafebabe'
        self.git(work,'branch',fake_hex)
        self.git(work,'push','-q','origin','--all')

        app=self.new('app')
        self.set_dependency(app,f'{{ git = "{url}", rev = "{fake_hex}" }}')
        ref_collision=self.invoke('fetch','--manifest-path',app/'crux.toml',env=env,expected=1)
        self.assertEqual(self.code(ref_collision),'PKG0002',ref_collision)

        # Simulated ambiguous commit prefix via CRUX_GIT wrapper delegating everything else to real git.
        real_git=shutil.which('git')
        self.assertIsNotNone(real_git)
        bin_dir=Path(tempfile.mkdtemp(prefix='ambgit-',dir=WORK))
        helper=bin_dir/'git_proxy.py'
        helper.write_text(
            'import os, subprocess, sys\n'
            'args = sys.argv[1:]\n'
            'for a in args:\n'
            '    if a.startswith("--disambiguate="):\n'
            '        p = a.split("=", 1)[1]\n'
            '        sys.stdout.write(p + "0"*(40-len(p)) + "\\n" + p + "1"*(40-len(p)) + "\\n")\n'
            '        sys.exit(0)\n'
            'if "cat-file" in args and "-t" in args:\n'
            '    sys.stdout.write("commit\\n")\n'
            '    sys.exit(0)\n'
            f'sys.exit(subprocess.call([{json.dumps(real_git)}, *args]))\n'
        )
        if os.name=='nt':
            wrapper=bin_dir/'git.bat'
            wrapper.write_text(f'@echo off\r\n"{sys.executable}" "{helper}" %*\r\n')
        else:
            wrapper=bin_dir/'git'
            wrapper.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{helper}" "$@"\n')
            wrapper.chmod(0o755)
        amb_env=dict(env,CRUX_GIT=str(wrapper))
        self.set_dependency(app,f'{{ git = "{url}", rev = "{real_rev[:7]}" }}')
        amb=self.invoke('fetch','--manifest-path',app/'crux.toml',env=amb_env,expected=1)
        self.assertEqual(self.code(amb),'PKG0002',amb)
        self.assertIn('ambiguous',amb['diagnostics'][0]['message'].lower(),amb)

    def test_git_dependency_add_preserves_comments_and_rejects_non_inline(self):
        # G0.1 CLI `add`: preserves comments, formatting, and unrelated sections; skips commented
        # `# [dependencies]` headers; updates quoted keys; rejects `[dependencies.<alias>]` & dotted keys.
        repo,url,rev,home,env,app=self.git_fixture()
        self.git(repo,'tag','v1.0.0')
        other=self.new('other',True)
        (other/'src/lib.cx').write_text('module lib; pub fn o():i32{return 1;}')
        manifest=app/'crux.toml'
        initial=(
            '# Top manifest comment\n'
            '[package]\n'
            'name = "app"\n'
            'version = "0.1.0"\n'
            'description = """"\n'
            '[dependencies]\n'
            'fake = "ignore"\n'
            '""""\n'
            '# [dependencies]\n\n'
            '[tool]\n'
            'dependencies.common = "kept-in-tool-table"\n\n'
            '[dependencies] # real dependencies table\n'
            '# keep comment above other\n'
            '"other" = { path = "../other" } # keep inline comment\n\n'
            '[features]\n'
            'default = [] # keep features comment\n'
        )
        manifest.write_text(initial)
        self.invoke('add','common','--git',url,'--tag','v1.0.0','--manifest-path',manifest,env=env)
        after_add=manifest.read_text()
        self.assertIn('# Top manifest comment',after_add)
        self.assertIn('dependencies.common = "kept-in-tool-table"',after_add)
        self.assertIn('# [dependencies]',after_add)
        self.assertIn('# keep comment above other',after_add)
        self.assertIn('"other" = { path = "../other" } # keep inline comment',after_add)
        self.assertIn('# real dependencies table',after_add)
        self.assertIn('# keep features comment',after_add)
        self.assertEqual(tomllib.loads(after_add)['dependencies']['common'],{'git':url,'tag':'v1.0.0'})

        # Quoted existing key replacement keeps trailing comment and updates selector cleanly.
        quoted_initial=initial.replace('"other" = { path = "../other" } # keep inline comment',
                                       '"common" = { path = "../other" } # preserve common comment\n'
                                       '"other" = { path = "../other" } # keep inline comment')
        manifest.write_text(quoted_initial)
        self.invoke('add','common','--git',url,'--rev',rev[:8],'--manifest-path',manifest,env=env)
        after_replace=manifest.read_text()
        self.assertIn(f'common = {{ git = "{url}", rev = "{rev[:8]}" }} # preserve common comment',after_replace)
        self.assertIn('# keep features comment',after_replace)

        # Reject `[dependencies.<alias>]` subtable and dotted keys before modifying files.
        for bad_toml in (
            '[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\nother = { path = "../other" }\n\n[dependencies.common]\npath = "../other"\n',
            '[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\ncommon.path = "../other"\n',
        ):
            manifest.write_text(bad_toml)
            rejected=self.invoke('add','common','--git',url,'--tag','v1.0.0','--manifest-path',manifest,env=env,expected=1)
            self.assertEqual(self.code(rejected),'PKG0001',rejected)
            self.assertEqual(manifest.read_text(),bad_toml)

    def test_git_dependency_remote_blocks_file_protocol_and_smuggling(self):
        # G0.1 security: direct `file://` URLs pass `protocol.file.allow=always`, while remote
        # (`ssh://` / SCP) URLs pass `protocol.file.allow=never` and remote manifests cannot declare `file://`.
        local_dep,local_url,local_rev,home,env,app=self.git_fixture()
        remote_bare=Path(tempfile.mkdtemp(prefix='remotebare-',dir=WORK))
        remote_work=Path(tempfile.mkdtemp(prefix='remotework-',dir=WORK))
        self.git(remote_bare,'init','--bare','-q')
        self.git(remote_work,'init','-q')
        (remote_work/'crux.toml').write_text(
            '[package]\nname = "remote_pkg"\nversion = "0.1.0"\nentry = "src/lib.cx"\n\n'
            f'[dependencies]\nlocal = {{ git = "{local_url}", rev = "{local_rev}" }}\n'
        )
        (remote_work/'src').mkdir()
        (remote_work/'src/lib.cx').write_text('module lib; import local; pub fn v():i32{return local::value();}')
        self.git(remote_work,'add','-A')
        self.git(remote_work,'commit','-q','-m','remote smuggle')
        branch=self.git(remote_work,'rev-parse','--abbrev-ref','HEAD')
        self.git(remote_work,'push','-q',remote_bare.as_uri(),branch)

        real_git=shutil.which('git')
        self.assertIsNotNone(real_git)
        bin_dir=Path(tempfile.mkdtemp(prefix='proto-',dir=WORK))
        log_file=bin_dir/'proto.log'
        helper=bin_dir/'git_proxy.py'
        remote_uri=remote_bare.as_uri()
        helper.write_text(
            'import os, subprocess, sys\n'
            'args = sys.argv[1:]\n'
            'if args and args[0] == "--version":\n'
            f'    sys.exit(subprocess.call([{json.dumps(real_git)}, *args]))\n'
            f'log_path = {json.dumps(str(log_file))}\n'
            'with open(log_path, "a", encoding="utf-8") as f:\n'
            '    f.write(" ".join(args) + "\\n")\n'
            'has_fake_ssh = "ssh://git@remote.example/org/pkg.git" in args\n'
            'rewritten = [\n'
            f'    {json.dumps(remote_uri)} if a == "ssh://git@remote.example/org/pkg.git"\n'
            '    else ("protocol.file.allow=always" if (has_fake_ssh and a == "protocol.file.allow=never") else a)\n'
            '    for a in args\n'
            ']\n'
            f'sys.exit(subprocess.call([{json.dumps(real_git)}, *rewritten]))\n'
        )
        if os.name=='nt':
            wrapper=bin_dir/'git.bat'
            wrapper.write_text(f'@echo off\r\n"{sys.executable}" "{helper}" %*\r\n')
        else:
            wrapper=bin_dir/'git'
            wrapper.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{helper}" "$@"\n')
            wrapper.chmod(0o755)

        proxy_env=dict(env,CRUX_GIT=str(wrapper))
        # Direct `file://` uses protocol.file.allow=always.
        self.set_dependency(app,f'{{ git = "{local_url}", rev = "{local_rev}" }}')
        self.invoke('fetch','--manifest-path',app/'crux.toml',env=proxy_env)
        self.assertIn('protocol.file.allow=always',log_file.read_text())

        # Remote `ssh://` uses protocol.file.allow=never AND rejects transitive `file://` smuggling!
        log_file.unlink()
        self.set_dependency(app,f'{{ git = "ssh://git@remote.example/org/pkg.git", branch = "{branch}" }}')
        smuggled=self.invoke('fetch','--manifest-path',app/'crux.toml',env=proxy_env,expected=1)
        self.assertEqual(self.code(smuggled),'PKG0001',smuggled)
        self.assertIn('cannot depend on a file://',smuggled['diagnostics'][0]['message'])
        self.assertIn('protocol.file.allow=never',log_file.read_text())
        self.assertNotIn('protocol.file.allow=always',log_file.read_text())

    def test_lib_table_builds_a_library(self):
        # RF2.a2 (library-output.md): `[lib] kind` makes `crux build` link the library; the
        # unchanged rebuild is a no-op hit; a deleted Windows import library relinks.
        windows=os.name=='nt'
        library=self.new('clib',True)
        (library/'src/lib.cx').write_text('module lib;\nexport C fn clib_add(a: i32, b: i32): i32 { return a + b; }\n')
        manifest=library/'crux.toml'
        base=manifest.read_text()
        for kind in ('shared','static'):
            manifest.write_text(base+f'\n[lib]\nkind = "{kind}"\nname = "cmath"\nheader = "include/cmath.h"\n')
            built=self.invoke('build','--manifest-path',manifest,'--offline')
            shared=kind=='shared'
            # RF2.b1: `[lib] header` -> --emit-header; the prototype of the export.
            header=library/'include/cmath.h'
            self.assertIn('CMATH_API int32_t clib_add(int32_t a, int32_t b);',header.read_text())
            header.unlink()
            self.invoke('build','--manifest-path',manifest,'--offline')
            self.assertTrue(header.is_file()) # a product: a deleted header is written again
            name=('cmath.dll' if shared else 'cmath.lib') if windows else ('libcmath.so' if shared else 'libcmath.a')
            product=library/'.crux/build/dev'/name
            self.assertTrue(product.is_file(),built)
            again=self.invoke('build','--manifest-path',manifest,'--offline')
            self.assertIn(('input_manifest',True),[(p['name'],p.get('cache_hit')) for p in again['phases']],again)
            if shared and windows:
                implib=product.with_suffix('.lib')
                self.assertTrue(implib.is_file())
                self.assertTrue(product.with_suffix('.pdb').is_file()) # dev profile: debug info
                implib.unlink()
                self.invoke('build','--manifest-path',manifest,'--offline')
                self.assertTrue(implib.is_file())
        self.invoke('run','--manifest-path',manifest,'--offline',expected=1)
        manifest.write_text(base+'\n[lib]\nkind = "dynamic"\n')
        failed=self.invoke('build','--manifest-path',manifest,'--offline',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        manifest.write_text(base+'\n[lib]\nkind = "shared"\nname = "../x"\n')
        failed=self.invoke('build','--manifest-path',manifest,'--offline',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)

    def test_lib_exports_root_package_only_and_panic_gate(self):
        # RF2.d.5 F-038 (D-C387): a dependency's `export C fn` (a C callback) stays C-callable
        # but is no DLL / .so export and stays out of the header with its types (old: both
        # leaked). F-040 (D-C390): `crux check|build --deny-panic-from / --panic-allowlist` and
        # `[lib] deny-panic-from / panic-allowlist` (old: PKG0001 unknown option / field).
        windows=os.name=='nt'
        dep=self.new('cbdep',True)
        (dep/'src/lib.cx').write_text('module lib;\nc struct DepRec {\n    a: u32;\n}\n'
            'export C fn dep_cb(p: const DepRec*): u32 { return 7; }\n'
            'pub fn twice(a: u32): u32 { return a * 2; }\n')
        library=self.new('capi',True)
        self.invoke('add','cbdep','--path',dep,'--manifest-path',library/'crux.toml','--offline')
        (library/'src/lib.cx').write_text('module lib;\nimport cbdep;\n'
            'export C fn api_one(): u32 { return 1; }\n'
            'export C fn api_twice(a: u32): u32 { return cbdep::twice(a); }\n')
        manifest=library/'crux.toml'
        base=manifest.read_text()
        manifest.write_text(base+'\n[lib]\nkind = "shared"\nname = "capi"\nheader = "include/capi.h"\n')
        self.invoke('build','--manifest-path',manifest,'--offline')
        header=(library/'include/capi.h').read_text()
        self.assertIn('api_one',header)
        self.assertNotIn('dep_cb',header)
        self.assertNotIn('DepRec',header)
        product=library/'.crux/build/dev'/('capi.dll' if windows else 'libcapi.so')
        import vendor_c
        tool=vendor_c.find_tool(None,['llvm-readobj' if windows else 'llvm-nm'])
        args=[tool,'--coff-exports',product] if windows else [tool,'-D','--defined-only',product]
        listed=subprocess.run(list(map(str,args)),capture_output=True,text=True).stdout
        self.assertIn('api_one',listed)
        self.assertNotIn('dep_cb',listed)
        # Panic gate: the flags, then the [lib] fields.
        codes=lambda data: [d['code'] for d in json.loads(data['compiler_report_json'])['diagnostics']]
        failed=self.invoke('check','--manifest-path',manifest,'--offline','--deny-panic-from=api_twice',expected=1)
        self.assertIn('E0613',codes(failed),failed)
        self.invoke('check','--manifest-path',manifest,'--offline','--deny-panic-from=api_one')
        (library/'allow.txt').write_text('cbdep::lib::twice?: C callers keep a small\napi_twice: C callers keep a small\n')
        self.invoke('check','--manifest-path',manifest,'--offline','--deny-panic-from=api_twice',
                    f'--panic-allowlist={library/"allow.txt"}')
        # The gated build right after the ungated one above, nothing else changed: the no-op
        # fast path must not hide the gate (old: "(cache hit)" rc 0).
        failed=self.invoke('build','--manifest-path',manifest,'--offline','--deny-panic-from=api_twice',expected=1)
        self.assertIn('E0613',codes(failed),failed)
        lib_head='\n[lib]\nkind = "shared"\nname = "capi"\nheader = "include/capi.h"\n'
        manifest.write_text(base+lib_head+'deny-panic-from = ["api_one", "api_twice"]\n')
        failed=self.invoke('build','--manifest-path',manifest,'--offline',expected=1)
        self.assertIn('E0613',codes(failed),failed)
        manifest.write_text(base+lib_head+'deny-panic-from = ["api_one", "api_twice"]\npanic-allowlist = "allow.txt"\n')
        self.invoke('check','--manifest-path',manifest,'--offline')
        for bad in ('deny-panic-from = "api_one"','deny-panic-from = ["a b"]','panic-allowlist = "../x"'):
            manifest.write_text(base+f'\n[lib]\nkind = "shared"\n{bad}\n')
            failed=self.invoke('check','--manifest-path',manifest,'--offline',expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        failed=self.invoke('check','--manifest-path',manifest,'--offline','--panic-allowlist=x.txt',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)

    def test_lib_panic_gate_project_names_and_dev_unsafe(self):
        # RF2.d.6 F-043 (D1094-D1096): a dev `crux check` gated every `export C unsafe fn` on
        # P0008; allowlist names `types::f` / `pkg::types::f` were E0005 in a project build
        # (modules are stored `p_<id>.types`); `((raw >> 60) & 0xF) as u8` kept a P0004 check;
        # `crux check --profile release` was PKG0001.
        library=self.new('gatecapi',True)
        (library/'src/lib.cx').write_text('module lib;\nimport types;\n'
            'fn h(x: u64): u8 { return (x & 0xF) as u8; }\n'
            'export C unsafe fn f(p: u32*?, x: u64): u8 {\n'
            '    unsafe { if let q = p { *q = 1; } }\n'
            '    return h(x) | types::decode_handle(x) | types::wide(x);\n}\n')
        (library/'src/types.cx').write_text('module types;\n'
            'pub fn decode_handle(raw: u64): u8 { return ((raw >> 60) & 0xF) as u8; }\n'
            'pub fn wide(raw: u64): u8 { return raw as u8; }\n')
        manifest=library/'crux.toml'
        manifest.write_text(manifest.read_text()+'\n[lib]\nkind = "shared"\nname = "gatecapi"\n'
            'deny-panic-from = ["f"]\npanic-allowlist = "allow.txt"\n')
        codes=lambda data: [d['code'] for d in json.loads(data['compiler_report_json'])['diagnostics']]
        allow=library/'allow.txt'
        allow.write_text('lib::missing?: absent on this target\n')
        failed=self.invoke('check','--manifest-path',manifest,'--offline',expected=1)
        self.assertIn('E0613',codes(failed),failed)
        self.assertIn('types::wide',json.dumps(failed))
        self.assertNotIn('P0008',json.dumps(failed))
        for name in ('types::wide','gatecapi::types::wide'):
            allow.write_text(f'{name}: C callers pass small handles\n')
            self.invoke('check','--manifest-path',manifest,'--offline')
            self.invoke('check','--manifest-path',manifest,'--offline','--profile','release')
            self.invoke('build','--manifest-path',manifest,'--offline','--release')

    def test_type_argument_field_default_edit_rebuilds_its_reader(self):
        # PF1.a nit (audit row 29 addendum): field defaults stay out of layout_text; the literal
        # that omits the field reads the hidden default constant, so a default edit must still
        # rebuild the CGU holding that literal and the run must see the new value.
        app=self.new('default-app')
        (app/'src/main.cx').write_text('module main;\nimport engine;\n'
            'fn main(): i32 {\n    return engine::run();\n}\n')
        engine=app/'src/engine.cx'
        def write(default):
            engine.write_text('module engine;\nimport std::collection::ArrayList;\n'
                f'struct Node {{\n    a: i32;\n    b: i32 = {default};\n}}\n'
                'pub fn run(): i32 {\n    var nodes = ArrayList<Node>.new();\n'
                '    nodes.push(Node { a: 1 });\n    var total: i32 = 0;\n    var i: usize = 0;\n'
                '    while (i < nodes.len()) {\n        total += nodes[i].b;\n        i += 1;\n    }\n'
                '    if (total == 7) {\n        return 0;\n    }\n    return total;\n}\n')
        write(7)
        self.invoke('run','--manifest-path',app/'crux.toml','--offline')
        write(9)
        self.invoke('run','--manifest-path',app/'crux.toml','--offline',expected=9)

    def test_doc_writes_the_site_with_the_manifest_version(self):
        # crux-doc.md step 7 (D319): `crux doc` wraps `cruxc doc --format html`; never --open here.
        app=self.new('doc-app')
        (app/'src/main.cx').write_text('/// The app.\nmodule main;\n/// A point.\npub struct Point { pub x: i32; }\nfn main(): i32 { return 0; }\n')
        version=tomllib.loads((app/'crux.toml').read_text())['package']['version']
        report=self.invoke('doc','--manifest-path',app/'crux.toml','--offline')
        self.assertIn('compiler_doc',[phase['name'] for phase in report['phases']])
        site=app/'build/doc'
        index=(site/'index.html').read_text(encoding='utf-8')
        self.assertIn(f'<h1>doc-app <span class="muted">{version}</span></h1>',index)
        # Module paths use the user spelling, not the source plan's package identity (D328).
        self.assertIn('<a href="m/main.html"><code>main</code></a>',index)
        self.assertTrue((site/'t/main.Point.html').is_file())
        self.invoke('doc','--manifest-path',app/'crux.toml','--offline','--out',self.root/'site')
        self.assertTrue((self.root/'site/m/main.html').is_file())
        failed=self.invoke('check','--manifest-path',app/'crux.toml','--out',self.root/'x',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)

    def test_doc_dependency_project_and_error_limit(self):
        # Debt (crux doc): a project with a path dependency documents the entry package only
        # (its source pages too); `--error-limit` reaches cruxc doc.
        app=self.new('doc-dep-app')
        library=self.new('doc-dep-lib',True)
        self.invoke('add','doc_dep_lib','--path',library,'--manifest-path',app/'crux.toml','--offline')
        (library/'src/lib.cx').write_text('/// The library.\nmodule lib;\n/// Forty-two.\npub fn value(): i32 { return 42; }\n')
        (app/'src/main.cx').write_text('/// The app.\nmodule main;\nimport doc_dep_lib;\n/// Entry.\nfn main(): i32 { return doc_dep_lib::value() - 42; }\n')
        self.invoke('doc','--manifest-path',app/'crux.toml','--offline')
        site=app/'build/doc'
        pages=sorted(p.relative_to(site).as_posix() for p in site.rglob('*.html'))
        self.assertEqual(pages,['all.html','index.html','m/main.html','src/main.cx.html'])
        self.assertNotIn('Forty-two',(site/'all.html').read_text(encoding='utf-8'))
        # Three parse errors: the default limit reports them all, --error-limit 1 only the first.
        (app/'src/main.cx').write_text('module main;\nfn a( {}\nfn b( {}\nfn c( {}\nfn main(): i32 { return 0; }\n')
        def errors(*extra):
            failed=self.invoke('doc','--manifest-path',app/'crux.toml','--offline',*extra,expected=1)
            return re.findall(r'error (E\d+)',failed['compiler_stderr'])
        self.assertEqual(errors().count('E0002'),0)
        self.assertGreater(len(errors()),1)
        self.assertEqual(errors('--error-limit','1'),['E0003','E0002']) # E0002 = the cutoff note

    def test_cruxc_doc_refuses_a_page_over_an_input(self):
        # Debt (crux doc protects_input): pages are `.html` and project inputs `.cx`, so only a
        # direct cruxc run can aim a page at an input: an entry named index.html, --out its folder.
        # Every page is checked before any is written, so nothing changes.
        folder=self.root/'over'
        folder.mkdir()
        entry=folder/'index.html'
        entry.write_bytes(b'/// M.\nmodule index;\nfn main(): i32 { return 0; }\n')
        before=self.snapshot(folder)
        run=subprocess.run([str(COMPILER),'doc',str(entry),'--format','html','--out',str(folder)],capture_output=True,text=True,timeout=45*SLOW)
        self.assertEqual(run.returncode,1,run.stdout+run.stderr)
        self.assertIn('E0005: doc output must not overwrite an input source',run.stderr)
        self.assertEqual(self.snapshot(folder),before)

    def test_package_graph_size_is_not_capped(self):
        # A 130-package dependency chain: the prototype refused more than 128 packages (graph,
        # lock and compiler source plan) and dependency chains deeper than 64.
        count=130
        for index in range(count):
            package=self.root/('p%d'%index)
            (package/'src').mkdir(parents=True)
            manifest="[package]\nname = 'p%d'\nversion = '0.1.0'\nentry = 'src/lib.cx'\n"%index
            if index+1<count:
                manifest+="\n[dependencies]\np%d = { path = '../p%d' }\n"%(index+1,index+1)
                body='module lib; import p%d; pub fn value():i32{return p%d::value()+1;}'%(index+1,index+1)
            else:
                body='module lib; pub fn value():i32{return 0;}'
            (package/'crux.toml').write_text(manifest)
            (package/'src/lib.cx').write_text(body)
        app=self.new('chain-app')
        self.invoke('add','p0','--path',self.root/'p0','--manifest-path',app/'crux.toml','--offline')
        (app/'src/main.cx').write_text('module main; import p0; fn main():i32{return p0::value();}')
        built=self.invoke('run','--manifest-path',app/'crux.toml','--offline',expected=count-1)
        self.assertEqual(len(built['packages']),count+1)
        self.assertEqual(len(tomllib.loads((app/'crux.lock').read_text())['packages']),count+1)
        # The lock is reread (locked graph walk) on the next build.
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked',expected=count-1)

    def test_test_file_count_is_not_capped(self):
        # The prototype refused more than 128 test files.
        app=self.new('many-tests')
        count=130
        (app/'tests').mkdir(exist_ok=True)
        for index in range(count):
            (app/('tests/t%d.cx'%index)).write_text('module t%d; fn main(){}'%index)
        report=self.invoke('test','--manifest-path',app/'crux.toml','--offline',timeout=600)
        self.assertEqual(len(report['tests']),count)

    def test_unit_test_runner(self):
        # L3 (D639, D640): `crux test` builds the package with `cruxc --test`, runs every
        # `test` declaration, restarts the binary after a panic, honours an expected panic,
        # filters by name and reports `test_cases` + `test_summary`; a failure exits nonzero.
        app=self.new('unit-tests')
        (app/'src/util.cx').write_text('module util; pub fn half(x:i32):i32{ return x/2; }'
                                       'test "half of four" { assert(half(4)==2); }')
        (app/'src/main.cx').write_text(
            'module main; import util; fn main():i32{ return util::half(4); }'
            'test "passes" { assert(util::half(6)==3); }'
            'test "fails" { assert(util::half(6)==4, "wrong half"); }'
            'test "divides by zero" panics P0002 { let z=util::half(0); let q=4/z; }'
            'test "wrong panic" panics P0001 { assert(false); }'
            'test "after the panics" { assert(true); }')
        report=self.invoke('test','--manifest-path',app/'crux.toml','--offline',expected=1)
        cases={(c['module'],c['name']):c for c in report['test_cases']}
        self.assertEqual(list(cases),[('main','passes'),('main','fails'),('main','divides by zero'),
                                      ('main','wrong panic'),('main','after the panics'),
                                      ('util','half of four')])
        status={name:c['status'] for (_,name),c in cases.items()}
        self.assertEqual(status,{'passes':'pass','fails':'fail','divides by zero':'pass',
                                 'wrong panic':'fail','after the panics':'pass',
                                 'half of four':'pass'})
        self.assertIn('P0009: assertion failed: wrong half',cases[('main','fails')]['stderr'])
        self.assertEqual(cases[('main','wrong panic')]['message'],
                         'expected panic P0001, got P0009')
        self.assertEqual(cases[('main','divides by zero')]['expected_panic'],'P0002')
        self.assertEqual(report['test_summary'],{'passed':4,'failed':2,'skipped':0,'filtered':0})
        self.assertEqual(report['diagnostics'][0]['code'],'PKG0010')
        filtered=self.invoke('test','after','--manifest-path',app/'crux.toml','--offline')
        self.assertEqual([c['name'] for c in filtered['test_cases']],['after the panics'])
        self.assertEqual(filtered['test_summary'],{'passed':1,'failed':0,'skipped':0,'filtered':5})
        human=subprocess.run([str(TOOL),'test','util::','--manifest-path',app/'crux.toml',
                              '--offline'],cwd=self.root,capture_output=True,text=True,
                             timeout=45*SLOW)
        self.assertEqual(human.returncode,0,human.stdout+human.stderr)
        self.assertIn('test util::half of four ... ok',human.stdout)
        self.assertIn('test result: ok. 1 passed; 0 failed; 0 skipped; 5 filtered out',human.stdout)
        # The normal build still links `main` and runs no test.
        self.invoke('run','--manifest-path',app/'crux.toml','--offline',expected=2)

    def test_test_filter_selects_test_programs(self):
        # `crux test FILTER` / `--exclude` match a tests/*.cx program by its file stem (substring,
        # like a unit test's `module::name`); `--tag` leaves untagged programs out. Old code:
        # every program ran whatever the filter (`crux test alpha` still failed in beta.cx).
        app=self.new('filter-programs')
        manifest=app/'crux.toml'
        (app/'src/main.cx').write_text('module main; fn main():i32{ return 0; }'
                                       'test "alpha_unit" { assert(true); }'
                                       'test "beta_unit" { assert(true); }')
        (app/'tests').mkdir()
        (app/'tests/alpha.cx').write_text('module alpha; import std::io;'
                                          'fn main():i32{ discard io::println("ran-alpha"); return 0; }')
        (app/'tests/beta.cx').write_text('module beta; import std::io;'
                                         'fn main():i32{ discard io::println("ran-beta"); return 4; }')
        full=self.invoke('test','--manifest-path',manifest,'--offline',expected=4)
        self.assertEqual([t['path'] for t in full['tests']],['tests/alpha.cx','tests/beta.cx'])
        for args in (['alpha'],['lph'],['--exclude','bet']):
            with self.subTest(args=args):
                res=self.invoke('test',*args,'--manifest-path',manifest,'--offline')
                self.assertEqual([c['name'] for c in res['test_cases']],['alpha_unit'],res)
                self.assertEqual([(t['path'],t['exit_code']) for t in res['tests']],
                                 [('tests/alpha.cx',0)],res)
        tagged=self.invoke('test','--tag','none','--manifest-path',manifest,'--offline')
        self.assertEqual(tagged['tests'],[],tagged)
        human=subprocess.run([str(TOOL),'test','alpha','--manifest-path',manifest,'--offline',
                              '--color=never'],cwd=self.root,capture_output=True,text=True,
                             timeout=45*SLOW)
        self.assertEqual(human.returncode,0,human.stdout+human.stderr)
        self.assertIn('ran-alpha',human.stdout)
        self.assertNotIn('ran-beta',human.stdout)
        self.assertIn('program result: ok. 1 passed; 0 failed; 1 filtered out',human.stdout)
        nothing=subprocess.run([str(TOOL),'test','zzz','--manifest-path',manifest,'--offline',
                                '--color=never'],cwd=self.root,capture_output=True,text=True,
                               timeout=45*SLOW)
        self.assertEqual(nothing.returncode,0,nothing.stdout+nothing.stderr)
        self.assertIn('program result: ok. 0 passed; 0 failed; 2 filtered out',nothing.stdout)

    def test_unit_test_skip(self):
        # L-3 (D1049-D1051): `std::test::skip(reason)` ends a test as skipped (not pass, not
        # fail): own status, reason as message, own summary count; the next test still runs.
        app=self.new('unit-tests-skip')
        (app/'src/main.cx').write_text(
            'module main; import std::test::skip; fn main():i32{ return 0; }'
            'fn gpu_present(): bool { return false; }'
            'test "needs a gpu" { if (!gpu_present()) { skip("no adapter"); } assert(false); }'
            'test "skips an expected panic" panics P0009 { skip("later"); }'
            'test "runs after" { assert(true); }')
        report=self.invoke('test','--manifest-path',app/'crux.toml','--offline')
        cases={c['name']:c for c in report['test_cases']}
        self.assertEqual({n:c['status'] for n,c in cases.items()},
                         {'needs a gpu':'skipped','skips an expected panic':'skipped','runs after':'pass'})
        self.assertEqual(cases['needs a gpu']['message'],'no adapter')
        self.assertEqual(report['test_summary'],{'passed':1,'failed':0,'skipped':2,'filtered':0})
        human=subprocess.run([str(TOOL),'test','--manifest-path',app/'crux.toml','--offline'],
                             cwd=self.root,capture_output=True,text=True,timeout=45*SLOW)
        self.assertEqual(human.returncode,0,human.stdout+human.stderr)
        self.assertIn('test main::needs a gpu ... skipped: no adapter',human.stdout)
        self.assertIn('test result: ok. 1 passed; 0 failed; 2 skipped; 0 filtered out',human.stdout)
        self.assertNotIn('crux-test-skip',human.stdout)

    def progress_app(self):
        app=self.new('progress-lines')
        (app/'src/geo').mkdir()
        (app/'src/geo/area.cx').write_text(
            'module geo::area; pub fn square(x: i32): i32 { return x * x; }'
            'test "square" { assert(square(3) == 9); }')
        (app/'src/main.cx').write_text(
            'module main; import geo::area; import std::test::skip;'
            'fn main(): i32 { if (area::square(2) == 4) { return 0; } return 1; }'
            'test "one" { assert(true); } test "two fails" { assert(false); }'
            'test "three skips" { skip("later"); }')
        return app

    def human(self,*args,env=None,expected=0):
        run=subprocess.run([str(TOOL),*map(str,args)],cwd=self.root,capture_output=True,
                           text=True,timeout=90*SLOW,env=env)
        self.assertEqual(run.returncode,expected,run.stdout+run.stderr)
        return run

    def test_progress_plain_stage_lines(self):
        # `--progress=always` off a terminal = one plain line per finished stage on stderr
        # (no `\r`), counts from the same units the --timings counters count.
        app=self.progress_app()
        env={k:v for k,v in os.environ.items() if k not in ('CRUX_PROGRESS','CI')}
        timings=self.root/'progress-timings.json'
        run=self.human('build','--manifest-path',app/'crux.toml','--offline','--progress=always',
                       '--timings',timings,env=env)
        self.assertNotIn('\r',run.stderr)
        lines=re.findall(r'^progress: (\w+) (\d+)/(\d+) \d+ ms(.*)$',run.stderr,re.M)
        self.assertEqual([l[0] for l in lines],['load','check','borrow','codegen','link'],run.stderr)
        stages={key:(int(done),int(total),rest) for key,done,total,rest in lines}
        counters=json.loads(timings.read_text())['counters']
        units=counters['modules_checked']
        self.assertGreater(units,2,counters) # main, geo::area and the std units they import
        for key in ('load','check','borrow'):
            self.assertEqual(stages[key][:2],(units,units),(key,run.stderr))
        self.assertEqual(stages['codegen'][:2],(counters['cgus_built'],counters['cgus_built']))
        self.assertEqual(stages['link'][:2],(1,1))
        # A cached rebuild: no codegen stage (nothing to build), the reused CGUs on no line.
        again=self.human('build','--manifest-path',app/'crux.toml','--offline','--progress=always',
                         env=env)
        self.assertNotIn('progress: codegen',again.stderr)
        # `crux test`: the tests stage counts every run test, failed and skipped, then a summary.
        tests=self.human('test','--manifest-path',app/'crux.toml','--offline','--progress=always',
                         env=env,expected=1)
        self.assertRegex(tests.stderr,r'(?m)^progress: tests 4/4 \d+ ms  1 failed  1 skipped$')
        self.assertRegex(tests.stderr,r'(?m)^progress: tests done: 2 passed, 1 failed, 1 skipped '
                         r'in (\d+ ms|\d+\.\ds); slowest: [^\n]+ (\d+ ms|\d+\.\ds)$')
        self.assertIn('test result: FAILED. 2 passed; 1 failed; 1 skipped',tests.stdout)
        self.assertNotIn('progress:',tests.stdout)
        # CRUX_PROGRESS=always is the flag's twin; the flag wins over it.
        self.assertIn('progress: tests done',self.human(
            'test','--manifest-path',app/'crux.toml','--offline',
            env={**env,'CRUX_PROGRESS':'always'},expected=1).stderr)
        self.assertNotIn('progress:',self.human(
            'test','--manifest-path',app/'crux.toml','--offline','--progress=never',
            env={**env,'CRUX_PROGRESS':'always'},expected=1).stderr)
        bad=self.human('build','--manifest-path',app/'crux.toml','--offline','--progress=loud',
                       env=env,expected=1)
        self.assertIn('--progress takes auto, always or never',bad.stdout+bad.stderr)

    def test_relayed_output_line_endings(self):
        # The driver relays cruxc's diagnostics and the program's output it captured. cruxc
        # writes through text-mode streams (CRLF on Windows), and the driver's own text-mode
        # stream added a second CR: `\r\r\n` per diagnostic line. Each relayed line now ends
        # in exactly one platform newline.
        app=self.new('relay-newlines')
        main=app/'src/main.cx'
        main.write_text('module main;\nfn main(): i32 { let x: i32 = true; return x; }\n')
        broken=subprocess.run([str(TOOL),'build','--manifest-path',str(app/'crux.toml'),'--offline'],
                              cwd=self.root,capture_output=True,timeout=90*SLOW)
        self.assertNotEqual(broken.returncode,0)
        self.assertIn(b'E0102',broken.stderr)
        newline=b'\r\n' if os.name=='nt' else b'\n'
        for stream in (broken.stdout,broken.stderr):
            self.assertNotIn(b'\r\r',stream)
        self.assertTrue(broken.stderr.endswith(newline),broken.stderr)
        main.write_text('module main;\nimport std::io;\n'
                        'fn main(): i32 { discard io::println("one"); discard io::println("two"); return 0; }\n')
        ran=subprocess.run([str(TOOL),'run','--manifest-path',str(app/'crux.toml'),'--offline'],
                           cwd=self.root,capture_output=True,timeout=90*SLOW)
        self.assertEqual(ran.returncode,0,ran.stderr)
        self.assertNotIn(b'\r\r',ran.stdout+ran.stderr)
        self.assertIn(b'one'+newline+b'two'+newline,ran.stdout)

    def test_progress_default_output_unchanged(self):
        # Off a terminal the default (auto) shows nothing: stdout and stderr are byte-identical
        # to `--progress=never` (a stray CRUX_PROGRESS value never changes that either).
        app=self.progress_app()
        env={k:v for k,v in os.environ.items() if k!='CRUX_PROGRESS'}
        for command,expected in (('build',0),('test',1)):
            args=(command,'--manifest-path',app/'crux.toml','--offline')
            self.human(*args,env=env,expected=expected) # warm: every run below is a cache hit
            never=self.human(*args,'--progress=never',env=env,expected=expected)
            for variant in ({},{'CRUX_PROGRESS':'auto'},{'CRUX_PROGRESS':'bogus'}):
                default=self.human(*args,env={**env,**variant},expected=expected)
                self.assertEqual(default.stdout,never.stdout,variant)
                self.assertEqual(default.stderr,never.stderr,variant)
                self.assertNotIn('progress:',default.stderr)

    def test_unit_test_count_is_not_capped(self):
        # P2 a1 (Vortex shape, ~5000 root-package tests): one `--crux-test-run` argv with every
        # index overflowed the Windows command line ("PKG0002: cannot launch"); runs are now
        # batched. A failing test in a later batch still restarts the binary and is reported.
        app=self.new('unit-tests-many')
        count=6000
        tests=''.join('test "t%d" { assert(%s); }'%(i,'false' if i==4000 else 'true')
                      for i in range(count))
        (app/'src/main.cx').write_text('module main; fn main():i32{ return 0; }'+tests)
        report=self.invoke('test','--manifest-path',app/'crux.toml','--offline',expected=1,
                           timeout=600)
        self.assertEqual(report['test_summary'],{'passed':count-1,'failed':1,'skipped':0,'filtered':0})
        status={c['name']:c['status'] for c in report['test_cases']}
        self.assertEqual(status['t4000'],'fail')
        self.assertEqual(status['t%d'%(count-1)],'pass')

    def test_unit_tests_of_modules_nothing_imports(self):
        # A module under src/ that no import reaches still has its tests run (old: skipped
        # silently, `1 passed` with the module's failing test unseen); nested modules too.
        app=self.new('unit-tests-lonely')
        (app/'src/main.cx').write_text('module main; fn main():i32{ return 0; }'
                                       'test "entry" { assert(true); }')
        (app/'src/lonely.cx').write_text('module lonely; test "never imported" { assert(false); }')
        (app/'src/sub').mkdir()
        (app/'src/sub/deep.cx').write_text('module sub::deep; test "deep one" { assert(true); }')
        report=self.invoke('test','--manifest-path',app/'crux.toml','--offline',expected=1)
        status={(c['module'],c['name']):c['status'] for c in report['test_cases']}
        self.assertEqual(status,{('main','entry'):'pass',('lonely','never imported'):'fail',
                                 ('sub::deep','deep one'):'pass'})
        self.assertEqual(report['test_summary'],{'passed':2,'failed':1,'skipped':0,'filtered':0})
        # A module added after a build is not a stale no-op hit: the new test is seen.
        (app/'src/lonely.cx').write_text('module lonely; test "never imported" { assert(true); }')
        (app/'src/later.cx').write_text('module later; test "added later" { assert(true); }')
        again=self.invoke('test','--manifest-path',app/'crux.toml','--offline')
        self.assertEqual(sorted(c['name'] for c in again['test_cases']),
                         ['added later','deep one','entry','never imported'])

    def test_unit_test_cache_invalidation_when_only_test_blocks_change(self):
        # V-003: editing or adding `test` blocks in a non-entry module must rebuild the entry CGU's
        # test table even when every public interface is unchanged and `.crux/compiler` is warm.
        app=self.new('unit-test-cache-v003',library=True)
        (app/'src/lib.cx').write_text('module app; import sub;\npub fn run(): i32 { return sub::helper(); }\n')
        (app/'src/sub.cx').write_text('module sub;\npub fn helper(): i32 { return 7; }\n'
                                      'test "old_name" { assert(helper() == 7); }\n')
        first=self.invoke('test','old_name','--manifest-path',app/'crux.toml','--offline')
        self.assertEqual([(c['module'],c['name'],c['status']) for c in first['test_cases']],
                         [('sub','old_name','pass')])
        (app/'src/sub.cx').write_text('module sub;\npub fn helper(): i32 { return 7; }\n'
                                      'test "new_name" { assert(helper() == 7); }\n'
                                      'test "added_name" { assert(helper() == 7); }\n')
        second=self.invoke('test','new_name','--manifest-path',app/'crux.toml','--offline')
        self.assertEqual([(c['module'],c['name'],c['status']) for c in second['test_cases']],
                         [('sub','new_name','pass')])
        self.assertEqual(second['test_summary']['filtered'],1)
        shutil.rmtree(app/'.crux/build/dev/tests')
        third=self.invoke('test','added_name','--manifest-path',app/'crux.toml','--offline')
        self.assertEqual([(c['module'],c['name'],c['status']) for c in third['test_cases']],
                         [('sub','added_name','pass')])

    def test_unit_tests_skip_target_gated_modules(self):
        # RF1.b (F-005, D1030): `@target::os(..)` before `module` gates the whole module, so
        # `crux test` (which loads every src/ module) skips one for another OS: its missing
        # imports and other-OS types are never resolved. Old code: E0003 at the `@`.
        host,other=('windows','linux') if os.name=='nt' else ('linux','windows')
        app=self.new('unit-tests-gated')
        (app/'src/main.cx').write_text('module main;\n@target::os("'+other+'")\nimport osonly;\n'
                                       'fn main(): i32 { return 0; }\ntest "entry" { assert(true); }\n')
        (app/'src/osonly.cx').write_text('/// Only on '+other+'.\n@target::os("'+other+'")\n'
                                         'module osonly;\nimport not_here::binding;\n'
                                         'pub fn f(): NoSuchType {\n    return 1;\n}\n'
                                         'test "other os" {\n    assert(false);\n}\n')
        (app/'src/native.cx').write_text('@target::os("'+host+'")\nmodule native;\n'
                                         'test "host os" {\n    assert(true);\n}\n')
        report=self.invoke('test','--manifest-path',app/'crux.toml','--offline')
        status={(c['module'],c['name']):c['status'] for c in report['test_cases']}
        self.assertEqual(status,{('main','entry'):'pass',('native','host os'):'pass'})
        fmt=subprocess.run([str(TOOL),'fmt','--check',str(app/'src/osonly.cx'),str(app/'src/native.cx')],
                           capture_output=True,text=True,timeout=45*SLOW)
        self.assertEqual(fmt.returncode,0,fmt.stdout+fmt.stderr)
        # Only target conditions may stand before `module`.
        (app/'src/native.cx').write_text('@layout::align(8)\nmodule native;\n')
        bad=subprocess.run([str(COMPILER),'check',str(app/'src/native.cx')],capture_output=True,
                           text=True,timeout=45*SLOW)
        self.assertNotEqual(bad.returncode,0)
        self.assertIn('E0801',bad.stdout+bad.stderr)

    def test_unit_tests_stay_inside_the_package(self):
        # A nested package under src/ and the tests/ + examples/ programs of a package whose source
        # root is the package root are not modules of the package: their tests are not run
        # (old: their `module main` files became synthetic imports of the entry).
        app=self.new('unit-tests-bounded')
        (app/'src/main.cx').write_text('module main; fn main():i32{ return 0; }'
                                       'test "entry" { assert(true); }')
        nested=self.new('unit-tests-bounded/src/inner')
        (nested/'src/main.cx').write_text('module main; fn main(){} test "inner" { assert(false); }')
        report=self.invoke('test','--manifest-path',app/'crux.toml','--offline')
        self.assertEqual([(c['module'],c['name']) for c in report['test_cases']],[('main','entry')])
        flat=self.new('unit-tests-flat')
        manifest=flat/'crux.toml'
        text=manifest.read_text()
        manifest.write_text(text.replace("entry = 'src/main.cx'",'source_root = "."\nentry = "main.cx"',1))
        (flat/'src/main.cx').unlink()
        (flat/'src').rmdir()
        (flat/'main.cx').write_text('module main; fn main():i32{ return 0; }'
                                    'test "entry" { assert(true); }')
        (flat/'extra.cx').write_text('module extra; test "extra" { assert(true); }')
        (flat/'tests').mkdir(exist_ok=True)
        (flat/'tests/prog.cx').write_text('module main; fn main(){} test "prog" { assert(false); }')
        (flat/'examples').mkdir(exist_ok=True)
        (flat/'examples/demo.cx').write_text('module main; fn main(){} test "demo" { assert(false); }')
        report=self.invoke('test','--manifest-path',manifest,'--offline')
        names=sorted((c['module'],c['name']) for c in report['test_cases'])
        self.assertEqual(names,[('extra','extra'),('main','entry')])

    def test_unit_test_parallel_tags_exclude_and_serial(self):
        app=self.new('unit-tests-parallel')
        lock_file=(app/'serial.lock').as_posix()
        (app/'src/main.cx').write_text(
            'module main;\n'
            'import std::fs;\n'
            'import std::string::StringView;\n'
            'import std::test::skip;\n'
            'import std::thread;\n'
            'import std::time::Duration;\n'
            'fn main(): i32 { return 0; }\n'
            'fn serial_step(p: StringView) {\n'
            '    match fs::exists(p) { ok(e) => { assert(!e); }, err(_) => { assert(false); } }\n'
            '    match fs::write_file(p, "1".bytes()) { ok() => {}, err(_) => { assert(false); } }\n'
            '    thread::sleep(Duration.from_millis(35));\n'
            '    match fs::exists(p) { ok(e) => { assert(e); }, err(_) => { assert(false); } }\n'
            '    match fs::remove_file(p) { ok() => {}, err(_) => { assert(false); } }\n'
            '}\n'
            '@test::tag("fast", "core.v1")\n'
            'test "alpha" { assert(true); }\n'
            '@test::tag("slow", "gpu")\n'
            'test "heavy" { assert(true); }\n'
            '@test::tag("fast")\n'
            'test "skip_me" { skip("env"); }\n'
            'test "panic_me" panics P0009 { assert(false); }\n'
            'test "fail_me" { assert(false); }\n'
            '@test::tag("slow")\n'
            '@test::serial\n'
            f'test "ser_one" {{ serial_step("{lock_file}"); }}\n'
            '@test::serial\n'
            f'test "ser_two" {{ serial_step("{lock_file}"); }}\n'
        )
        # Default parallel execution + --test-jobs vs -j 1 give identical ordered test_cases.
        full=self.invoke('test','--manifest-path',app/'crux.toml','--offline',expected=1)
        self.assertIn('test_cases',full,full)
        expected_order=['alpha','heavy','skip_me','panic_me','fail_me','ser_one','ser_two']
        self.assertEqual([c['name'] for c in full['test_cases']],expected_order)
        self.assertEqual(full['test_summary'],{'passed':5,'failed':1,'skipped':1,'filtered':0})
        by_name={c['name']:c for c in full['test_cases']}
        self.assertEqual(by_name['alpha']['tags'],['fast','core.v1'])
        self.assertFalse(by_name['alpha']['serial'])
        self.assertEqual(by_name['heavy']['tags'],['slow','gpu'])
        self.assertTrue(by_name['ser_one']['serial'])
        self.assertEqual(by_name['ser_one']['tags'],['slow'])
        self.assertTrue(by_name['ser_two']['serial'])

        # Repeatable --exclude + --exclude-tag + --test-jobs runs clean passing subset.
        filtered=self.invoke('test','--exclude','fail_me','--exclude-tag','slow',
                             '--test-jobs','3','--manifest-path',app/'crux.toml','--offline')
        self.assertEqual([c['name'] for c in filtered['test_cases']],
                         ['alpha','skip_me','panic_me','ser_two'])
        self.assertEqual(filtered['test_summary'],{'passed':3,'failed':0,'skipped':1,'filtered':3})

        # Positional filter + --exclude + --tag + -j 1.
        tagged=self.invoke('test','--tag','gpu','--manifest-path',app/'crux.toml','--offline')
        self.assertEqual([c['name'] for c in tagged['test_cases']],['heavy'])
        self.assertEqual(tagged['test_summary'],{'passed':1,'failed':0,'skipped':0,'filtered':6})

        both_tags=self.invoke('test','-j','1','--tag','fast,gpu','--exclude','skip',
                              '--manifest-path',app/'crux.toml','--offline')
        self.assertEqual([c['name'] for c in both_tags['test_cases']],['alpha','heavy'])
        self.assertEqual(both_tags['test_summary'],{'passed':2,'failed':0,'skipped':0,'filtered':5})

        # Cache invalidation when only `@test::tag` changes.
        main_cx=app/'src/main.cx'
        main_cx.write_text(main_cx.read_text().replace('@test::tag("fast", "core.v1")','@test::tag("gpu")',1))
        retagged=self.invoke('test','--tag','gpu','--manifest-path',app/'crux.toml','--offline')
        self.assertEqual([c['name'] for c in retagged['test_cases']],['alpha','heavy'])

        # Test-only flags rejected on other commands.
        for bad_args in (['build','--exclude','x'],['check','--tag','slow'],
                         ['build','--exclude-tag','slow'],['build','--test-jobs','2'],
                         ['run','--fail-fast']):
            bad=self.invoke(*bad_args,'--manifest-path',app/'crux.toml','--offline',expected=1)
            self.assertEqual(bad['diagnostics'][0]['code'],'PKG0001',bad)

    def limited_metadata(self,limit):
        env=dict(os.environ);env['CRUX_INTERNAL_METADATA_LIMIT']=str(limit)
        return env

    def test_symlinked_crux_finds_cruxc_beside_the_real_file(self):
        # crux started through a symlink in another directory looks for cruxc beside the
        # resolved executable (Windows: _get_pgmptr is the link path; old: PKG0002 cruxc missing).
        project=self.new('symlinked-crux')
        links=self.root/'symlinked-crux-bin'
        links.mkdir()
        link=links/TOOL.name
        try:
            os.symlink(TOOL,link)
        except OSError as error:
            self.skipTest('cannot create a symlink here: %s'%error)
        manifest=project/'crux.toml'
        built=self.invoke('build','--manifest-path',manifest,'--offline',tool=link)
        self.assertEqual(built['status'],'success',built)
        # The no-op check in crux (D70) names cruxc by its resolved file too: a hit.
        again=self.invoke('build','--manifest-path',manifest,'--offline',tool=link)
        self.assertTrue(any(p['name']=='input_manifest' and p.get('cache_hit') for p in again['phases']),again['phases'])

    def test_jobs_takes_a_positive_decimal_count(self):
        # D56: `-j 0` and non-digits are refused by crux itself (PKG0001) before cruxc starts;
        # a positive count builds.
        project=self.new('jobs-arg')
        manifest=project/'crux.toml'
        for value in ('0','x','-1','1.5','2x',' 2'):
            with self.subTest(value=value):
                failed=self.invoke('build','--manifest-path',manifest,'--offline','-j',value,expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
                self.assertEqual(failed['diagnostics'][0]['message'],'-j takes a positive decimal thread count')
                self.assertNotIn('compiler',failed,failed)
        self.invoke('build','--manifest-path',manifest,'--offline','-j','2')

    def test_cache_dir_option_env_and_windows_long_path_manifest(self):
        # V-007: `--cache-dir PATH` and `CRUX_CACHE_DIR` move `.crux/compiler` out of the
        # package tree (avoiding long worktree paths); Windows binaries embed `longPathAware`.
        project=self.new('cache-dir-v007')
        manifest=project/'crux.toml'
        custom=self.root/'ext-cache-flag'
        built=self.invoke('build','--manifest-path',manifest,'--cache-dir',custom,'--offline')
        self.assertEqual(built['status'],'success',built)
        self.assertTrue((custom/'objects').is_dir(),list(custom.rglob('*')))
        self.assertFalse((project/'.crux/compiler').exists())
        tested=self.invoke('test','--manifest-path',manifest,'--cache-dir',custom,'--offline')
        self.assertEqual(tested['status'],'success',tested)
        self.assertFalse((project/'.crux/compiler').exists())

        env_cache=self.root/'ext-cache-env'
        env=dict(os.environ,CRUX_CACHE_DIR=str(env_cache))
        built_env=self.invoke('build','--manifest-path',manifest,'--offline',env=env)
        self.assertEqual(built_env['status'],'success',built_env)
        self.assertTrue((env_cache/'objects').is_dir(),list(env_cache.rglob('*')))

        override=self.root/'ext-cache-override'
        built_ovr=self.invoke('build','--manifest-path',manifest,'--cache-dir',override,'--offline',env=env)
        self.assertEqual(built_ovr['status'],'success',built_ovr)
        self.assertTrue((override/'objects').is_dir())

        bad=self.invoke('plan','--manifest-path',manifest,'--cache-dir',custom,expected=1)
        self.assertEqual(bad['diagnostics'][0]['code'],'PKG0001',bad)

        if os.name=='nt':
            for exe in (TOOL,COMPILER):
                self.assertIn(b'longPathAware',exe.read_bytes(),exe)

    def test_metadata_bound_holds_on_read_and_write(self):
        # Manifest, lock and compiler source plan share one metadata bound (256 MiB; lowered here by
        # the test-only override). crux writes the lock and plan itself, so it checks them before
        # writing: it never writes metadata the next run would refuse.
        padded=self.new('metadata-read')
        manifest=padded/'crux.toml'
        # Padded so the manifest is the largest of manifest, lock and plan: its bound decides.
        manifest.write_bytes(manifest.read_bytes()+b'#'*4096+b'\n')
        size=len(manifest.read_bytes())
        self.invoke('check','--manifest-path',manifest,'--offline',env=self.limited_metadata(size))
        failed=self.invoke('check','--manifest-path',manifest,'--offline',expected=1,env=self.limited_metadata(size-1))
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        self.assertIn('%d-byte metadata limit'%(size-1),failed['diagnostics'][0]['message'])
        # A dependency grows manifest and lock past a bound both current files fit: refused
        # before either is written.
        app=self.new('metadata-app')
        library=self.new('metadata-lib',True)
        manifest=app/'crux.toml'
        current=max(len(manifest.read_bytes()),len((app/'crux.lock').read_bytes()))
        before=self.snapshot(app)
        failed=self.invoke('add','metadata_lib','--path',library,'--manifest-path',manifest,'--offline',
                           expected=1,env=self.limited_metadata(current))
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        self.assertIn('nothing was written',failed['diagnostics'][0]['message'])
        self.assertEqual(self.snapshot(app),before)
        # With the dependency added, the source plan (absolute package roots) outgrows a bound the
        # manifest and lock fit: refused before cruxc is started.
        self.invoke('add','metadata_lib','--path',library,'--manifest-path',manifest,'--offline')
        fitted=max(len(manifest.read_bytes()),len((app/'crux.lock').read_bytes()))
        failed=self.invoke('check','--manifest-path',manifest,'--offline','--locked',expected=1,
                           env=self.limited_metadata(fitted))
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        self.assertIn('compiler source plan',failed['diagnostics'][0]['message'])

    def test_failed_metadata_write_leaves_the_pair_intact(self):
        # add stages lock and manifest beside their targets and renames only after both writes
        # succeed. A directory squatting on the manifest's staging name makes the second write
        # fail: neither file may change and the lock's staged copy must be gone.
        app=self.new('atomic-app')
        library=self.new('atomic-lib',True)
        blocker=app/'crux.toml.staged'
        blocker.mkdir()
        before=self.snapshot(app)
        self.invoke('add','atomic_lib','--path',library,'--manifest-path',app/'crux.toml','--offline',expected=1)
        self.assertEqual(self.snapshot(app),before)
        self.assertFalse((app/'crux.lock.staged').exists())
        self.assertTrue(blocker.is_dir())
        blocker.rmdir()
        self.invoke('add','atomic_lib','--path',library,'--manifest-path',app/'crux.toml','--offline')
        self.assertIn('atomic_lib',(app/'crux.toml').read_text())
        self.assertIn('atomic-lib',(app/'crux.lock').read_text())
        self.assertEqual(sorted(p.name for p in app.glob('*.staged')),[])

    def test_staging_links_are_never_followed(self):
        # A link planted on the staging name must be replaced, never written through: the victim
        # stays unchanged, the manifest stays a regular file, and the lock keeps its permissions.
        check_modes=self.keeps_posix_modes()
        for kind in ('symlink','hardlink'):
            with self.subTest(kind=kind):
                app=self.new('link-%s-app'%kind)
                library=self.new('link-%s-lib'%kind,True)
                victim=self.root/('victim-%s.txt'%kind)
                victim.write_bytes(b'victim\n')
                staged=app/'crux.toml.staged'
                try:
                    (os.symlink if kind=='symlink' else os.link)(victim,staged)
                except (OSError,NotImplementedError) as error:
                    self.skipTest('cannot create a %s here: %s'%(kind,error))
                if check_modes:
                    os.chmod(app/'crux.lock',0o600)
                self.invoke('add','link_%s_lib'%kind,'--path',library,'--manifest-path',app/'crux.toml','--offline')
                self.assertEqual(victim.read_bytes(),b'victim\n')
                self.assertEqual(os.stat(victim).st_nlink,1)
                manifest=app/'crux.toml'
                self.assertFalse(manifest.is_symlink())
                self.assertEqual(os.stat(manifest).st_nlink,1)
                self.assertIn('link_%s_lib'%kind,manifest.read_text())
                self.assertFalse(os.path.lexists(staged))
                if check_modes:
                    self.assertEqual(os.stat(app/'crux.lock').st_mode&0o777,0o600)

    def test_build_tree_links_are_refused(self):
        # A checkout may ship `.crux` (or its build / compiler directory) as a link: crux build
        # refuses it before cruxc runs and the link target stays unchanged. Windows plants both a
        # junction (always allowed) and a directory symlink (when the privilege is held).
        def plant(link,target,kind):
            if kind=='junction':
                subprocess.run(['cmd','/d','/c','mklink','/J',str(link),str(target)],check=True,capture_output=True)
                return
            try:
                os.symlink(target,link,target_is_directory=True)
            except OSError as error:
                if os.name!='nt':
                    raise
                self.skipTest('no symlink privilege: %s'%error)
        def files(root):
            return {p.relative_to(root).as_posix():p.read_bytes() for p in root.rglob('*') if p.is_file()}
        kinds=('junction','symlink') if os.name=='nt' else ('symlink',)
        for at,kind in [(at,kind) for at in ('.crux','.crux/build','.crux/build/dev','.crux/compiler') for kind in kinds]:
            with self.subTest(link=at,kind=kind):
                name='links-'+at.replace('/','-').strip('.-')+'-'+kind
                app=self.new(name)
                self.invoke('build','--manifest-path',app/'crux.toml','--offline')
                victim=self.root/(name+'-victim')
                for rel in ('s','dev/s','build/dev/s','compiler/cache/s','cache/s'):
                    (victim/rel).parent.mkdir(parents=True,exist_ok=True)
                    (victim/rel).write_bytes(b'victim '+rel.encode())
                shutil.rmtree(app/at)
                plant(app/at,victim,kind)
                before=files(victim)
                failed=self.invoke('build','--manifest-path',app/'crux.toml','--offline',expected=1)
                self.assertEqual(files(victim),before)
                self.assertIn('symbolic link or junction',failed['diagnostics'][0]['message'])

    @unittest.skipUnless(os.name=='nt','an open handle blocks a rename only on Windows')
    def test_failed_manifest_publish_names_the_replaced_lock(self):
        # The lock publishes first; when the manifest rename then fails, the error says the lock
        # was replaced and how to repair it.
        app=self.new('publish-app')
        library=self.new('publish-lib',True)
        manifest=app/'crux.toml'
        before=manifest.read_bytes()
        with open(manifest,'rb'):
            failed=self.invoke('add','publish_lib','--path',library,'--manifest-path',manifest,'--offline',expected=1)
        message=failed['diagnostics'][0]['message']
        self.assertIn('already replaced: '+str(app/'crux.lock'),message)
        self.assertIn('crux fetch',message)
        self.assertEqual(manifest.read_bytes(),before)
        self.assertFalse((app/'crux.toml.staged').exists())
        self.invoke('fetch','--manifest-path',manifest,'--offline')
        self.assertNotIn('publish-lib',(app/'crux.lock').read_text())

    def test_panic_trace_symbolized(self):
        # H1.6 slice 6a (D85, D86): a nested panic prints a build id + raw frames; `crux run`
        # symbolizes them, and `crux symbolize <exe> <log>` does the same for a saved log.
        app=self.new('trace-app')
        (app/'src/main.cx').write_text('module main;\nfn inner(i:usize):i32{\nlet a:u8[2]=[1,2];\nreturn a[i] as i32;}\n'
                                       'fn outer(i:usize):i32{\nreturn inner(i)+1;}\nfn main():i32{\nreturn outer(2);}\n')
        panic_code=3  # a panic leaves through _exit(3) on every host (runtime/panic.c crux_panic_exit)
        report=self.invoke('run','--manifest-path',app/'crux.toml','--offline',expected=panic_code)
        stderr=report['program_stderr']
        self.assertTrue(stderr.startswith('main.cx:4:8: P0006'),stderr)
        self.assertRegex(stderr,r'crux-trace build-id=[0-9a-f]{16,}\r?\n')
        # H1.6b (D523): the remapped path as the panic line prints it, never the build's cwd;
        # each trace restarts at #0 and stops after the Crux main (no CRT / libc frames).
        self.assertRegex(stderr,r'  #0 (main::)?inner at main\.cx:4:',stderr)
        self.assertRegex(stderr,r'  #1 (main::)?outer at main\.cx:6:',stderr)
        self.assertRegex(stderr,r'  #2 (main::)?main at main\.cx:8:',stderr)
        self.assertNotRegex(stderr,r'  #3 ',stderr)
        self.assertNotIn('crux-frame 0 ',stderr)
        executable=self.root/('trace.exe' if os.name=='nt' else 'trace')
        self.invoke('build','--manifest-path',app/'crux.toml','--offline','-o',executable)
        raw=subprocess.run([str(executable)],capture_output=True,text=True,timeout=10*SLOW)
        self.assertRegex(raw.stderr,r'crux-frame 0 0x[0-9a-f]+')
        log=self.root/'trace.log'
        log.write_text(raw.stderr)
        symbolized=subprocess.run([str(TOOL),'symbolize',str(executable),str(log)],capture_output=True,text=True,timeout=30*SLOW)
        self.assertEqual(symbolized.returncode,0,symbolized.stderr)
        self.assertRegex(symbolized.stdout,r'  #1 (main::)?outer at .*main\.cx:6')
        # Without a trace the log passes through unchanged; a bad command line is a usage error.
        plain=subprocess.run([str(TOOL),'symbolize',str(executable)],input='hello\n',capture_output=True,text=True,timeout=30*SLOW)
        self.assertEqual((plain.returncode,plain.stdout),(0,'hello\n'))
        self.assertEqual(subprocess.run([str(TOOL),'symbolize'],capture_output=True).returncode,2)
        def symbolize(exe,data):
            return subprocess.run([str(TOOL),'symbolize',str(exe)],input=data,capture_output=True,timeout=30*SLOW)
        # Only frame lines change: CRLF and other lines pass through byte for byte.
        frame=re.search(r'crux-frame 0 0x[0-9a-f]+',raw.stderr).group(0)
        crlf=symbolize(executable,('a\r\n'+frame+'\r\nb\r\n').encode())
        self.assertRegex(crlf.stdout,rb'^a\r\n  #0 (main::)?inner at main\.cx:4:\d+\r\nb\r\n$')
        # Bounds (D524): over 256 frames -> the rest raw + warning; a log over 64 MiB is refused.
        many=symbolize(executable,((frame+'\n')*300).encode())
        self.assertEqual(many.returncode,0)
        self.assertIn(b'over 256 frames',many.stderr)
        self.assertEqual(many.stdout.count(b'crux-frame 0 '),44)
        big_log=self.root/'big.log'
        big_log.write_bytes(b'x'*(64*1024*1024+1))
        big=subprocess.run([str(TOOL),'symbolize',str(executable),str(big_log)],capture_output=True,timeout=30*SLOW)
        self.assertEqual(big.returncode,1)
        self.assertIn(b'log over 64 MiB',big.stderr)
        # A --release build has no debug info by default: raw frames + why (D520).
        report=self.invoke('run','--manifest-path',app/'crux.toml','--offline','--release',expected=panic_code)
        self.assertIn('crux-frame 0 ',report['program_stderr'])
        self.assertIn('no debug info in',report['program_stderr'])
        self.assertIn('(build with --debug)',report['program_stderr'])
        # A trace from another build is not symbolized against this one (D525).
        release=self.root/('trace-release.exe' if os.name=='nt' else 'trace-release')
        self.invoke('build','--manifest-path',app/'crux.toml','--offline','--release','-o',release)
        mismatch=symbolize(release,raw.stderr.encode())
        self.assertEqual((mismatch.returncode,mismatch.stdout),(0,raw.stderr.encode()))
        self.assertIn(b'build id mismatch',mismatch.stderr)

    @unittest.skipUnless(sys.platform.startswith('linux'),'fake symbolizers are #! scripts')
    def test_symbolize_bounds_with_fake_symbolizer(self):
        # H1.6c (D524, D528): the bounds a real llvm-symbolizer never reaches, through the
        # test-only CRUX_INTERNAL_SYMBOLIZER override. Each leaves the log raw (or capped) + warns.
        app=self.new('bounds-app')
        (app/'src/main.cx').write_text('module main;\nfn inner(i:usize):i32{\nlet a:u8[2]=[1,2];\nreturn a[i] as i32;}\nfn main():i32{\nreturn inner(2);}\n')
        executable=self.root/'bounds'
        self.invoke('build','--manifest-path',app/'crux.toml','--offline','-o',executable)
        log=subprocess.run([str(executable)],capture_output=True,timeout=10*SLOW).stderr
        self.assertIn(b'crux-frame 0 ',log)
        def fake(name,body,timeout_ms=None):
            script=self.root/name
            script.write_text('#!/bin/sh\n'+body+'\n')
            script.chmod(0o755)
            env=dict(os.environ,CRUX_INTERNAL_SYMBOLIZER=str(script))
            if timeout_ms is not None:
                env['CRUX_INTERNAL_SYMBOLIZER_TIMEOUT_MS']=str(timeout_ms)
            start=time.monotonic()
            run=subprocess.run([str(TOOL),'symbolize',str(executable)],input=log,capture_output=True,env=env,timeout=30*SLOW)
            self.assertEqual(run.returncode,0,run.stderr)
            return run,time.monotonic()-start
        # Over 1 MiB of symbolizer output: raw + warning.
        chatty,_=fake('chatty.sh',"head -c 2000000 /dev/zero | tr '\\0' x")
        self.assertEqual(chatty.stdout,log)
        self.assertIn(b'output over 1 MiB',chatty.stderr)
        # A hanging symbolizer is killed at the (lowered) wall-time bound: raw + warning.
        hung,seconds=fake('hang.sh','exec sleep 60',timeout_ms=500)
        self.assertEqual(hung.stdout,log)
        self.assertIn(b'timed out after 500 ms',hung.stderr) # not "after 0 s"
        self.assertLess(seconds,20)
        # A 0 override clamps to 1 ms, never "no timeout" (D529): still killed, not a 60 s hang.
        hung0,seconds=fake('hang0.sh','exec sleep 60',timeout_ms=0)
        self.assertEqual(hung0.stdout,log)
        self.assertIn(b'timed out after 1 ms',hung0.stderr)
        self.assertLess(seconds,20)
        # Non-whole seconds stay in ms, never truncated to "1 s".
        hung15,seconds=fake('hang15.sh','exec sleep 60',timeout_ms=1500)
        self.assertIn(b'timed out after 1500 ms',hung15.stderr)
        self.assertLess(seconds,20)
        # A failing symbolizer: raw + warning.
        failed,_=fake('fail.sh','exit 3')
        self.assertEqual(failed.stdout,log)
        self.assertIn(b'llvm-symbolizer failed',failed.stderr)
        # Over 64 inlined entries for one address: the first 64 print.
        inlined,_=fake('inlined.sh',"i=0; while [ $i -lt 100 ]; do printf 'f%d\\nmain.cx:1:1\\n' $i; i=$((i+1)); done; echo")
        self.assertEqual(inlined.stdout.count(b'  #'),64,inlined.stdout)
        # An image over 1 GiB is not read (sparse file): raw + warning.
        big=self.root/'big-image'
        with open(big,'wb') as handle:
            handle.truncate(1024*1024*1024+1)
        image=subprocess.run([str(TOOL),'symbolize',str(big)],input=log,capture_output=True,timeout=30*SLOW)
        self.assertEqual((image.returncode,image.stdout),(0,log))
        self.assertIn(b'cannot read',image.stderr)

    def test_dependency_panic_paths_name_the_package(self):
        # A panic inside a dependency prints `<package>/<path>`: the name, `name@version` when two
        # packages share a name, and never the absolute directory the build ran in.
        app=self.new('panic-app')
        (self.root/'one').mkdir()
        (self.root/'two').mkdir()
        first=self.new('one/shared',True)
        second=self.new('two/shared',True)
        manifest=second/'crux.toml'
        manifest.write_text(manifest.read_text().replace("version = '0.1.0'","version = '0.2.0'"))
        self.assertIn('0.2.0',manifest.read_text())
        body='module lib; pub fn cell(i:usize):i32{\nlet a:u8[2]=[1,2];\nreturn a[i] as i32;}'
        for library in (first,second):
            (library/'src/lib.cx').write_text(body)
        self.invoke('add','first','--path',first,'--manifest-path',app/'crux.toml','--offline')
        self.invoke('add','second','--path',second,'--manifest-path',app/'crux.toml','--offline')
        executable=self.root/('panic.exe' if os.name=='nt' else 'panic')
        for alias,label in (('first','shared@0.1.0'),('second','shared@0.2.0')):
            with self.subTest(alias=alias):
                (app/'src/main.cx').write_text(f'module main; import first; import second; fn main():i32{{return {alias}::cell(2);}}')
                self.invoke('build','--manifest-path',app/'crux.toml','--offline','-o',executable)
                run=subprocess.run([str(executable)],capture_output=True,text=True,timeout=10*SLOW)
                self.assertNotEqual(run.returncode,0)
                self.assertEqual(run.stderr.splitlines()[0],f'{label}/lib.cx:3:8: P0006: index out of bounds')
                binary=executable.read_bytes()
                for spelling in {str(self.root),self.root.as_posix()}:
                    self.assertNotIn(spelling.encode(),binary)
        # One dependency: its plain name.
        solo=self.new('solo-app')
        self.invoke('add','first','--path',first,'--manifest-path',solo/'crux.toml','--offline')
        (solo/'src/main.cx').write_text('module main; import first; fn main():i32{return first::cell(2);}')
        self.invoke('build','--manifest-path',solo/'crux.toml','--offline','-o',executable)
        run=subprocess.run([str(executable)],capture_output=True,text=True,timeout=10*SLOW)
        self.assertEqual(run.stderr.splitlines()[0],'shared/lib.cx:3:8: P0006: index out of bounds')

    def test_symbol_imports_across_package_aliases(self):
        app=self.new('import-app')
        library=self.new('import-library',True)
        self.invoke('add','first','--path',library,'--manifest-path',app/'crux.toml')
        self.invoke('add','second','--path',library,'--manifest-path',app/'crux.toml')
        (library/'src/lib.cx').write_text('module lib; pub struct Value{pub n:i32;} pub fn take(v:Value):i32{return v.n;} pub const count:i32=42;')
        (library/'src/other.cx').write_text('module other; pub fn extra():i32{return 0;}')
        (app/'src/main.cx').write_text('module main; import first::Value; import second::lib::take; import first::count as answer; import first::other::extra; fn main():i32{let v:Value={n:answer};if(take(v)==42){return extra();}return 1;}')
        locked=(app/'crux.lock').read_bytes()
        for mode in ([],['--release']):
            self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked',*mode)
        self.assertEqual((app/'crux.lock').read_bytes(),locked)
        before=self.snapshot(app)
        self.invoke('check','--manifest-path',app/'crux.toml','--offline','--locked')
        self.assertEqual(self.snapshot(app),before)

    def test_diagnostics_spell_packages_by_name(self):
        # D237: compiler names carry `p_<hash>` package identities; diagnostics (text and JSON)
        # spell a dependency by its package name and the entry package not at all.
        app=self.new('spell-app')
        library=self.new('spell-lib',True)
        self.invoke('add','dep','--path',library,'--manifest-path',app/'crux.toml','--offline')
        (library/'src/lib.cx').write_text('module lib; pub struct Point{pub x:i32;} pub fn origin():Point{return Point{x:0};} struct Hidden{h:i32;}')
        cases=(('let p:i32=dep::origin();','expected i32, found spell-lib::lib::Point'),
               ('let p:dep::Hidden=dep::origin();',"type 'dep::Hidden' is private to module spell-lib::lib"),
               ('let q:Mine=1;','expected main::Mine, found i32'))
        for body,message in cases:
            with self.subTest(body=body):
                (app/'src/main.cx').write_text('module main; import dep; struct Mine{m:i32;} fn main():i32{'+body+' return 0;}')
                report=self.invoke('check','--manifest-path',app/'crux.toml','--offline','--locked',expected=1)
                # Temporary paths may hold `p_`; an identity is `p_` + 32 hex digits.
                self.assertNotRegex(report['compiler_report_json'],'p_[0-9a-f]{32}')
                compiler=json.loads(report['compiler_report_json'])
                self.assertEqual([d['message'] for d in compiler['diagnostics']],[message])
                text=subprocess.run([str(TOOL),'check','--manifest-path',str(app/'crux.toml'),'--offline','--locked'],
                                    cwd=self.root,capture_output=True,text=True,timeout=45*SLOW)
                self.assertEqual(text.returncode,1)
                self.assertIn('error E0','\n'+text.stdout+text.stderr)
                self.assertIn(': '+message+'\n',text.stdout+text.stderr)
                self.assertNotRegex(text.stdout+text.stderr,'p_[0-9a-f]{32}')

    def test_missing_symbol_import_does_not_acquire_dependency(self):
        app=self.new('import-app')
        (app/'src/main.cx').write_text('module main; import std::collection::Array; fn main(){}')
        before=self.snapshot(app)
        report=self.invoke('check','--manifest-path',app/'crux.toml','--offline','--locked',expected=1)
        compiler=json.loads(report['compiler_report_json'])
        self.assertEqual(compiler['diagnostics'][0]['code'],'E0110')
        self.assertEqual(self.snapshot(app),before)

    def test_borrow_work_scale(self):
        # Borrow stopgap S2 (D53): crux check/build pass --borrow-work-scale to cruxc, refuse a bad
        # value themselves (PKG0001), and the value joins the in-process no-op check (D70): a
        # build accepted with the budget lifted does not make a later default build a hit.
        # The over-budget body keeps 820 borrowers live across 820 branches (budget fixture live
        # borrowers: units quadratic in n): ~6.2M units, just over the 5.2M floor (D52), ~2 s
        # Debug lifted. R4a.4 result summaries made the old 2^16-position fixture fit; sp3 made
        # the 260 nested borrows that replaced it fit (prune walks death lists).
        app=self.new('borrow-budget')
        manifest=app/'crux.toml'
        n=820
        (app/'src/main.cx').write_text('module main; fn g(c: bool) { var a: i32 = 0; '
                                       +''.join(f'let b{i}: &i32 = &a; ' for i in range(n))+'if (c) { } '*n
                                       +''.join(f'discard b{i}; ' for i in range(n))+'} fn main(): i32 { return 0; }')
        for value in ('x','-1','1.5'):
            with self.subTest(value=value):
                failed=self.invoke('check','--manifest-path',manifest,'--offline','--borrow-work-scale',value,expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
                self.assertNotIn('compiler',failed,failed)
        def codes(report):
            return [d['code'] for d in json.loads(report['compiler_report_json'])['diagnostics']]
        self.assertEqual(codes(self.invoke('check','--manifest-path',manifest,'--offline',expected=1)),['E0002'])
        self.invoke('check','--manifest-path',manifest,'--offline','--borrow-work-scale','0')
        self.invoke('build','--manifest-path',manifest,'--offline','--borrow-work-scale','0')
        hit=self.invoke('build','--manifest-path',manifest,'--offline','--borrow-work-scale','0')
        self.assertIn('input_manifest',[phase['name'] for phase in hit['phases']],hit['phases'])
        self.assertEqual(codes(self.invoke('build','--manifest-path',manifest,'--offline',expected=1)),['E0002'])

    def test_error_limit_and_large_compiler_reports(self):
        # --error-limit reaches the compiler, and its report is captured whole: 15000 diagnostics
        # are over the old 4 MiB capture cap that cut the envelope mid-string.
        app=self.new('errors-app')
        (app/'src/main.cx').write_text('module main; fn main(){'+'let = 1;'*15000+'}')
        def codes(*options):
            report=self.invoke('check','--manifest-path',app/'crux.toml','--offline',*options,expected=1)
            self.assertFalse(report['compiler_output_truncated'],report.keys())
            return report['compiler_report_json'],[d['code'] for d in json.loads(report['compiler_report_json'])['diagnostics']]
        self.assertEqual(codes()[1].count('E0003'),32)
        self.assertEqual(codes('--error-limit','3')[1].count('E0003'),3)
        text,unlimited=codes('--error-limit','0')
        self.assertEqual(unlimited.count('E0003'),15000)
        self.assertGreater(len(text),4<<20)
        bad=self.invoke('check','--manifest-path',app/'crux.toml','--offline','--error-limit','many',expected=1)
        self.assertEqual(bad['diagnostics'][0]['code'],'PKG0001')

    def test_target_cross_check_uses_configured_profile(self):
        app=self.new('target-check')
        (app/'src/main.cx').write_text('''module main;
            @target::arch("x86_64") fn choose(value:i32){}
            @target::arch("aarch64") fn choose(value:bool){}
            fn check(){choose(true);}''')
        before=self.snapshot(app)
        report=self.invoke('check','--manifest-path',app/'crux.toml','--offline','--locked','--target','macos-arm64')
        self.assertEqual(report['target_model']['os'],'macos')
        self.assertEqual(report['target_model']['arch'],'aarch64')
        self.assertEqual(json.loads(report['compiler_report_json'])['target'],'macos-arm64')
        self.assertEqual(self.snapshot(app),before)
        caps=self.invoke('capabilities','--target','linux-arm64')
        self.assertEqual(caps['target_model']['os'],'linux');self.assertTrue(caps['cross_target_checking'])

    def test_target_dependency_filtering_precedes_import_resolution(self):
        app=self.new('target-app');library=self.new('target-library',True)
        self.invoke('add','library','--path',library,'--manifest-path',app/'crux.toml')
        (library/'src/lib.cx').write_text('''module lib;
            @target::os("windows") import unavailable::windows_sdk;
            @target::family("posix") pub struct Value{pub n:bool;}
            @target::os("windows") pub struct Value{pub n:i32;}''')
        (app/'src/main.cx').write_text('module main;import library::Value;fn check(){let value:Value={n:true};}')
        before=self.snapshot(app)
        for target in ('linux-x64','macos-arm64'):
            self.invoke('check','--manifest-path',app/'crux.toml','--offline','--locked','--target',target)
        self.assertEqual(self.snapshot(app),before)

    def test_target_nonhost_build_does_not_execute_host_backend(self):
        app=self.new('target-app')
        before=self.snapshot(app)
        failed=self.invoke('build','--manifest-path',app/'crux.toml','--target','macos-arm64',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0901')
        self.assertNotIn('compiler_report_json',failed)
        self.assertEqual(self.snapshot(app),before)

    def test_check_and_fetch_do_not_execute_or_mutate_sources(self):
        app=self.new('app')
        before=self.snapshot(app)
        self.invoke('check','--manifest-path',app/'crux.toml','--offline','--locked')
        self.assertEqual(self.snapshot(app),before)
        tools=self.root/'without compiler'
        tools.mkdir()
        copied=tools/TOOL.name
        shutil.copyfile(TOOL,copied)
        copied.chmod(copied.stat().st_mode|0o111)
        (app/'src/main.cx').write_text('this is deliberately invalid language source')
        self.invoke('fetch','--manifest-path',app/'crux.toml','--offline',tool=copied)
        missing=self.invoke('build','--manifest-path',app/'crux.toml','--offline',tool=copied,expected=1)
        self.assertIn('cruxc is missing',missing['diagnostics'][0]['message'])

    def test_locked_failures_and_alias_validation(self):
        app=self.new('app')
        library=self.new('common',True)
        before=self.snapshot(app)
        self.invoke('add','bad-alias','--path',library,'--manifest-path',app/'crux.toml',expected=1)
        self.assertEqual(self.snapshot(app),before)
        self.invoke('add','common','--path',library,'--manifest-path',app/'crux.toml','--locked',expected=1)
        self.assertEqual(self.snapshot(app),before)
        (app/'crux.lock').unlink()
        before=self.snapshot(app)
        self.invoke('build','--manifest-path',app/'crux.toml','--locked','--offline',expected=1)
        self.assertEqual(self.snapshot(app),before)

    def test_std_dependency_alias_reserved(self):
        app = self.new('app')
        library = self.new('common', True)
        manifest = app / 'crux.toml'
        before = self.snapshot(app)
        rejected = self.invoke('add', 'std', '--path', library, '--manifest-path', manifest,
                               '--offline', expected=1)
        self.assertEqual(rejected['diagnostics'][0]['code'], 'PKG0004', rejected)
        self.assertIn("'std' is reserved", rejected['diagnostics'][0]['message'])
        self.assertEqual(self.snapshot(app), before)
        # The reserved component is exact. A valid alias still resolves the package.
        self.invoke('add', 'stdlib', '--path', library, '--manifest-path', manifest, '--offline')
        (app / 'src/main.cx').write_text(
            'module main; import stdlib; fn main(): i32 { return stdlib::value(); }')
        self.invoke('check', '--manifest-path', manifest, '--offline')

    def test_std_manifest_alias_reserved(self):
        app = self.new('app')
        self.new('common', True)
        manifest = app / 'crux.toml'
        manifest.write_text('[package]\nname = "app"\nversion = "0.1.0"\n'
                            '[dependencies]\nstd = { path = "../common" }\n')
        before = self.snapshot(app)
        rejected = self.invoke('fetch', '--manifest-path', manifest, '--offline', expected=1)
        self.assertEqual(rejected['diagnostics'][0]['code'], 'PKG0004', rejected)
        self.assertIn("'std' is reserved", rejected['diagnostics'][0]['message'])
        self.assertEqual(self.snapshot(app), before)

    def test_std_package_does_not_create_reserved_test_alias(self):
        package = self.library_fixture()
        manifest = package / 'crux.toml'
        manifest.write_text(manifest.read_text().replace('name = "shapes"', 'name = "std"'))
        # Tests must still compile with the real std and no synthetic std dependency.
        (package / 'tests/smoke.cx').write_text(
            'module smoke; import std::memory; fn main(): i32 {'
            ' if (memory::size_of<i32>() == 4) { return 0; } return 1; }')
        report = self.invoke('test', '--manifest-path', manifest, '--offline')
        self.assertEqual([(t['path'], t['exit_code']) for t in report['tests']], [('tests/smoke.cx', 0)])

    def test_lock_entries_validated_before_loading(self):
        # Audit #13 (2026-11-16 project audit, D-C1): every lock entry is checked and reached
        # from the root before any package loads; a package opens only at a path its declaring
        # manifest names. The decoy's manifest is invalid: reading it would fail differently.
        app=self.new('app')
        library=self.new('common',True)
        self.invoke('add','common','--path',library,'--manifest-path',app/'crux.toml','--offline')
        decoy=self.root/'decoy'
        decoy.mkdir()
        (decoy/'crux.toml').write_text('[package]\nname = 1\n')
        original=(app/'crux.lock').read_text()
        common=next(p for p in tomllib.loads(original)['packages'] if p['name']=='common')
        cid,cdecl=common['id'],common['declaration']
        def path_line(text,value):
            return re.sub(r"(\[\[packages\]\]\ndeclaration = '"+cdecl+r"'\nid = '"+cid+r"'\nname = 'common'\npath = )'[^']*'",
                          lambda m: m.group(1)+value,text)
        extra="\n[[packages]]\ndeclaration = '0123456789abcdef'\nid = 'p_0123456789abcdef'\nname = 'decoy'\npath = '../decoy'\nsource = 'path'\nversion = '0.1.0'\n\n    [packages.dependencies]\n"
        cases=[
            ('unreachable entry',original+extra,'unreachable from its root: p_0123456789abcdef'),
            ('edge to missing id',original.replace("common = '"+cid+"'","common = 'p_00ff'"),'unavailable package identity: p_00ff'),
            ('malformed id',original.replace(cid,'p_NOT-HEX'),'invalid locked package identity: p_NOT-HEX'),
            ('malformed declaration digest',original.replace(cdecl,'zz'),'invalid locked declaration digest'),
            ('absolute path',path_line(original,"'"+decoy.resolve().as_posix()+"'"),'locked package paths must be relative'),
            ('NUL in path',path_line(original,'"a\\u0000b"'),'invalid locked package path'),
            # Reachable, well-formed, but not where `common`'s declaring manifest points: stale,
            # and the decoy is never opened.
            ('undeclared path',path_line(original,"'../decoy'"),'lockfile is stale'),
            # A name the OS cannot resolve (Windows: over MAX_PATH; Linux: ENAMETOOLONG, a
            # segment over NAME_MAX) is PKG0007, never an uncaught filesystem_error (HX1.7 L505).
            ('unresolvable name',path_line(original,"'../"+'x'*40000+"'"),'invalid locked package path'),
        ]
        if os.name=='nt':
            # Drive letters compare case-insensitively: `c:` is the project's own `C:` root, not
            # "another root" that only an absolute spelling can name.
            spelled=decoy.resolve().as_posix()
            folded=spelled[0].swapcase()+spelled[1:]
            cases+=[('drive letter case',path_line(original,"'"+folded+"'"),'locked package paths must be relative')]
        for name,text,message in cases:
            with self.subTest(name):
                self.assertNotEqual(text,original)
                (app/'crux.lock').write_text(text)
                before=self.snapshot(app)
                failed=self.invoke('build','--manifest-path',app/'crux.toml','--locked','--offline',expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0007',failed)
                self.assertIn(message,failed['diagnostics'][0]['message'],failed)
                self.assertEqual(self.snapshot(app),before)
        unc=None
        if os.name=='nt':
            spelled=str(app.resolve())
            unc=Path('\\\\localhost\\'+spelled[0]+'$'+spelled[2:])
        if unc is not None and (unc/'crux.toml').exists():
            # UNC root names compare with separators folded: `//LOCALHOST/C$` is the project's own
            # `\\localhost` root (opened through the admin share), so it must be written relative.
            other='//LOCALHOST/'+spelled[0]+'$'+decoy.resolve().as_posix()[2:]
            (app/'crux.lock').write_text(path_line(original,"'"+other+"'"))
            failed=self.invoke('build','--manifest-path',unc/'crux.toml','--locked','--offline',expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0007',failed)
            self.assertIn('locked package paths must be relative',failed['diagnostics'][0]['message'],failed)
        (app/'crux.lock').write_text(original)
        self.invoke('build','--manifest-path',app/'crux.toml','--locked','--offline')

    def test_malformed_toml_replay_is_a_named_diagnostic(self):
        # R6a BUG: `[[[` reached a toml++ internal assert (Windows Debug: modal dialog, hang;
        # Release: UB under __assume). Every seed in tests/fuzz/toml/ (truncated, `[[[`, deep
        # nesting, huge key, invalid UTF-8, NUL bytes) is PKG0001 as a manifest and as a lock,
        # never an assert / abort / timeout, and nothing in the project is written.
        seeds=sorted((Path(__file__).parent/'fuzz'/'toml').iterdir())
        self.assertGreaterEqual(len(seeds),10)
        app=self.new('app')
        self.invoke('build','--manifest-path',app/'crux.toml','--offline')
        good={name:(app/name).read_bytes() for name in ('crux.toml','crux.lock')}
        for seed in seeds:
            for target,args in (('crux.toml',()),('crux.lock',('--locked',))):
                with self.subTest(seed=seed.name,file=target):
                    (app/target).write_bytes(seed.read_bytes())
                    try:
                        before=self.snapshot(app)
                        failed=self.invoke('check','--manifest-path',app/'crux.toml','--offline',*args,expected=1,timeout=20)
                        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
                        self.assertIn('invalid TOML in',failed['diagnostics'][0]['message'],failed)
                        self.assertEqual(self.snapshot(app),before)
                    finally:
                        (app/target).write_bytes(good[target])
        self.invoke('build','--manifest-path',app/'crux.toml','--offline','--locked')

    def test_dependency_cycles_do_not_change_declarations(self):
        app=self.new('app')
        library=self.new('library',True)
        self.invoke('add','app','--path',app,'--manifest-path',library/'crux.toml')
        before=self.snapshot(app)
        failed=self.invoke('add','library','--path',library,'--manifest-path',app/'crux.toml',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0005')
        self.assertEqual(self.snapshot(app),before)

    def test_v16_root_alias_and_entry_submodule_share_identity(self):
        app=self.new('app')
        library=self.new('common',True)
        self.invoke('add','first','--path',library,'--manifest-path',app/'crux.toml')
        self.invoke('add','second','--path',library,'--manifest-path',app/'crux.toml')
        (library/'src/lib.cx').write_text('module lib; pub struct Value{pub n:i32;} pub fn make():Value{return {n:42};} pub fn take(v:Value):i32{return v.n;}')
        (app/'src/main.cx').write_text('module main; import first::lib as a; import second as b; fn main():i32{if(b::take(a::make())==42){return 0;}return 1;}')
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked')

    def test_v15_project_output_cannot_overwrite_metadata(self):
        app=self.new('app')
        before=self.snapshot(app)
        failed=self.invoke('build','--manifest-path',app/'crux.toml','-o',app/'crux.toml',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003')
        self.assertEqual((app/'crux.toml').read_bytes(),before['crux.toml'][0])

    def test_project_tests_execute_separate_programs(self):
        app=self.new('app')
        library=self.new('common',True)
        self.invoke('add','common','--path',library,'--manifest-path',app/'crux.toml')
        (app/'tests').mkdir()
        (app/'tests/answer.cx').write_text('module answer; import common; fn main():i32{if(common::value()==42){return 0;}return 1;}')
        (app/'tests/empty.cx').write_text('module empty; fn main(){}')
        locked=(app/'crux.lock').read_bytes()
        for mode in ([],['--release']):
            report=self.invoke('test','--manifest-path',app/'crux.toml','--offline','--locked',*mode)
            self.assertEqual(len(report['tests']),2)
            self.assertEqual([test['output_truncated'] for test in report['tests']],[False,False])
        (app/'tests/answer.cx').write_text('module answer; fn main():i32{return 7;}')
        report=self.invoke('test','--manifest-path',app/'crux.toml','--offline','--locked',expected=7)
        self.assertEqual(report['tests'][0]['exit_code'],7)
        self.assertEqual(report['diagnostics'][0]['code'],'PKG0010')
        self.assertEqual((app/'crux.lock').read_bytes(),locked)

    def library_fixture(self):
        # tests/fixtures/lib_package: library `shapes` (entry src/lib.cx, no main) + tests/smoke.cx.
        package=self.root/'shapes'
        shutil.copytree(Path(__file__).resolve().parent/'fixtures'/'lib_package',package)
        return package

    def test_library_tests_import_the_package_by_name(self):
        # RF1.h F-001: tests/*.cx import the root library by package name (old: E0110 under src).
        package=self.library_fixture()
        report=self.invoke('test','--manifest-path',package/'crux.toml','--offline')
        self.assertEqual([(t['path'],t['exit_code']) for t in report['tests']],[('tests/smoke.cx',0)])
        # A wrong answer through the package import still fails the test.
        (package/'src/geometry.cx').write_text('module geometry; pub fn side(): i32 { return 6; }')
        failed=self.invoke('test','--manifest-path',package/'crux.toml','--offline',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0010')

    def test_cross_package_defaults_and_composite_constants(self):
        # RF2.d.1 (Rhift F-034, F-042): a downstream package's `Struct { .. }` stores the
        # library's enum field default with its tag (old code: tag -1, the release match took
        # the wrong arm), and composite constants re-exported by `pub import` (f32[4], f64[2],
        # nested arrays, structs, enums) are used by value. F-042 did not reproduce on the tip.
        package=self.library_fixture()
        (package/'src/lib.cx').write_text('module lib;\nimport geometry;\n'
            'pub import types::Format;\npub import types::ViewDesc;\npub import types::check;\n'
            'pub import types::CLEAR;\npub import types::PAIR;\npub import types::GRID;\n'
            'pub import types::ORIGIN;\npub import types::KIND;\n'
            'pub fn area(): i32 { return geometry::side() * geometry::side(); }\n')
        (package/'src/types.cx').write_text('module types;\n'
            'pub enum Format { unknown, rgba8, bgra8 }\npub struct P { pub x: f32; pub y: f32; }\n'
            'pub const CLEAR: f32[4] = [-1.0, -1.0, -1.0, -1.0];\npub const PAIR: f64[2] = [0.5, 2.5];\n'
            'pub const GRID: f32[2][2] = [[1.0, 2.0], [3.0, 4.0]];\n'
            'pub const ORIGIN: P = P { x: 1.5, y: -2.0 };\npub const KIND: Format = Format.bgra8;\n'
            'pub struct ViewDesc { pub format: Format = Format.rgba8; pub mip: u32 = 1;'
            ' pub clear: f32[4] = CLEAR; pub at: P = ORIGIN; }\n'
            'pub fn check(f: Format): i32 { return match f { .unknown => 1, .rgba8 => 2, .bgra8 => 3, }; }\n')
        (package/'tests/smoke.cx').write_text('module smoke;\nimport shapes;\nimport shapes::CLEAR;\n'
            'fn main(): i32 {\n    let d = shapes::ViewDesc { .. };\n    let e = shapes::ViewDesc { mip: 3, .. };\n'
            '    if (shapes::check(d.format) != 2 || shapes::check(e.format) != 2) { return 1; }\n'
            '    if (shapes::check(shapes::KIND) != 3) { return 2; }\n'
            '    let c = CLEAR;\n    let p = shapes::PAIR;\n    let g = shapes::GRID;\n    let o = shapes::ORIGIN;\n'
            '    if (c[3] != -1.0 || p[1] != 2.5 || g[1][0] != 3.0 || o.y != -2.0) { return 3; }\n'
            '    if (d.clear[0] != -1.0 || d.at.x != 1.5 || e.mip != 3) { return 4; }\n'
            '    return 0;\n}\n')
        for mode in ([],['--release']):
            report=self.invoke('test','--manifest-path',package/'crux.toml','--offline',*mode)
            self.assertEqual([(t['path'],t['exit_code']) for t in report['tests']],[('tests/smoke.cx',0)])

    def test_library_tests_import_a_hyphenated_package_by_alias(self):
        # RF1.h fix round: package `my-shapes` is imported as `my_shapes` (old: no alias, E0110).
        package=self.library_fixture()
        manifest=package/'crux.toml'
        manifest.write_text(manifest.read_text().replace('name = "shapes"','name = "my-shapes"'))
        (package/'tests/smoke.cx').write_text(
            'module smoke; import my_shapes; fn main(): i32 { if (my_shapes::area() == 49) { return 0; } return 1; }')
        report=self.invoke('test','--manifest-path',manifest,'--offline')
        self.assertEqual([(t['path'],t['exit_code']) for t in report['tests']],[('tests/smoke.cx',0)])

    def test_build_checks_a_library_package(self):
        # RF1.h F-002: `crux build` on a library (no main) checks it (old: E0107), links nothing.
        package=self.library_fixture()
        report=self.invoke('build','--manifest-path',package/'crux.toml','--offline')
        self.assertIn('compiler_check',[p['name'] for p in report['phases']])
        self.assertFalse((package/'.crux'/'build').exists())
        # A type error in the library still fails the build.
        (package/'src/geometry.cx').write_text('module geometry; pub fn side(): i32 { return true; }')
        self.invoke('build','--manifest-path',package/'crux.toml','--offline',expected=1)
        failed=self.invoke('build','--manifest-path',package/'crux.toml','--offline',
                           '-o',package/'out.exe',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001')

    def test_explicit_paths_and_inapplicable_options_do_not_mutate(self):
        app=self.new('app')
        before=self.snapshot(app)
        for args in (['--manifest-path',app/'missing.toml'],['--manifest-path',app/'crux.toml','--path','ignored']):
            self.invoke('build',*args,expected=1)
            self.assertEqual(self.snapshot(app),before)
        self.invoke('new',self.root/'bad name',expected=1)
        self.assertFalse((self.root/'bad name').exists())

    def test_build_timings_pass_through_to_the_compiler(self):
        app=self.new('app')
        timings=self.root/'out dir'/'timings.json'
        timings.parent.mkdir()
        for command in ('build','run'):
            self.invoke(command,'--manifest-path',app/'crux.toml','--offline','--timings',timings)
            data=json.loads(timings.read_text())
            self.assertEqual(data['schema_version'],'0.2')
            self.assertIn('counters',data)
            # P2 a0: a spawned cruxc (the build miss) reports the driver's work before the spawn
            # as stage `driver` and counts total_ms from the driver's start; the in-process
            # no-op hit (run) adds no stage, its total_ms still starts at the driver.
            if command=='build':
                self.assertGreater(data['milliseconds']['driver'],0)
                self.assertGreaterEqual(data['total_ms'],data['milliseconds']['driver'])
            else:
                self.assertEqual(set(data['milliseconds']),{'input_manifest'})
            self.assertGreaterEqual(data['untimed_ms'],0)
            timings.unlink()
        # Only build / run compile one program; other commands refuse the option.
        for command in ('check','test','fetch'):
            failed=self.invoke(command,'--manifest-path',app/'crux.toml','--offline','--timings',timings,expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
            self.assertFalse(timings.exists())

    def test_debug_levels_rebuild_and_reuse(self):
        """H1.3a: `--debug[=level]` reaches cruxc; each level change rebuilds every CGU and
        relinks (no stale reuse through the CGU cache or the input-manifest no-op), the same level
        again is a no-op hit. Windows: the PDB is published beside the exe, retired at none, and a
        deleted PDB relinks instead of hitting."""
        app=self.new('debug-levels')
        (app/'src/main.cx').write_text('module main; fn main():i32{let x:i32=7; return x-7;}')
        exe=app/'.crux/build/dev'/('debug-levels'+('.exe' if os.name=='nt' else ''))
        pdb=exe.with_suffix('.pdb')
        timings=self.root/'debug-timings.json'
        def build(*extra):
            timings.unlink(missing_ok=True)
            report=self.invoke('build','--manifest-path',app/'crux.toml','--offline','--timings',timings,*extra)
            hit=any(p['name']=='input_manifest' and p.get('cache_hit') for p in report['phases'])
            return hit,json.loads(timings.read_text())['counters']['cgus_built']
        seen={}
        for level in ('none','lines','full','none'):
            with self.subTest(level=level):
                hit,built=build(f'--debug={level}')
                # A level seen before may take its objects from the CGU store (keyed by level).
                self.assertFalse(hit,level)
                if level not in seen:
                    self.assertGreater(built,0,level)
                self.assertEqual(build(f'--debug={level}'),(True,0),level)
                if os.name=='nt':
                    self.assertEqual(pdb.is_file(),level!='none',level)
                data=exe.read_bytes()
                if level in seen:
                    self.assertEqual(data==seen['none'],level=='none')
                seen.setdefault(level,data)
        self.assertNotEqual(seen['none'],seen['full'])
        self.assertNotEqual(seen['lines'],seen['full'])
        # Bare --debug = full: the full executable's no-op record, a hit after one rebuild.
        self.assertFalse(build('--debug')[0])
        self.assertTrue(build('--debug')[0])
        if os.name!='nt':
            # Windows debug links are not byte-reproducible yet (the PDB records the staged exe
            # name; H1.4 byte-identical rebuild): ELF only.
            self.assertEqual(exe.read_bytes(),seen['full'])
        if os.name=='nt':
            pdb.unlink()
            hit,built=build('--debug')
            self.assertFalse(hit); self.assertEqual(built,0) # objects reused, relinked
            self.assertTrue(pdb.is_file())

    def test_field_default_edit_rebuilds_importers(self):
        """RF1.a: an importer copies a field default's folded value, so editing the default (or a
        private constant it uses) in the library rekeys the importer; removing it makes the
        `..` literal fail with E0103. Old: the importer's cached object kept the stale value."""
        app=self.new('field-defaults')
        exe=app/'.crux/build/dev'/('field-defaults'+('.exe' if os.name=='nt' else ''))
        (app/'src/main.cx').write_text('module main;\nimport cfg::Config;\n'
                                       'fn main(): i32 { let c = Config { id: 0, .. };'
                                       ' return c.width as i32; }\n')
        def library(base,default):
            (app/'src/cfg.cx').write_text('module cfg;\nconst BASE: u32 = '+base+';\n'
                                          'pub struct Config { pub width: u32'+default+'; pub id: u32; }\n')
        def build_and_run(expected=0):
            self.invoke('build','--manifest-path',app/'crux.toml','--offline',expected=expected)
            return subprocess.run([str(exe)]).returncode if expected==0 else None
        library('40',' = BASE + 2')
        self.assertEqual(build_and_run(),42)
        library('40',' = BASE + 3')
        self.assertEqual(build_and_run(),43)
        library('50',' = BASE + 3')
        self.assertEqual(build_and_run(),53)
        library('50','')
        build_and_run(expected=1)

    def test_package_build_keeps_std_names(self):
        """D782: a package build names shipped std modules as written (`std.collection`), not
        `std.std.collection`, so the std paths the compiler names match. Old: `String` (an
        ArrayList inside) stopped at E0416 / E0102 in std::collection / std::ops."""
        app=self.new('std-names')
        (app/'src/main.cx').write_text(
            'module main;\nimport std::string::String;\n\n'
            'fn main(): i32 {\n    var s = String.from("ab");\n    s.push_str("cde");\n'
            '    return s.view().byte_len() as i32;\n}\n')
        self.invoke('build','--manifest-path',app/'crux.toml','--offline')
        exe=app/'.crux/build/dev'/('std-names'+('.exe' if os.name=='nt' else ''))
        self.assertEqual(subprocess.run([str(exe)]).returncode,5)

    def test_link_libraries_manifest(self):
        """R6a.8 (D988): `[target.<alias>] libraries` links system libraries by bare name; the
        list keys the build (edit -> miss, revert -> hit) and the lock digest only of users; bad
        names / shapes are PKG0001 before cruxc starts, the value never echoed."""
        app=self.new('link-libs')
        manifest=app/'crux.toml'
        base=manifest.read_text()
        windows=os.name=='nt'
        alias='windows-x64' if windows else 'linux-x64'
        library='user32' if windows else 'm'
        # The twin: user32 `MessageBeep` (Windows) / libm `cos` (Linux, G4 leg), called through a
        # `@link::name` rename so the source spelling differs from the symbol.
        (app/'src/main.cx').write_text(
            'module main;\n@link::name("MessageBeep") extern C fn beep(kind: c_uint): c_int;\n'
            'fn main(): i32 { var a: c_int = 0; unsafe { a = beep(0xFFFFFFFF); }'
            ' if (a != 0) { return 7; } return 1; }\n' if windows else
            'module main;\n@link::name("cos") extern C fn cosine(x: f64): f64;\n'
            'fn main(): i32 { var a: f64 = 0.5; unsafe { a = cosine(a); }'
            ' if (a > 0.87 && a < 0.88) { return 7; } return 1; }\n')
        exe=app/'.crux/build/dev'/('link-libs'+('.exe' if windows else ''))
        def build(expected=0):
            return self.invoke('build','--manifest-path',manifest,'--offline',expected=expected)
        hit=lambda report:any(p['name']=='input_manifest' and p.get('cache_hit') for p in report['phases'])
        self.invoke('check','--manifest-path',manifest,'--offline') # writes the lock, links nothing
        plain_lock=(app/'crux.lock').read_bytes()
        # HX1.7 (L313): an empty list names nothing, so the lock digest stays put.
        manifest.write_text(base+'\n[target.'+alias+']\nlibraries = []\n')
        self.invoke('fetch','--manifest-path',manifest,'--offline')
        self.assertEqual((app/'crux.lock').read_bytes(),plain_lock)
        with_key=base+'\n[target.'+alias+']\nlibraries = ["'+library+'"]\n'
        manifest.write_text(with_key)
        self.assertFalse(hit(build()))
        self.assertEqual(subprocess.run([str(exe)]).returncode,7)
        self.assertNotEqual((app/'crux.lock').read_bytes(),plain_lock) # a user's lock moves
        self.assertTrue(hit(build()))
        # Another target's list never reaches this link and keeps the key.
        manifest.write_text(with_key+'\n[target.macos-arm64]\nlibraries = ["c++"]\n')
        self.assertTrue(hit(build()))
        if windows: # user32 is no default library: without the key the link fails (a miss)
            manifest.write_text(base)
            failed=build(expected=1)
            self.assertIn('E9002',json.dumps(failed))
            self.assertEqual((app/'crux.lock').read_bytes(),plain_lock) # non-users keep theirs
        manifest.write_text(with_key)
        self.assertTrue(hit(build())) # reverted: the earlier build's key again
        # Rejected names (flag injection, paths, `..`, caps, repeats) and shapes, D988.
        table=[('["-lfoo"]','-lfoo'),('["/DEFAULTLIB:x"]','DEFAULTLIB'),('["../x"]','../x'),
               ('["a/b"]','a/b'),('["a\\\\b"]','a\\b'),('["..x"]','..x'),('[".hidden"]','.hidden'),
               ('[""]',None),('["x y"]','x y'),('["a\\u0000b"]','\0'),('["x;y"]','x;y'),
               ('["user32","user32"]',None),('["'+'a'*129+'"]','a'*129),('[3]',None),('"user32"',None),
               ('['+','.join('"l%d"'%i for i in range(257))+']',None),('["ok", "@rsp"]','@rsp')]
        for value,raw in table:
            with self.subTest(value=value[:40]):
                manifest.write_text(base+'\n[target.'+alias+']\nlibraries = '+value+'\n')
                failed=build(expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
                self.assertNotIn('compiler_report_json',failed)
                if raw:
                    self.assertNotIn(raw,failed['diagnostics'][0]['message'])
        for text in ('[target.nowhere]\nlibraries = []\n','[target.'+alias+']\nflags = ["x"]\n',
                     'target = 5\n','[target]\n'+alias+' = 1\n'):
            with self.subTest(text=text):
                manifest.write_text(text+base if text.startswith('target =') else base+'\n'+text)
                failed=build(expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        # Accepted spellings: the whole charset (no file needed: check links nothing).
        manifest.write_text(base+'\n[target.'+alias+']\nlibraries = ["stdc++", "a.b-c_D9", "'+'z'*128+'"]\n')
        self.invoke('fetch','--manifest-path',manifest,'--offline') # check never rewrites a lock
        self.invoke('check','--manifest-path',manifest,'--offline')

    # CI.2 (project-link-inputs.md): a package's own prebuilt libraries, `[target.<alias>]
    # library-dirs` + `libraries`. The archive is built here with the configured clang + llvm-ar.
    def project_archive(self,directory,name,value,symbol='thoth_value',extra=()):
        import vendor_c
        windows=os.name=='nt'
        directory.mkdir(parents=True,exist_ok=True)
        source=directory/(name+'.c')
        source.write_text('int %s(void) { return %d; }\n'%(symbol,value))
        obj=directory/(name+'.o')
        clang=str(vendor_c.find_tool(None,['clang']))
        triple='x86_64-pc-windows-msvc' if windows else 'x86_64-unknown-linux-gnu'
        subprocess.run([clang,'-c','-O1',*([] if windows else ['-fPIC']),*extra,'-target',triple,str(source),'-o',str(obj)],check=True,capture_output=True,timeout=120*SLOW)
        archive=directory/((name+'.lib') if windows else ('lib'+name+'.a'))
        archive.unlink(missing_ok=True)
        subprocess.run([str(vendor_c.find_tool(None,['llvm-ar'])),'rcsD',str(archive),str(obj)],check=True,capture_output=True,timeout=120*SLOW)
        obj.unlink()
        return archive

    def project_lib_app(self,name):
        app=self.new(name)
        (app/'src/main.cx').write_text('module main;\nextern C fn thoth_value(): c_int;\n'
                                      'fn main(): i32 { var r: c_int = 0; unsafe { r = thoth_value(); } return r as i32; }\n')
        return app

    def test_project_link_libraries(self):
        """CI.2: a static archive under the package, found by name in `library-dirs`, links and
        runs; `check` ignores link inputs; its digest keys the link (rebuilt -> relink from cached
        objects, revert -> the old program, then a no-op hit) and the lock (`--locked` -> PKG0007)."""
        windows=os.name=='nt'
        alias='windows-x64' if windows else 'linux-x64'
        app=self.project_lib_app('proj-libs')
        manifest=app/'crux.toml'
        manifest.write_text(manifest.read_text()+'\n[target.'+alias+']\nlibrary-dirs = ["native/out"]\n'
                            'libraries = ["thoth_native"]\n')
        exe=app/'.crux/build/dev'/('proj-libs'+('.exe' if windows else ''))
        hit=lambda report:any(p['name']=='input_manifest' and p.get('cache_hit') for p in report['phases'])
        build=lambda *extra,expected=0:self.invoke('build','--manifest-path',manifest,'--offline',*extra,expected=expected)
        self.invoke('fetch','--manifest-path',manifest,'--offline') # check never rewrites a lock
        self.invoke('check','--manifest-path',manifest,'--offline') # not built yet: check links nothing
        failed=build(expected=1) # the directory does not exist yet: before cruxc
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        self.assertIn('library-dirs[0] is not an existing directory',failed['diagnostics'][0]['message'])
        self.assertNotIn('compiler_report_json',failed)
        archive=self.project_archive(app/'native/out','thoth_native',7)
        first_bytes=archive.read_bytes()
        # The file exists but the lock (fetch) holds no row for it yet: --locked refuses.
        lock_bytes=(app/'crux.lock').read_bytes()
        failed=build('--locked',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0007',failed)
        self.assertIn('thoth_native has no crux.lock row',failed['diagnostics'][0]['message'])
        self.assertNotIn('compiler_report_json',failed)
        self.assertEqual((app/'crux.lock').read_bytes(),lock_bytes)
        self.assertFalse(hit(build()))
        self.assertEqual(subprocess.run([str(exe)]).returncode,7)
        rows=lambda:tomllib.loads((app/'crux.lock').read_text()).get('link_library')
        first=rows()
        self.assertEqual([(r['target'],r['name']) for r in first],[(alias,'thoth_native')])
        # D-CI2-7: the row names its owning package by lock id.
        self.assertEqual(first[0]['package'],tomllib.loads((app/'crux.lock').read_text())['packages'][0]['id'])
        self.assertRegex(first[0]['digest'],'^[0-9a-f]{64}$')
        self.assertTrue(hit(build()))
        # CI.2 review (no-op cost): past the 2 s racily-clean window the archive's digest is
        # cached by file metadata (a no-op reads no library bytes); edits below still move it.
        time.sleep(2.1)
        self.assertTrue(hit(build()))
        self.assertIn(b'thoth_native',(app/'.crux/compiler/link-libraries.stat-index.v1').read_bytes())
        self.assertTrue(hit(build('--locked')))
        objects=lambda:{str(p):p.stat().st_mtime_ns for p in (app/'.crux/compiler/objects').glob('*.o')}
        built_objects=objects()
        # (5) a rebuilt archive under --locked: PKG0007 naming the library, nothing written.
        self.project_archive(app/'native/out','thoth_native',9)
        lock_bytes=(app/'crux.lock').read_bytes()
        failed=build('--locked',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0007',failed)
        self.assertIn('thoth_native drifted',failed['diagnostics'][0]['message'])
        self.assertNotIn('compiler_report_json',failed)
        self.assertEqual((app/'crux.lock').read_bytes(),lock_bytes)
        # (4) the digest keys the link: relinked from the cached objects, the lock row moves.
        self.assertFalse(hit(build()))
        self.assertEqual(subprocess.run([str(exe)]).returncode,9)
        self.assertEqual(objects(),built_objects,'a rebuilt library relinks only')
        self.assertNotEqual(rows()[0]['digest'],first[0]['digest'])
        self.assertTrue(hit(build('--locked')))
        archive.write_bytes(first_bytes) # revert: the first bytes again
        self.assertFalse(hit(build()))
        self.assertEqual(subprocess.run([str(exe)]).returncode,7)
        self.assertEqual(rows(),first)
        self.assertTrue(hit(build('--locked')))
        # A locked file that vanished never falls back to a system library under --locked.
        moved=archive.with_name('moved.bin')
        archive.rename(moved)
        failed=build('--locked',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0007',failed)
        self.assertIn('thoth_native is locked to a library-dirs file',failed['diagnostics'][0]['message'])
        self.assertNotIn('compiler_report_json',failed)
        moved.rename(archive)
        self.assertTrue(hit(build('--locked')))
        # A name that no dir holds stays a system library (R6a.8), found by the linker.
        system='user32' if windows else 'm'
        manifest.write_text(manifest.read_text().replace('libraries = ["thoth_native"]',
                                                         'libraries = ["thoth_native", "'+system+'"]'))
        self.assertFalse(hit(build()))
        self.assertEqual(subprocess.run([str(exe)]).returncode,7)
        self.assertEqual(rows(),first)
        # Switch to the system library: a file of that name gets a row; once it is gone an
        # unlocked build drops the row and --locked passes again (the package links the system one).
        sysfile=self.project_archive(app/'native/out',system,1,'zz_unused')
        build()
        self.assertEqual(sorted(r['name'] for r in rows()),sorted(['thoth_native',system]))
        sysfile.unlink()
        failed=build('--locked',expected=1)
        self.assertIn(system+' is locked to a library-dirs file',failed['diagnostics'][0]['message'])
        build()
        self.assertEqual(rows(),first)
        self.assertTrue(hit(build('--locked')))
        if windows:
            # D-CI2-5: an archive built for the dynamic CRT (`/DEFAULTLIB:msvcrt`, as /MD) links
            # (lld-link takes both CRTs) and the build warns; the plain one above never did.
            self.project_archive(app/'native/out','thoth_native',3,extra=('-Xclang','--dependent-lib=msvcrt'))
            run=subprocess.run([str(TOOL),'build','--manifest-path',str(manifest),'--offline'],cwd=self.root,
                               capture_output=True,text=True,timeout=120*SLOW)
            self.assertEqual(run.returncode,0,run.stdout+run.stderr)
            self.assertIn('libraries thoth_native was built for the dynamic C runtime',run.stderr)
            self.assertEqual(subprocess.run([str(exe)]).returncode,3)
            # A no-op past the racily-clean window: digest and CRT scan come from the caches,
            # and the warning still shows.
            time.sleep(2.1)
            crt=app/'.crux/compiler/link-libraries-crt.v2'
            self.assertIn(b' 1\n',crt.read_bytes())
            crt_stamp=crt.stat().st_mtime_ns # a known digest never rescans (nor rewrites it)
            for _ in range(2):
                run=subprocess.run([str(TOOL),'build','--manifest-path',str(manifest),'--offline'],cwd=self.root,
                                   capture_output=True,text=True,timeout=120*SLOW)
                self.assertEqual(run.returncode,0,run.stdout+run.stderr)
                self.assertIn('libraries thoth_native was built for the dynamic C runtime',run.stderr)
            self.assertEqual(crt.stat().st_mtime_ns,crt_stamp)
            crt.write_bytes(b'crux-link-crt-2\nnot a row\n') # damaged: ignored, rescanned
            run=subprocess.run([str(TOOL),'build','--manifest-path',str(manifest),'--offline'],cwd=self.root,
                               capture_output=True,text=True,timeout=120*SLOW)
            self.assertEqual(run.returncode,0,run.stdout+run.stderr)
            self.assertIn('libraries thoth_native was built for the dynamic C runtime',run.stderr)
            archive.write_bytes(first_bytes)
            run=subprocess.run([str(TOOL),'build','--manifest-path',str(manifest),'--offline'],cwd=self.root,
                               capture_output=True,text=True,timeout=120*SLOW)
            self.assertEqual(run.returncode,0,run.stdout+run.stderr)
            self.assertNotIn('dynamic C runtime',run.stderr)
        # Linux / macOS: a shared library alone in the dir is refused (D-CI2-2).
        if not windows:
            archive.rename(archive.with_suffix('.so'))
            failed=build(expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
            self.assertIn('only a shared library',failed['diagnostics'][0]['message'])

    def test_project_link_libraries_rejected(self):
        """CI.2 trust boundary: `library-dirs` is package-relative and confined after links /
        junctions resolve (dir and file); bad shapes, counts and lengths are PKG0001 before cruxc,
        the value never echoed."""
        windows=os.name=='nt'
        alias='windows-x64' if windows else 'linux-x64'
        app=self.project_lib_app('proj-libs-bad')
        manifest=app/'crux.toml'
        base=manifest.read_text()
        outside=self.root/'outside-lib'
        archive=self.project_archive(outside,'thoth_native',5)
        self.project_archive(app/'native/ok','other',1)
        def failing(dirs,raw=None,text=None,libs='["thoth_native"]'):
            manifest.write_text(base+'\n[target.'+alias+']\nlibrary-dirs = '+dirs+'\nlibraries = '+libs+'\n')
            failed=self.invoke('build','--manifest-path',manifest,'--offline',expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
            self.assertNotIn('compiler_report_json',failed)
            if raw:
                self.assertNotIn(raw,failed['diagnostics'][0]['message'])
            if text:
                self.assertIn(text,failed['diagnostics'][0]['message'])
        escape=os.path.relpath(outside,app).replace('\\','/') # ../outside-lib
        table=[('["'+outside.as_posix()+'"]',outside.as_posix()),('["/etc"]','/etc'),
               ('["C:/Windows"]','C:/Windows'),('["C:x"]','C:x'),('["//srv/share"]','//srv/share'),
               ('["\\\\\\\\srv\\\\share"]','srv'),('["'+escape+'"]',escape),('["native/../../x"]','native/../../x'),
               ('["./native"]','./native'),('["native//ok"]','native//ok'),('["native/"]','native/'),
               ('["-L/usr/lib"]','-L/usr/lib'),('["@rsp"]','@rsp'),('["/LIBPATH:x"]','LIBPATH'),
               ('["native\\\\ok"]','native\\ok'),('["a b"]','a b'),('["a\\"b"]','a"b'),('["n:ads"]','n:ads'),
               ('["a\\u0000b"]','\0'),('[""]',None),('["'+'d'*257+'"]','d'*257),
               ('['+','.join('"d%d"'%i for i in range(17))+']',None),('["native/ok","native/ok"]',None),
               ('[3]',None),('"native/ok"',None)]
        for value,raw in table:
            with self.subTest(value=value[:40]):
                failing(value,raw)
        # Links: a junction (Windows) / symlink to a directory outside, and a linked archive
        # file pointing outside, are refused once resolved.
        def plant(link,target,directory):
            if windows and directory:
                subprocess.run(['cmd','/d','/c','mklink','/J',str(link),str(target)],check=True,capture_output=True)
                return True
            try:
                os.symlink(target,link,target_is_directory=directory)
                return True
            except OSError:
                if not windows:
                    raise
                return False # no symlink privilege: the junction row above still ran
        plant(app/'native/esc',outside,True)
        with self.subTest(link='dir'):
            failing('["native/esc"]',str(outside),'resolves outside the package root')
        (app/'native/filelink').mkdir()
        if plant(app/'native/filelink'/archive.name,archive,False):
            with self.subTest(link='file'):
                failing('["native/filelink"]',str(outside),'resolves outside the package root')
        with self.subTest(missing=True):
            failing('["native/none"]','native/none','is not an existing directory')
        # A candidate that cannot be queried (EACCES) is an error, never a silent system library.
        if not windows and os.geteuid()!=0:
            denied=app/'native/denied'
            self.project_archive(denied,'thoth_native',1)
            os.chmod(denied,0)
            try:
                with self.subTest(denied=True):
                    failing('["native/denied"]','native/denied','libraries[0] cannot be resolved')
            finally:
                os.chmod(denied,0o755)
        # The longest accepted spelling parses (check: no directory needed).
        manifest.write_text(base+'\n[target.'+alias+']\nlibrary-dirs = ["'+('n/'*127)+'x"]\nlibraries = ["thoth_native"]\n')
        self.invoke('fetch','--manifest-path',manifest,'--offline')
        self.invoke('check','--manifest-path',manifest,'--offline')

    @unittest.skipUnless(os.name=='nt','a DLL import library is COFF only')
    def test_project_link_libraries_import_lib(self):
        """CI.2: a DLL's import library in `library-dirs` links by name; the DLL beside the
        executable runs."""
        import vendor_c
        app=self.project_lib_app('proj-dll')
        native=app/'native/dll'
        native.mkdir(parents=True)
        (native/'thothdyn.c').write_text('__declspec(dllexport) int thoth_value(void) { return 11; }\n')
        clang=str(vendor_c.find_tool(None,['clang']))
        subprocess.run([clang,'-shared','-nostdlib','-fuse-ld=lld','-Wl,/NOENTRY','-target','x86_64-pc-windows-msvc',
                        str(native/'thothdyn.c'),'-o',str(native/'thothdyn.dll')],check=True,capture_output=True,timeout=120*SLOW)
        self.assertTrue((native/'thothdyn.lib').is_file())
        manifest=app/'crux.toml'
        manifest.write_text(manifest.read_text()+'\n[target.windows-x64]\nlibrary-dirs = ["native/dll"]\n'
                            'libraries = ["thothdyn"]\n')
        run=subprocess.run([str(TOOL),'build','--manifest-path',str(manifest),'--offline'],cwd=self.root,
                           capture_output=True,text=True,timeout=120*SLOW)
        self.assertEqual(run.returncode,0,run.stdout+run.stderr)
        self.assertNotIn('dynamic C runtime',run.stderr)
        exe=app/'.crux/build/dev/proj-dll.exe'
        shutil.copy2(native/'thothdyn.dll',exe.parent/'thothdyn.dll')
        self.assertEqual(subprocess.run([str(exe)]).returncode,11)

    @unittest.skipUnless(os.name=='nt','COFF CRT archive scan is Windows only')
    def test_project_link_libraries_coff_crt_scan(self):
        """G19: COFF archive scan detects undefined `__imp_` UCRT/vcruntime references without
        `/DEFAULTLIB:MSVCRT`, ignores Win32/user `__imp_` symbols and DLL import libraries, and
        handles malformed/truncated archives safely without crashing."""
        import struct
        import vendor_c
        clang=str(vendor_c.find_tool(None,['clang']))
        llvm_ar=str(vendor_c.find_tool(None,['llvm-ar']))

        def make_archive(directory,name,sources):
            directory.mkdir(parents=True,exist_ok=True)
            objs=[]
            for idx,code in enumerate(sources):
                src=directory/f'{name}_{idx}.c'
                obj=directory/f'{name}_{idx}.obj'
                src.write_text(code)
                subprocess.run([clang,'-c','-O1','-target','x86_64-pc-windows-msvc',str(src),'-o',str(obj)],
                               check=True,capture_output=True,timeout=120*SLOW)
                objs.append(str(obj))
            archive=directory/(name+'.lib')
            archive.unlink(missing_ok=True)
            subprocess.run([llvm_ar,'rcsD',str(archive),*objs],check=True,capture_output=True,timeout=120*SLOW)
            for obj in objs:
                Path(obj).unlink(missing_ok=True)
            return archive

        app=self.project_lib_app('proj-crt-scan')
        manifest=app/'crux.toml'
        manifest.write_text(manifest.read_text()+'\n[target.windows-x64]\nlibrary-dirs = ["native/out"]\n'
                            'libraries = ["thoth_native"]\n')
        exe=app/'.crux/build/dev/proj-crt-scan.exe'
        out_dir=app/'native/out'

        # (a) COFF .lib with NO /DEFAULTLIB:MSVCRT, referencing __imp_ UCRT/vcruntime symbols.
        for sym_decl,sig,call_stmt in (
            ('__declspec(dllimport) void* _calloc_base(unsigned long long, unsigned long long);',
             'void* unused_crt_ref(unsigned long long n)',
             'return _calloc_base(n, 4);'),
            ('__declspec(dllimport) void* malloc(unsigned long long);',
             'void* unused_crt_ref(unsigned long long n)',
             'return malloc(n);'),
            ('__declspec(dllimport) void free(void*);',
             'void unused_crt_ref(void* p)',
             'free(p);'),
            ('__declspec(dllimport) int __C_specific_handler(void);',
             'int unused_crt_ref(void)',
             'return __C_specific_handler();'),
            ('__declspec(dllimport) int _CxxFrameHandler3(void);',
             'int unused_crt_ref(void)',
             'return _CxxFrameHandler3();'),
        ):
            with self.subTest(crt_import=sym_decl):
                archive=make_archive(out_dir,'thoth_native',[
                    'int thoth_value(void) { return 3; }\n',
                    f'{sym_decl}\n{sig} {{ {call_stmt} }}\n',
                ])
                self.assertNotIn(b'msvcrt',archive.read_bytes().lower())
                run=subprocess.run([str(TOOL),'build','--manifest-path',str(manifest),'--offline'],cwd=self.root,
                                   capture_output=True,text=True,timeout=120*SLOW)
                self.assertEqual(run.returncode,0,run.stdout+run.stderr)
                self.assertIn('libraries thoth_native was built for the dynamic C runtime',run.stderr)
                self.assertEqual(subprocess.run([str(exe)]).returncode,3)

        # Cache version bump: stale v1 cache entry with `0` must not suppress v2 scan.
        v1=app/'.crux/compiler/link-libraries-crt.v1'
        v2=app/'.crux/compiler/link-libraries-crt.v2'
        self.assertTrue(v2.is_file())
        rows_v2=v2.read_text().splitlines()[1:]
        self.assertTrue(rows_v2)
        digest=rows_v2[0].split()[0]
        v1.write_text(f'crux-link-crt-1\n{digest} 0\n')
        v2.unlink()
        run=subprocess.run([str(TOOL),'build','--manifest-path',str(manifest),'--offline'],cwd=self.root,
                           capture_output=True,text=True,timeout=120*SLOW)
        self.assertEqual(run.returncode,0,run.stdout+run.stderr)
        self.assertIn('libraries thoth_native was built for the dynamic C runtime',run.stderr)
        self.assertIn(f'{digest} 1\n',v2.read_text())

        # (b1) Clean static-CRT archive with non-CRT __imp_ Win32/user symbols must NOT warn.
        make_archive(out_dir,'thoth_native',[
            'int thoth_value(void) { return 5; }\n',
            '__declspec(dllimport) void* CreateFileW(const void*, unsigned, unsigned, void*, unsigned, unsigned, void*);\n'
            '__declspec(dllimport) unsigned GetLastError(void);\n'
            '__declspec(dllimport) int foo(int);\n'
            'int unused_win32_ref(void) { (void)CreateFileW(0,0,0,0,0,0,0); return (int)GetLastError() + foo(1); }\n',
        ])
        run=subprocess.run([str(TOOL),'build','--manifest-path',str(manifest),'--offline'],cwd=self.root,
                           capture_output=True,text=True,timeout=120*SLOW)
        self.assertEqual(run.returncode,0,run.stdout+run.stderr)
        self.assertNotIn('dynamic C runtime',run.stderr)
        self.assertEqual(subprocess.run([str(exe)]).returncode,5)

        # (b2) Win32 DLL import library (IMPORT_OBJECT_HEADER short import entries) must NOT warn,
        # even if the DLL exports a symbol named `foo` or `CreateFileW` or `malloc`.
        dll_src=out_dir/'imp_only.c'
        dll_src.write_text('__declspec(dllexport) int thoth_value(void) { return 17; }\n'
                           '__declspec(dllexport) int foo(void) { return 1; }\n'
                           '__declspec(dllexport) void* malloc(unsigned long long n) { (void)n; return 0; }\n')
        subprocess.run([clang,'-shared','-nostdlib','-fuse-ld=lld','-Wl,/NOENTRY','-target','x86_64-pc-windows-msvc',
                        str(dll_src),'-o',str(out_dir/'thoth_native.dll')],
                       check=True,capture_output=True,timeout=120*SLOW)
        run=subprocess.run([str(TOOL),'build','--manifest-path',str(manifest),'--offline'],cwd=self.root,
                           capture_output=True,text=True,timeout=120*SLOW)
        self.assertEqual(run.returncode,0,run.stdout+run.stderr)
        self.assertNotIn('dynamic C runtime',run.stderr)
        shutil.copy2(out_dir/'thoth_native.dll',exe.parent/'thoth_native.dll')
        self.assertEqual(subprocess.run([str(exe)]).returncode,17)

        # (c) Malformed / truncated archive bytes must never crash crux (clean E9002 link failure).
        def ar_member(name,body):
            hdr=f'{name:<16}0           0     0     100644  {len(body):<10}`\n'.encode()
            return hdr+body+(b'\n' if len(body)%2 else b'')
        # COFF object with huge NumberOfSymbols / out-of-bounds PointerToSymbolTable / bad strtab
        bad_coff_symtab=struct.pack('<HHIIIHH',0x8664,0,0,20,0xFFFFFFFF,0,0)
        bad_coff_strtab=struct.pack('<HHIIIHH',0x8664,0,0,20,1,0,0)+struct.pack('<IIIII',0,4,0,0,0)[:18]+struct.pack('<I',9999)
        bad_coff_aux=struct.pack('<HHIIIHH',0x8664,0,0,20,1,0,0)+b'\x00'*16+b'\x02\xff'+struct.pack('<I',4)
        malformed_cases=[
            ('truncated_magic',b'!<arch'),
            ('truncated_ar_hdr',b'!<arch>\nshort'),
            ('bad_ar_trailer',b'!<arch>\n'+b'a'*58+b'XX'),
            ('oversize_member',b'!<arch>\n'+f'{"m/":<16}0           0     0     100644  {"999999999":<10}`\n'.encode()+b'abc'),
            ('bad_coff_symtab',b'!<arch>\n'+ar_member('bad.obj/',bad_coff_symtab)),
            ('bad_coff_strtab',b'!<arch>\n'+ar_member('bad.obj/',bad_coff_strtab)),
            ('bad_coff_aux',b'!<arch>\n'+ar_member('bad.obj/',bad_coff_aux)),
        ]
        archive_path=out_dir/'thoth_native.lib'
        for label,blob in malformed_cases:
            with self.subTest(malformed=label):
                archive_path.write_bytes(blob)
                failed=self.invoke('build','--manifest-path',manifest,'--offline',expected=1)
                self.assertIn('compiler_report_json',failed,label)

    def test_project_link_libraries_dependency(self):
        """CI.2: a dependency's `library-dirs` resolve against its own root; the application
        names none and links the dependency's archive."""
        windows=os.name=='nt'
        alias='windows-x64' if windows else 'linux-x64'
        dep=self.new('proj-dep',True)
        (dep/'src/lib.cx').write_text('module lib;\nextern C fn dep_native(): c_int;\n'
                                      'pub fn value(): i32 { var r: c_int = 0; unsafe { r = dep_native(); } return r as i32; }\n')
        (dep/'crux.toml').write_text((dep/'crux.toml').read_text()+'\n[target.'+alias+']\n'
                                     'library-dirs = ["native/out"]\nlibraries = ["depnative"]\n')
        self.project_archive(dep/'native/out','depnative',13,'dep_native')
        app=self.new('proj-dep-app')
        self.invoke('add','proj_dep','--path',dep,'--manifest-path',app/'crux.toml','--offline')
        (app/'src/main.cx').write_text('module main;\nimport proj_dep;\nfn main(): i32 { return proj_dep::value(); }\n')
        (app/'native/out').mkdir(parents=True) # the app's own same-named dir holds nothing
        self.invoke('build','--manifest-path',app/'crux.toml','--offline')
        exe=app/'.crux/build/dev'/('proj-dep-app'+('.exe' if windows else ''))
        self.assertEqual(subprocess.run([str(exe)]).returncode,13)

    def test_project_link_libraries_conflict(self):
        """CI.2 review: two packages naming one library must resolve it the same way; a different
        file, or a file in one and a system library in the other, is PKG0001 naming both uses
        (package + index), never the library name. The same system name in both links."""
        windows=os.name=='nt'
        alias='windows-x64' if windows else 'linux-x64'
        dep=self.new('proj-conf-dep',True)
        (dep/'src/lib.cx').write_text('module lib;\nextern C fn thoth_value(): c_int;\n'
                                      'pub fn value(): i32 { var r: c_int = 0; unsafe { r = thoth_value(); } return r as i32; }\n')
        (dep/'crux.toml').write_text((dep/'crux.toml').read_text()+'\n[target.'+alias+']\n'
                                     'library-dirs = ["native/out"]\nlibraries = ["zzconf"]\n')
        self.project_archive(dep/'native/out','zzconf',13)
        app=self.new('proj-conf-app')
        self.invoke('add','proj_conf_dep','--path',dep,'--manifest-path',app/'crux.toml','--offline')
        (app/'src/main.cx').write_text('module main;\nimport proj_conf_dep;\nfn main(): i32 { return proj_conf_dep::value(); }\n')
        manifest=app/'crux.toml'
        base=manifest.read_text()
        def failing(text):
            failed=self.invoke('build','--manifest-path',manifest,'--offline',expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
            message=failed['diagnostics'][0]['message']
            self.assertIn(text,message)
            self.assertIn('package proj-conf-app [target.'+alias+'] libraries[0]',message)
            self.assertIn('package proj-conf-dep [target.'+alias+'] libraries[0]',message)
            self.assertNotIn('zzconf',message)
            self.assertNotIn('compiler_report_json',failed)
        manifest.write_text(base+'\n[target.'+alias+']\nlibrary-dirs = ["native/out"]\nlibraries = ["zzconf"]\n')
        self.project_archive(app/'native/out','zzconf',7) # the app's own file of the same name
        with self.subTest('two files'):
            failing('two different files')
        (app/'native/out'/((('zzconf.lib') if windows else 'libzzconf.a'))).unlink()
        with self.subTest('file vs system'):
            failing('a library-dirs file and a system library')
        manifest.write_text(base+'\n[target.'+alias+']\nlibraries = ["zzconf"]\n') # no dirs: system
        with self.subTest('file vs system, no dirs'):
            failing('a library-dirs file and a system library')
        # The same system library in both packages is one use: it links.
        system='user32' if windows else 'm'
        (dep/'crux.toml').write_text((dep/'crux.toml').read_text().replace('libraries = ["zzconf"]',
                                                                           'libraries = ["zzconf", "'+system+'"]'))
        manifest.write_text(base+'\n[target.'+alias+']\nlibraries = ["'+system+'"]\n')
        self.invoke('build','--manifest-path',manifest,'--offline')
        exe=app/'.crux/build/dev'/('proj-conf-app'+('.exe' if windows else ''))
        self.assertEqual(subprocess.run([str(exe)]).returncode,13)

    def test_project_link_libraries_workspace_lock(self):
        """CI.2 review: one shared crux.lock (D-B20), `[[link_library]]` rows keyed by owning
        package (D-CI2-7). Building member A keeps member B's rows (A's graph does not hold B),
        so `--locked` passes for both after A, B, A builds; a member's switch to a system library
        drops its row; a removed member's rows are pruned. (A single package drops a row nothing
        names: test_project_link_library_lock_rows_validated.)"""
        windows=os.name=='nt'
        alias='windows-x64' if windows else 'linux-x64'
        apps={}
        for member,value in (('wa',3),('wb',5)):
            app=self.project_lib_app(member)
            (app/'crux.lock').unlink(missing_ok=True) # crux new writes one
            manifest=app/'crux.toml'
            manifest.write_text(manifest.read_text()+'\n[target.'+alias+']\nlibrary-dirs = ["native/out"]\n'
                                'libraries = ["nat_'+member+'"]\n')
            self.project_archive(app/'native/out','nat_'+member,value)
            apps[member]=(manifest,value)
        (self.root/'crux.toml').write_text('[workspace]\nmembers = ["wa", "wb"]\n')
        self.invoke('fetch','--manifest-path',self.root/'crux.toml','--offline')
        def rows():
            lock=tomllib.loads((self.root/'crux.lock').read_text())
            owner={p['id']:p['name'] for p in lock['packages']}
            return sorted((owner[r['package']],r['name']) for r in lock.get('link_library',[]))
        def locked_all():
            for member,(manifest,value) in apps.items():
                with self.subTest(member=member):
                    self.invoke('build','--manifest-path',manifest,'--offline','--locked')
                    exe=self.root/member/'.crux/build/dev'/(member+('.exe' if windows else ''))
                    self.assertEqual(subprocess.run([str(exe)]).returncode,value)
        for member in ('wa','wb','wa'):
            self.invoke('build','--manifest-path',apps[member][0],'--offline')
        self.assertEqual(rows(),[('wa','nat_wa'),('wb','nat_wb')])
        locked_all()
        # D-CI2-7: one name, a file in wb and a system library in wa: rows are per package, so
        # each member's --locked sees only its own.
        system='user32' if windows else 'm'
        sysfile=self.project_archive(self.root/'wb/native/out',system,1,'zz_unused')
        for member in ('wa','wb'):
            manifest=apps[member][0]
            manifest.write_text(manifest.read_text().replace('libraries = ["nat_'+member+'"]',
                                                             'libraries = ["nat_'+member+'", "'+system+'"]'))
        for member in ('wb','wa'):
            self.invoke('build','--manifest-path',apps[member][0],'--offline')
        self.assertEqual(rows(),sorted([('wa','nat_wa'),('wb','nat_wb'),('wb',system)]))
        locked_all()
        # wb switches its own file for the system library: its unlocked build drops its row and
        # --locked passes again (before D-CI2-7 the row stuck: PKG0007 forever).
        sysfile.unlink()
        self.invoke('build','--manifest-path',apps['wb'][0],'--offline')
        self.assertEqual(rows(),[('wa','nat_wa'),('wb','nat_wb')])
        locked_all()
        # A member removed from the workspace takes its rows along (the lock rewrite prunes).
        (self.root/'crux.toml').write_text('[workspace]\nmembers = ["wa"]\n')
        self.invoke('build','--manifest-path',apps['wa'][0],'--offline')
        self.assertEqual(rows(),[('wa','nat_wa')])
        self.invoke('build','--manifest-path',apps['wa'][0],'--offline','--locked')

    def test_project_link_library_lock_rows_validated(self):
        """CI.2 review: `[[link_library]]` lock rows are untrusted: count cap, exactly target /
        package / name / digest, a known target, a package id of the lock (bounded), a bare
        name, 64 lower-case hex, no repeated (target, package, name). Each tampered row is
        PKG0007 naming the row index, the value never echoed, and nothing is written."""
        app=self.new('proj-lock-rows')
        manifest=app/'crux.toml'
        self.invoke('fetch','--manifest-path',manifest,'--offline')
        original=(app/'crux.lock').read_text()
        own=tomllib.loads(original)['packages'][0]['id']
        digest='a'*64
        def row(target='linux-x64',name='zzname',dig=digest,extra='',package=own):
            return "\n[[link_library]]\ndigest = '%s'\nname = '%s'\npackage = '%s'\ntarget = '%s'\n%s"%(dig,name,package,target,extra)
        cases=[
            ('bad digest',row(dig='Z'*64),'ZZZZ','digest must be 64'),
            ('short digest',row(dig='ab'),None,'digest must be 64'),
            ('unknown target',row(target='zzplat-x99'),'zzplat','target must be a known target'),
            ('flag name',row(name='-lzz'),'-lzz','name must be a bare library name'),
            ('path name',row(name='../zz'),'../zz','name must be a bare library name'),
            ('unknown package',row(package='p_zzfeed'),'p_zzfeed','package must be the id of a package in the lock'),
            ('overlong package',row(package=own+'z'*200),'zzzz','package must be the id of a package in the lock'),
            ('extra key',row(extra="zzextra = 'v'\n"),'zzextra','must be a table of target, package, name and digest'),
            ('missing package',"\n[[link_library]]\ndigest = '%s'\nname = 'zzname'\ntarget = 'linux-x64'\n"%digest,None,'must be a table'),
            ('missing key',"\n[[link_library]]\nname = 'zzname'\npackage = '%s'\ntarget = 'linux-x64'\n"%own,None,'must be a table'),
            ('non-string',"\n[[link_library]]\ndigest = 1\nname = 'zzname'\npackage = '%s'\ntarget = 'linux-x64'\n"%own,None,'must be strings'),
            ('non-string package',"\n[[link_library]]\ndigest = '%s'\nname = 'zzname'\npackage = 7\ntarget = 'linux-x64'\n"%digest,None,'must be strings'),
            ('duplicate',row()+row(),'zzname','repeats a target, package and name'),
            ('too many',''.join(row(name='n%d'%i) for i in range(257)),None,'at most 256'),
            ('not an array',"link_library = 'zz'\n",None,'must be an array'), # top level: first
        ]
        for name,extra,raw,message in cases:
            with self.subTest(name):
                text=extra+original if extra.startswith('link_library') else original+extra
                (app/'crux.lock').write_text(text,newline='\n') # the bytes crux writes
                before=(app/'crux.lock').read_bytes()
                for locked in (('--locked',),()):
                    failed=self.invoke('build','--manifest-path',manifest,'--offline',*locked,expected=1)
                    self.assertEqual(failed['diagnostics'][0]['code'],'PKG0007',failed)
                    self.assertIn(message,failed['diagnostics'][0]['message'],failed)
                    if raw:
                        self.assertNotIn(raw,failed['diagnostics'][0]['message'])
                    self.assertNotIn('compiler_report_json',failed)
                    if locked: # unlocked, the graph lock may re-serialize first (same rows)
                        self.assertEqual((app/'crux.lock').read_bytes(),before)
        # A well-formed row nothing names is accepted (and pruned by an unlocked build).
        (app/'crux.lock').write_text(original+row())
        self.invoke('build','--manifest-path',manifest,'--offline','--locked')
        self.invoke('build','--manifest-path',manifest,'--offline')
        self.assertNotIn('link_library',tomllib.loads((app/'crux.lock').read_text()))

    def test_target_cpu_manifest(self):
        """H5.2: root `[target.<alias>] cpu` / `features` reach cruxc (@target::feature picks the
        avx2 branch) and key the build (edit -> miss, same -> hit, revert -> rebuilt); a dependency
        setting them, an unknown CPU / feature or a bad shape is PKG0001 before cruxc starts."""
        app=self.new('cpu-app')
        manifest=app/'crux.toml'
        base=manifest.read_text()
        alias='windows-x64' if os.name=='nt' else 'linux-x64'
        (app/'src/main.cx').write_text('module main;\n'
            '@target::feature("avx2") fn level(): i32 { return 3; }\n'
            '@target::not(feature("avx2")) fn level(): i32 { return 1; }\n'
            'fn main(): i32 { return level(); }\n')
        hit=lambda report:any(p['name']=='input_manifest' and p.get('cache_hit') for p in report['phases'])
        build=lambda expected=0:self.invoke('build','--manifest-path',manifest,'--offline',expected=expected)
        exe=app/'.crux/build/dev'/('cpu-app'+('.exe' if os.name=='nt' else ''))
        self.assertFalse(hit(build()))
        self.assertEqual(subprocess.run([str(exe)]).returncode,1)
        manifest.write_text(base+'\n[target.'+alias+']\ncpu = "x86-64-v3"\nfeatures = ["-fma"]\n')
        self.assertFalse(hit(build()))
        if os.name=='nt':
            import ctypes
            avx2=bool(ctypes.windll.kernel32.IsProcessorFeaturePresent(40))
        else:
            avx2='avx2' in Path('/proc/cpuinfo').read_text()
        if avx2: # v3 code runs only on an AVX2 host
            self.assertEqual(subprocess.run([str(exe)]).returncode,3)
        self.assertTrue(hit(build()))
        manifest.write_text(base)
        self.assertFalse(hit(build())) # reverted: the no-op key changes again (one slot)
        self.assertEqual(subprocess.run([str(exe)]).returncode,1)
        for text in ('cpu = "pentium9"','cpu = 3','features = ["+avx9"]','features = ["avx2"]',
                     'features = ["-sse2"]', # the ABI floor cannot be removed
                     'features = "+avx2"','features = ['+','.join('"+avx"' for _ in range(257))+']'):
            with self.subTest(text=text[:40]):
                manifest.write_text(base+'\n[target.'+alias+']\n'+text+'\n')
                failed=build(expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
                self.assertNotIn('compiler_report_json',failed)
        for name in ('neon','fp-armv8'): # the aarch64 ABI floor cannot be removed either
            with self.subTest(name=name):
                manifest.write_text(base+'\n[target.linux-arm64]\nfeatures = ["-'+name+'"]\n')
                failed=self.invoke('check','--manifest-path',manifest,'--offline','--target',
                                   'linux-arm64',expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
                self.assertIn('cannot be removed',failed['diagnostics'][0]['message'])
        manifest.write_text(base)
        library=self.new('cpu-lib',True)
        (library/'crux.toml').write_text((library/'crux.toml').read_text()+
                                         '\n[target.'+alias+']\ncpu = "x86-64-v2"\n')
        self.invoke('add','cpu_lib','--path',library,'--manifest-path',manifest,'--offline')
        failed=build(expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        self.assertIn('root package only',failed['diagnostics'][0]['message'])

    def test_debug_manifest_profile(self):
        """H1.3a: `[profile.dev|release] debug` picks the level, the flag wins; bad profile
        shapes and values are PKG0001 before cruxc starts (bounded enum parse, value not echoed)."""
        app=self.new('debug-profile')
        manifest=app/'crux.toml'
        base=manifest.read_text()
        exe=app/'.crux/build/dev'/('debug-profile'+('.exe' if os.name=='nt' else ''))
        timings=self.root/'profile-timings.json'
        def build(*extra,expected=0):
            timings.unlink(missing_ok=True)
            return self.invoke('build','--manifest-path',manifest,'--offline','--timings',timings,*extra,expected=expected)
        build('--debug=none'); off=exe.read_bytes()
        build('--debug=lines'); lines=exe.read_bytes()
        manifest.write_text(base+'\n[profile.dev]\ndebug = "lines"\n[profile.release]\ndebug = "none"\n')
        report=build()
        self.assertTrue(any(p['name']=='input_manifest' and p.get('cache_hit') for p in report['phases']),report['phases'])
        self.assertEqual(exe.read_bytes(),lines)
        build('--debug=none'); self.assertEqual(exe.read_bytes(),off)
        self.assertEqual(exe.with_suffix('.pdb').is_file(),False)
        build('--release') # [profile.release] none: builds
        bad=['[profile.dev]\ndebug = "verbose"\n','[profile.dev]\ndebug = 3\n','[profile.dev]\nopt = "x"\n',
             '[profile.custom]\ndebug = "full"\n','[profile]\ndev = "full"\n','profile = 5\n',
             '[profile.dev]\ndebug = "FULL"\n','[profile.dev]\ndebug = "full\\u0000"\n']
        for text in bad:
            with self.subTest(text=text):
                # A top-level key after [package] would land inside it: put the probe first.
                manifest.write_text(text+base if text.startswith('profile') else base+'\n'+text)
                failed=build(expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
                self.assertNotIn('verbose',failed['diagnostics'][0]['message'])
                self.assertNotIn('compiler_report_json',failed)
        # Every bad debug value: PKG0001 with the fixed message, the value itself never echoed.
        fixed='debug must be "none", "lines" or "full"'
        for value,raw in (('"verbose"','verbose'),('3','3'),('"FULL"','FULL'),('"full\\u0000"','\0'),
                          ('"opt"','opt'),('"Lines "','Lines'),('true','true'),('"nonexxx"','nonexxx')):
            with self.subTest(value=value):
                manifest.write_text(base+'\n[profile.dev]\ndebug = '+value+'\n')
                failed=build(expected=1)
                message=failed['diagnostics'][0]['message']
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
                self.assertIn(fixed,message)
                self.assertNotIn(raw,message.replace(fixed,'').replace('[profile.dev]',''))
                self.assertNotIn('compiler_report_json',failed)
        # A manifest debug level never reaches `cruxc check` (check has no --debug).
        manifest.write_text(base+'\n[profile.dev]\ndebug = "full"\n')
        self.invoke('check','--manifest-path',manifest,'--offline')
        manifest.write_text(base)
        for flag in ('--debug=verbose','--debug=','--debug=Full'):
            with self.subTest(flag=flag):
                failed=build(flag,expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        failed=self.invoke('check','--manifest-path',manifest,'--offline','--debug',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        # D298 (H1.4): no flag, no profile -> dev = full, release = none: the default build is a
        # no-op hit on the explicit level's build and a miss on the other.
        hit=lambda report:any(p['name']=='input_manifest' and p.get('cache_hit') for p in report['phases'])
        build('--debug=full')
        self.assertTrue(hit(build()))
        build('--debug=none')
        self.assertFalse(hit(build()))
        # Release = none is not checked here: it was the default before D298 too, so such a
        # check passes on old code (release debug off is covered by the bench pin, D506).
        if os.name=='nt':
            self.assertTrue(exe.with_suffix('.pdb').is_file())

    def test_features_and_custom_profiles(self):
        """H5.3a slice 1: root `[features]` (default, implications) + CLI selection, custom
        `[profile.<name>] inherits`; conditions see both; bad tables are PKG0001."""
        app=self.new('features-app')
        manifest=app/'crux.toml'
        base=manifest.read_text()
        manifest.write_text(base+'\n[features]\ndefault = ["fast"]\nfast = []\ngpu = ["fast"]\n'
                            '\n[profile.bench]\ninherits = "release"\n')
        (app/'src/main.cx').write_text('''module main;
fn main(): i32 {
    var code: i32 = 0;
    @build::feature("fast") { code += 1; }
    @build::feature("gpu") { code += 10; }
    @build::profile("release") { code += 100; }
    @build::profile("bench") { code += 1000; }
    return code % 256;
}
''')
        def run(*extra,expected):
            return self.invoke('run','--manifest-path',manifest,'--offline',*extra,expected=expected)
        run(expected=1)
        run('--no-default-features',expected=0)
        run('--features','gpu',expected=11)
        run('--release',expected=101)
        run('--profile','bench',expected=1101%256)
        run('--all-features','--no-default-features',expected=11)
        for extra in (('--features','nope'),('--profile','nope'),('--features','A')):
            with self.subTest(extra=extra):
                self.assertEqual(run(*extra,expected=1)['diagnostics'][0]['code'],'PKG0001')
        (app/'src/main.cx').write_text('module main;\nfn main() {\n    @build::feature("typo") {}\n}\n')
        report=run(expected=1)
        self.assertIn('E0804',json.dumps(report))
        bad=['[features]\nx = "y"\n','[features]\nx = ["missing"]\n','[features]\nBad = []\n',
             '[features]\nx = ["dep/feat"]\n','[profile.bench]\ninherits = "fast"\n',
             '[profile.Bench]\ninherits = "dev"\n','[profile.bench]\ninherits = "dev"\nopt = 1\n']
        for text in bad:
            with self.subTest(text=text):
                manifest.write_text(text+base)
                self.assertEqual(run(expected=1)['diagnostics'][0]['code'],'PKG0001')

    def test_h55_manifest_bounds_and_hostile_keys(self):
        """H5.5 security review: each count bound of `[features]` / `[profile]` / `[target.*]`
        is PKG0001 one past the bound; a hostile (escape / overlong) manifest or lock key is
        never echoed raw."""
        app=self.new('h55-app')
        manifest=app/'crux.toml'
        base=manifest.read_text()
        alias='windows-x64' if os.name=='nt' else 'linux-x64'
        check=lambda expected:self.invoke('build','--manifest-path',manifest,'--offline',expected=expected)
        over=[
            '[features]\n'+''.join('f%d = []\n'%i for i in range(1025)),
            '[features]\nbase = []\nmany = ['+','.join('"base"' for _ in range(1025))+']\n',
            ''.join('[profile.p%d]\ninherits = "dev"\n'%i for i in range(1025)),
            '[target.'+alias+']\nfeatures = ['+','.join('"+avx2"' for _ in range(257))+']\n']
        for text in over:
            with self.subTest(text=text[:40]):
                manifest.write_text(base+'\n'+text)
                self.assertEqual(check(1)['diagnostics'][0]['code'],'PKG0001')
        at=['[features]\n'+''.join('f%d = []\n'%i for i in range(1024)),
            ''.join('[profile.p%d]\ninherits = "dev"\n'%i for i in range(1024))]
        for text in at:
            with self.subTest(at=text[:40]):
                manifest.write_text(base+'\n'+text)
                check(0)
        escape='\\u001b[2J'
        hostile=[('["'+escape+'"]\nx = 1\n','PKG0901'),
                 ('["'+'k'*100+'"]\nx = 1\n','PKG0901'),
                 ('[dependencies.dep]\npath = "."\n"'+escape+'" = 1\n','PKG0901'),
                 ('[dependencies."'+escape+'"]\npath = "."\n','PKG0004')]
        for text,code in hostile:
            with self.subTest(hostile=text[:30]):
                manifest.write_text(base+'\n'+text)
                failed=check(1)
                self.assertEqual(failed['diagnostics'][0]['code'],code)
                shown=json.dumps(failed)
                self.assertNotIn('\\u001b',shown)
                self.assertNotIn('k'*65,shown)
        manifest.write_text(base)
        check(0)
        lock=app/'crux.lock'
        if lock.exists():
            good=lock.read_text()
            lock.write_text('"'+escape+'" = 1\n'+good)
            failed=self.invoke('build','--manifest-path',manifest,'--offline','--locked',expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0007')
            self.assertNotIn('\\u001b',json.dumps(failed))
            # Review fix: the locked package id in the identity diagnostic goes through the same
            # bounded printable-ASCII filter as the keys.
            ids=re.findall(r"id = '(p_[0-9a-f]+)'",good)
            self.assertTrue(ids,good)
            for what,hostile in (('escape','p_'+escape),('long','p_'+'k'*100)):
                with self.subTest(lock_id=what):
                    lock.write_text(good.replace("'"+ids[0]+"'",'"'+hostile+'"'))
                    failed=self.invoke('build','--manifest-path',manifest,'--offline','--locked',expected=1)
                    self.assertEqual(failed['diagnostics'][0]['code'],'PKG0007')
                    shown=json.dumps(failed)
                    self.assertNotIn('\\u001b',shown)
                    self.assertNotIn('k'*65,shown)
            lock.write_text(good)

    def test_dependency_features_lock_v2(self):
        """H5.3a slice 2: `dep/feature` entries + `[dependencies] features` / `default_features`
        resolve per package (diamond union, defaults off on one edge, cyclic tables); lock format
        2 records the default resolution (CLI choices never rewrite it); `--locked` fails on a
        manifest change; a feature toggle of the root rebuilds only the root's CGUs; manifest,
        lock and format-1 rejections are PKG0001 / PKG0007 without echoing the bad value."""
        lib=self.new('feat-lib',True)
        (lib/'crux.toml').write_text((lib/'crux.toml').read_text()+
            '\n[features]\ndefault = ["base"]\nbase = []\nsimd = []\nextra = ["loop_a"]\n'
            'loop_a = ["loop_b"]\nloop_b = ["loop_a"]\n')
        (lib/'src/lib.cx').write_text('''module lib;
pub fn value(): i32 {
    var code: i32 = 0;
    @build::feature("base") { code += 1; }
    @build::feature("simd") { code += 10; }
    @build::feature("extra") { code += 100; }
    return code;
}
''')
        mid=self.new('feat-mid',True)
        (mid/'crux.toml').write_text((mid/'crux.toml').read_text()+
            '\n[dependencies]\nfeat_lib = { path = "../feat-lib" }\n\n[features]\nm = []\n')
        (mid/'src/lib.cx').write_text('module lib;\npub fn value(): i32 {\n    var code: i32 = 0;\n'
                                      '    @build::feature("m") { code += 1; }\n    return code;\n}\n')
        app=self.new('feat-app')
        manifest=app/'crux.toml'
        base=manifest.read_text()
        tables=('\n[dependencies]\nfeat_lib = { path = "../feat-lib", features = ["simd"], '
                'default_features = false }\nfeat_mid = { path = "../feat-mid", features = ["m"] }\n'
                '\n[features]\ndefault = ["fast"]\nfast = ["feat_lib/extra"]\ngpu = []\n')
        manifest.write_text(base+tables)
        (app/'src/main.cx').write_text('''module main;
import feat_lib;
import feat_mid;
fn main(): i32 {
    var code: i32 = feat_lib::value() + feat_mid::value() * 50;
    @build::feature("gpu") { code += 1; }
    return code % 256;
}
''')
        timings=self.root/'features-timings.json'
        def run(*extra,expected):
            timings.unlink(missing_ok=True)
            return self.invoke('run','--manifest-path',manifest,'--offline','--timings',timings,*extra,
                               expected=expected)
        self.invoke('fetch','--manifest-path',manifest,'--offline')
        lock=app/'crux.lock'
        locked=lock.read_text()
        self.assertTrue(locked.startswith('format_version = 3'),locked[:40])
        import tomllib
        rows={row['name']:row for row in tomllib.loads(locked)['packages']}
        # Diamond: simd (app edge) + base (mid's default edge) + extra / loops (app's default fast).
        self.assertEqual(rows['feat-lib']['features'],['base','extra','loop_a','loop_b','simd'])
        self.assertEqual(rows['feat-mid']['features'],['m'])
        self.assertEqual(rows['feat-app']['features'],['fast'])
        run(expected=161) # 1 + 10 + 100 + 50
        run('--no-default-features',expected=61) # extra came only through app's fast
        run('--features','gpu',expected=162)
        # T9: the first gpu build rebuilds the app's unit only (lib / mid sets as by default).
        counters=json.loads(timings.read_text())['counters']
        self.assertEqual((counters['cgus_built'],counters['cgus_reused']),(1,2),counters)
        self.assertEqual(lock.read_text(),locked) # D-H5.6: CLI choices never rewrite the lock
        # A custom profile builds into its own directory.
        manifest.write_text(base+tables+'\n[profile.bench]\ninherits = "release"\n')
        run('--profile','bench',expected=161)
        self.assertTrue((app/'.crux/build/bench').is_dir())
        manifest.write_text(base+tables)
        run(expected=161)
        locked=lock.read_text()
        # --locked: a manifest change to a feature request is a stale lock.
        manifest.write_text(base+tables.replace('features = ["simd"], ',''))
        failed=self.invoke('build','--manifest-path',manifest,'--offline','--locked',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0007',failed)
        self.assertEqual(lock.read_text(),locked)
        run(expected=151) # without --locked the lock follows the manifest
        manifest.write_text(base+tables)
        run(expected=161)
        # Manifest rejections (bounded, value never echoed).
        long='x'*65
        bad=[('features = ["simd"]','features = ["nope"]'),
             ('fast = ["feat_lib/extra"]','fast = ["feat_lib/nope"]'),
             ('fast = ["feat_lib/extra"]','fast = ["other/extra"]'),
             ('fast = ["feat_lib/extra"]','fast = ["feat_lib/extra/x"]'),
             ('fast = ["feat_lib/extra"]','fast = ["feat_lib/'+long+'"]'),
             ('features = ["simd"]','features = ["'+long+'"]'),
             ('features = ["simd"]','features = "simd"'),
             ('features = ["simd"]','features = ['+','.join('"simd"' for _ in range(1025))+']'),
             ('default_features = false','default_features = "no"')]
        for old,new in bad:
            with self.subTest(new=new[:50]):
                manifest.write_text(base+tables.replace(old,new))
                failed=run(expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
                self.assertNotIn(long,json.dumps(failed))
        manifest.write_text(base+tables)
        run(expected=161)
        # Lock trust boundary: hostile `features` rows, a format-1 lock.
        good=lock.read_text()
        row=next(line for line in good.splitlines() if line.startswith('features') and "'m'" in line)
        for old,new in ((row,'features = "m"'),
                        (row,'features = [ '+', '.join('"m"' for _ in range(1025))+' ]'),
                        (row,'features = [ "'+long+'" ]'),
                        (row,'features = [ "base" ]'),
                        ('format_version = 3','format_version = 1')):
            with self.subTest(lock=new[:40]):
                self.assertIn(old,good)
                lock.write_text(good.replace(old,new,1))
                failed=self.invoke('build','--manifest-path',manifest,'--offline',expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0007',failed)
                self.assertNotIn(long,json.dumps(failed))
                if new=='format_version = 1':
                    self.assertIn('crux fetch',failed['diagnostics'][0]['message'])
        lock.write_text(good)
        # Per package: a dependency's conditions see its own declared set (E0804).
        (mid/'src/lib.cx').write_text('module lib;\npub fn value(): i32 {\n'
                                      '    @build::feature("fast") { return 1; }\n    return 0;\n}\n')
        self.assertIn('E0804',json.dumps(run(expected=1)))

    def test_build_test_condition_project(self):
        """V-016: `@build::test` imports, helpers, and tests pass `crux build`, `crux check`,
        `crux check --test`, and `crux test` cleanly; `--test` on `crux build` is rejected."""
        app = self.new('build-test-pkg')
        manifest = app / 'crux.toml'
        (app / 'src/main.cx').write_text('''module main;
@build::test import std::io;

@build::test fn helper(): i32 {
    return 9;
}
@target::not(build::test) fn mode(): i32 {
    return 1;
}
@build::test fn mode(): i32 {
    return 2;
}
fn main(): i32 {
    return mode();
}
@build::test test "uses_io_and_helper" {
    let _out = io::stdout();
    assert(helper() == 9);
    assert(mode() == 2);
}
''')
        self.invoke('build', '--manifest-path', manifest, '--offline')
        self.invoke('check', '--manifest-path', manifest, '--offline')
        self.invoke('check', '--manifest-path', manifest, '--offline', '--test')
        tested = self.invoke('test', '--manifest-path', manifest, '--offline')
        self.assertEqual(len(tested['test_cases']), 1, tested)
        self.assertEqual(tested['test_cases'][0]['name'], 'uses_io_and_helper')
        bad_build = self.invoke('build', '--manifest-path', manifest, '--offline', '--test', expected=1)
        self.assertEqual(bad_build['diagnostics'][0]['code'], 'PKG0001', bad_build)
        # `crux check --test` checks `@build::test` code that `crux check` excludes.
        (app / 'src/main.cx').write_text('''module main;
@build::test fn broken(): i32 {
    return "wrong";
}
fn main(): i32 {
    return 0;
}
''')
        self.invoke('check', '--manifest-path', manifest, '--offline')
        failed_test_check = self.invoke('check', '--manifest-path', manifest, '--offline', '--test',
                                        expected=1)
        self.assertIn('E0102', failed_test_check['compiler_report_json'], failed_test_check)

    def test_sanitize_project(self):
        """H1.5 slice 5c: `crux build|run|test --sanitize=` and `[profile.*] sanitize` reach
        cruxc (flag wins, `none` = off); each set is its own no-op record; a project run reports
        the D84 heap-overflow naming the Crux file:line; capabilities list the sets; bad values
        are PKG0001 (value never echoed)."""
        # The sets this build configured (CMake: CRUX_TEST_SANITIZERS, space-separated; empty =
        # no runtime captured): capabilities must list exactly those, and [] for a non-native target.
        configured=os.environ.get('CRUX_TEST_SANITIZERS','').split()
        caps=self.invoke('capabilities')
        self.assertEqual(caps['sanitizers'],configured,caps.get('sanitizers'))
        self.assertEqual(caps['debug_info'],['none','lines','full']) # H1.7
        self.assertIn('symbolize',caps['commands'])
        self.assertEqual(self.invoke('capabilities','--target','linux-arm64')['sanitizers'],[]) # not native here
        if 'address' not in configured:
            failed=self.invoke('build','--manifest-path',self.new('sanitize-none')/'crux.toml','--offline',
                               '--sanitize=address',expected=1)
            self.assertIn('E0816',failed['compiler_report_json'])
            return
        app=self.new('sanitize-app')
        (app/'src/main.cx').write_text('module main;\n\nstruct Item {\n    value: i32;\n}\n\nfn main(): i32 {\n'
                                       '    let item = new Item { value: 3 };\n    return item.value - 3;\n}\n')
        (app/'tests').mkdir(exist_ok=True)
        (app/'tests/alloc.cx').write_text((app/'src/main.cx').read_text())
        manifest=app/'crux.toml'
        base=manifest.read_text()
        exe=app/'.crux/build/dev'/('sanitize-app'+('.exe' if os.name=='nt' else ''))
        timings=self.root/'sanitize-timings.json'
        def build(*extra,expected=0):
            timings.unlink(missing_ok=True)
            return self.invoke('build','--manifest-path',manifest,'--offline','--timings',timings,'--debug=lines',
                               *extra,expected=expected)
        hit=lambda report:any(p['name']=='input_manifest' and p.get('cache_hit') for p in report['phases'])
        sanitized=lambda:b'__asan_report' in exe.read_bytes()
        self.assertFalse(hit(build())); self.assertFalse(sanitized())
        self.assertTrue(hit(build()))
        # D509 per set: the sanitized build misses, then hits; plain after it relinks, then hits.
        self.assertFalse(hit(build('--sanitize=address'))); self.assertTrue(sanitized())
        self.assertTrue(hit(build('--sanitize=address')))
        self.assertFalse(hit(build('--sanitize=none'))); self.assertFalse(sanitized())
        self.assertTrue(hit(build()))
        # The manifest profile picks the set; the flag wins over it.
        manifest.write_text(base+'\n[profile.dev]\nsanitize = "address"\n')
        self.assertFalse(hit(build())); self.assertTrue(sanitized())
        self.assertTrue(hit(build('--sanitize=address')))
        self.assertFalse(hit(build('--sanitize=none'))); self.assertFalse(sanitized())
        # D84 through crux run (profile set): the report names the Crux allocation line.
        env=dict(os.environ,CRUX_INTERNAL_RUNTIME_FAULT='heap-overflow')
        run=subprocess.run([str(TOOL),'run','--manifest-path',str(manifest),'--offline','--debug=lines','--format','json'],
                           cwd=self.root,capture_output=True,text=True,timeout=60*SLOW,env=env)
        self.assertNotEqual(run.returncode,0,run.stdout)
        stderr=json.loads(run.stdout)['program_stderr']
        self.assertIn('AddressSanitizer: heap-buffer-overflow',stderr)
        self.assertIn('main.cx:8',stderr)
        clean=self.invoke('run','--manifest-path',manifest,'--offline','--debug=lines')
        self.assertNotIn('AddressSanitizer',clean['program_stderr'])
        # crux test builds its programs with the profile's set too.
        run=subprocess.run([str(TOOL),'test','--manifest-path',str(manifest),'--offline','--debug=lines','--format','json'],
                           cwd=self.root,capture_output=True,text=True,timeout=60*SLOW,env=env)
        self.assertNotEqual(run.returncode,0,run.stdout)
        self.assertIn('alloc.cx:8',json.loads(run.stdout)['tests'][0]['stderr'])
        # Unbuilt sets reach cruxc (E0816); bad values stop in crux (PKG0001, value not echoed).
        # (`thread` builds on Linux hosts with the TSan runtime, R8.2.)
        if 'thread' not in os.environ.get('CRUX_TEST_SANITIZERS','').split():
            failed=build('--sanitize=thread',expected=1)
            self.assertIn('E0816',failed['compiler_report_json'])
        for flag in ('--sanitize=memory','--sanitize=','--sanitize=Address'):
            with self.subTest(flag=flag):
                failed=build(flag,expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
                # One list of spellings (sanitizer_names) feeds every message.
                for name in ('none','address','fuzzer','address,fuzzer','thread'):
                    self.assertIn(name,failed['diagnostics'][0]['message'])
        failed=self.invoke('check','--manifest-path',manifest,'--offline','--sanitize=address',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        self.invoke('check','--manifest-path',manifest,'--offline') # profile set never reaches cruxc check
        for value in ('"memory"','3','"ADDRESS"','"address "'):
            with self.subTest(value=value):
                manifest.write_text(base+'\n[profile.dev]\nsanitize = '+value+'\n')
                failed=build(expected=1)
                message=failed['diagnostics'][0]['message']
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
                self.assertNotIn('memory',message); self.assertNotIn('ADDRESS',message)
                self.assertIn('"thread"',message); self.assertIn('"address,fuzzer"',message)

    def test_fuzz_project(self):
        """H1.5 slice 5e (D518): fuzzer sets build only through `crux fuzz MODULE::FN` (build / run /
        test refuse a flag or profile fuzzer set, PKG0001); `crux fuzz` takes only fuzzer sets and
        one well-formed target; with a fuzzer set configured it builds, keeps the corpus in
        target/fuzz/main.parse/corpus and finds the planted P0001 within 60 s."""
        configured=os.environ.get('CRUX_TEST_SANITIZERS','').split()
        self.assertIn('fuzz',self.invoke('capabilities')['commands'])
        app=self.new('fuzz-app')
        (app/'src/main.cx').write_text('module main;\n\nfn parse(data: Slice<u8>) {\n'
                                       '    if (data.len() > 2) {\n        if (data[0] == 70) {\n'
                                       '            if (data[1] == 85) {\n                if (data[2] == 90) {\n'
                                       '                    var n: u8 = 255;\n                    n += data[0];\n'
                                       '                }\n            }\n        }\n    }\n}\n\n'
                                       'fn main(): i32 {\n    return 0;\n}\n')
        manifest=app/'crux.toml'
        base=manifest.read_text()
        def refused(*args,needle):
            failed=self.invoke(*args,'--manifest-path',manifest,'--offline',expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
            self.assertIn(needle,failed['diagnostics'][0]['message'])
        for command in ('build','run','test'):
            for flag in ('--sanitize=fuzzer','--sanitize=address,fuzzer'):
                with self.subTest(command=command,flag=flag):
                    refused(command,flag,needle='crux fuzz')
        manifest.write_text(base+'\n[profile.dev]\nsanitize = "address,fuzzer"\n')
        refused('build',needle='crux fuzz')
        manifest.write_text(base)
        refused('fuzz','main::parse','--sanitize=address',needle='fuzzer')
        refused('fuzz','main::parse','--sanitize=none',needle='fuzzer')
        for bad in ((),('parse',),('main::',),('::parse',),('main:parse',),('a/b::c',),('main::parse','x::y')):
            with self.subTest(target=bad):
                refused('fuzz',*bad,needle='MODULE::FN')
        refused('build','--','-runs=1',needle='does not apply')
        fuzz_sets=[s for s in configured if 'fuzzer' in s]
        if not fuzz_sets:
            return
        # Another module's target is cruxc's E0005 (root module only in H1.5).
        failed=self.invoke('fuzz','helper::parse','--manifest-path',manifest,'--offline',expected=1)
        self.assertIn('E0005',failed['compiler_report_json'])
        run=subprocess.run([str(TOOL),'fuzz','main::parse','--manifest-path',str(manifest),'--offline',
                            '--format','json','--','-max_total_time=60','-seed=1'],
                           cwd=self.root,capture_output=True,text=True,timeout=180*SLOW)
        self.assertNotEqual(run.returncode,0,run.stdout[-2000:])
        report=json.loads(run.stdout)
        self.assertIn('P0001',report['program_stderr'],report['program_stderr'][-2000:])
        self.assertIn('main.cx:9',report['program_stderr'])
        self.assertTrue((app/'target/fuzz/main.parse/corpus').is_dir())
        self.assertTrue(any((app/'target/fuzz/main.parse/artifacts').glob('crash-*')))
        exe=app/'.crux/build/fuzz-dev'/('main.parse'+('.exe' if os.name=='nt' else ''))
        self.assertTrue(exe.is_file())
        # Text mode (5f, review carry 5e): the fuzzer inherits crux's stdio, so libFuzzer's
        # `INFO:` / `#N` lines arrive while it still runs (5e captured them until exit).
        (app/'src/main.cx').write_text('module main;\n\nfn parse(data: Slice<u8>) {\n}\n\n'
                                       'fn main(): i32 {\n    return 0;\n}\n')
        import time
        live=subprocess.Popen([str(TOOL),'fuzz','main::parse','--manifest-path',str(manifest),'--offline',
                               '--','-max_total_time=15','-seed=1'],
                              cwd=self.root,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
        try:
            seen=[]
            while not any(line.startswith('INFO:') for line in seen):
                line=live.stdout.readline()
                if not line:
                    break
                seen.append(line)
            first=time.monotonic()
            rest,_=live.communicate(timeout=180*SLOW)
            ended=time.monotonic()
        finally:
            if live.poll() is None:
                live.kill()
        # The first INFO: line comes at fuzzer start, ~15 s before the run ends; captured output
        # (5e) arrived all at once at exit.
        self.assertGreater(ended-first,5,'fuzzer output arrived only at exit:\n'+''.join(seen)[-2000:])
        self.assertEqual(live.returncode,0,rest[-2000:])
        output=''.join(seen)+rest
        self.assertRegex(output,r'(?m)^#\d+',output[-2000:])
        self.assertIn('Done',output)

    def test_json_fuzz_target(self):
        """J5: tests/fuzz/json/main.cx (std::json parser fuzz target) builds as a plain program
        and replays every JSONTestSuite case (the seed corpus) without a panic; with a fuzzer
        sanitizer set configured, `crux fuzz main::parse` also runs it 20000 times from that
        corpus and must find nothing."""
        repo=Path(__file__).resolve().parents[1]
        suite=repo/'third_party/JSONTestSuite/test_parsing'
        app=self.new('json-fuzz')
        shutil.copyfile(repo/'tests/fuzz/json/main.cx',app/'src/main.cx')
        manifest=app/'crux.toml'
        self.invoke('build','--manifest-path',manifest,'--offline',timeout=120)
        exe=next((app/'.crux/build/dev').glob('*.exe' if os.name=='nt' else 'json-fuzz'))
        cases=sorted(p.name for p in suite.glob('*.json'))
        self.assertEqual(len(cases),318)
        # Relative names keep the Windows command line short; a panic exits non-zero.
        replay=subprocess.run([str(exe),*cases],cwd=suite,capture_output=True,text=True,timeout=60*SLOW)
        self.assertEqual(replay.returncode,0,replay.stderr[-2000:])
        configured=os.environ.get('CRUX_TEST_SANITIZERS','').split()
        if not any('fuzzer' in s for s in configured):
            return
        corpus=app/'corpus'
        corpus.mkdir()
        for name in cases:
            shutil.copyfile(suite/name,corpus/name)
        run=subprocess.run([str(TOOL),'fuzz','main::parse','--sanitize=address,fuzzer','--manifest-path',
                            str(manifest),'--offline','--format','json','--','-runs=20000','-seed=1',
                            '-max_len=4096',str(corpus)],
                           cwd=self.root,capture_output=True,text=True,timeout=300*SLOW)
        self.assertEqual(run.returncode,0,run.stdout[-2000:])

    def test_sql_sqltext_fuzz_target(self):
        """N0.7: tests/fuzz/sql_sqltext/main.cx (std::sql::wire::sqltext `?` lexer fuzz target)
        builds as a plain program and replays its seed corpus (every quote / comment form, `??`,
        native `$n`, unterminated text) without a panic; with a fuzzer sanitizer set configured,
        `crux fuzz main::parse` also runs it 20000 times from those seeds and must find nothing."""
        repo=Path(__file__).resolve().parents[1]
        seeds=repo/'tests/fuzz/sql_sqltext/seeds'
        app=self.new('sqltext-fuzz')
        shutil.copyfile(repo/'tests/fuzz/sql_sqltext/main.cx',app/'src/main.cx')
        manifest=app/'crux.toml'
        self.invoke('build','--manifest-path',manifest,'--offline',timeout=120)
        exe=next((app/'.crux/build/dev').glob('*.exe' if os.name=='nt' else 'sqltext-fuzz'))
        cases=sorted(p.name for p in seeds.glob('*.sql'))
        self.assertGreaterEqual(len(cases),6)
        replay=subprocess.run([str(exe),*cases],cwd=seeds,capture_output=True,text=True,timeout=60*SLOW)
        self.assertEqual(replay.returncode,0,replay.stderr[-2000:])
        configured=os.environ.get('CRUX_TEST_SANITIZERS','').split()
        if not any('fuzzer' in s for s in configured):
            return
        corpus=app/'corpus'
        corpus.mkdir()
        for name in cases:
            shutil.copyfile(seeds/name,corpus/name)
        run=subprocess.run([str(TOOL),'fuzz','main::parse','--sanitize=address,fuzzer','--manifest-path',
                            str(manifest),'--offline','--format','json','--','-runs=20000','-seed=1',
                            '-max_len=512',str(corpus)],
                           cwd=self.root,capture_output=True,text=True,timeout=300*SLOW)
        self.assertEqual(run.returncode,0,run.stdout[-2000:])

    def test_noop_build_runs_in_crux(self):
        """P1c 15 (D70): crux runs cruxc's no-op check (src/noop.hpp) in process. A hit spawns no
        compiler (phase `input_manifest`, no `compiler_build_and_link`), never maps LLVM, writes
        the timings and report a cruxc hit writes, and `run` / `test` execute the program. Parity:
        in every no-op case its decision equals cruxc's for the same state
        (CRUX_INTERNAL_NOOP=spawn hands the decision to cruxc)."""
        import shutil
        app=self.new('noop-app')
        library=self.new('noop-lib',True)
        self.invoke('add','dep','--path',library,'--manifest-path',app/'crux.toml')
        (library/'src/lib.cx').write_text('module lib; pub fn v():i32{return 10;}')
        (app/'src/math.cx').write_text('module math; pub fn twice(x:i32):i32{return 2*x;}')
        (app/'src/main.cx').write_text('module main; import dep; import math::twice; fn main():i32{return dep::v()+twice(1);}')
        timings=self.root/'timings.json'
        spawn={**os.environ,'CRUX_INTERNAL_NOOP':'spawn'}
        def build(*extra,env=None,expected=0,command='build'):
            timings.unlink(missing_ok=True)
            return self.invoke(command,'--manifest-path',app/'crux.toml','--offline','--timings',timings,*extra,
                               expected=expected,env=env)
        def phases(report):
            return [phase['name'] for phase in report['phases']]
        def stages():
            return set(json.loads(timings.read_text())['milliseconds']) if timings.exists() else None
        def decide(expected=0,env=None):
            """crux's hit / miss for the current state, asserted equal to cruxc's."""
            report=build(env=env,expected=expected)
            if 'input_manifest' not in phases(report):
                # crux missed and spawned cruxc, which decided on the same state: a miss too.
                self.assertIn('compiler_build_and_link',phases(report))
                self.assertNotEqual(stages(),{'input_manifest'},'cruxc hit where crux missed')
                return False
            self.assertNotIn('compiler_build_and_link',phases(report))
            data=json.loads(timings.read_text())
            self.assertTrue(data['cache_hit']); self.assertFalse(data['llvm_loaded'])
            self.assertEqual(set(data['milliseconds']),{'input_manifest'})
            self.assertEqual(data['counters']['processes_spawned'],0)
            # A hit changes nothing: cruxc on the same state hits too, with the same report.
            spawned=build(env={**(env or os.environ),'CRUX_INTERNAL_NOOP':'spawn'})
            self.assertIn('compiler_build_and_link',phases(spawned))
            # P2 a0: the spawned cruxc also reports the driver's pre-spawn work as stage `driver`.
            self.assertEqual(stages(),{'input_manifest','driver'},'crux hit where cruxc missed')
            self.assertEqual(report['compiler_report_json'],spawned['compiler_report_json'])
            self.assertEqual(report['compiler_stderr'],spawned['compiler_stderr'])
            return True
        self.assertFalse(decide())
        self.assertTrue(decide())
        report=build(command='run',expected=12)
        self.assertEqual(phases(report)[-2:],['input_manifest','execution'])
        # Human output: the same text as cruxc's hit.
        def human(env=None):
            run=subprocess.run([str(TOOL),'build','--manifest-path',str(app/'crux.toml'),'--offline'],cwd=self.root,
                               capture_output=True,text=True,timeout=45*SLOW,env=env)
            self.assertEqual(run.returncode,0,run.stdout+run.stderr)
            return run.stdout,run.stderr
        self.assertEqual(human(),human(spawn))
        self.assertIn('(cache hit)',human()[0])
        # Context: toolchain environment and test-only limits (cruxc reads them, so crux does).
        for name,value in (('LIB',os.environ.get('LIB','')+os.pathsep+str(self.root)),
                           ('CRUX_INTERNAL_LINK_RSP_THRESHOLD','0'),
                           ('CRUX_INTERNAL_STACK_SIZE','1073741824')):
            env={**os.environ,name:value}
            self.assertFalse(decide(env=env),name)
            self.assertTrue(decide(env=env),name)
            self.assertFalse(decide(),name)
            self.assertTrue(decide(),name)
        # Touch only: same bytes -> hit. Edit with the mtime restored -> miss.
        lib=library/'src/lib.cx'
        os.utime(lib,None)
        self.assertTrue(decide())
        stamp=lib.stat()
        lib.write_text('module lib; pub fn v():i32{return 20;}')
        os.utime(lib,ns=(stamp.st_atime_ns,stamp.st_mtime_ns))
        self.assertFalse(decide())
        self.assertTrue(decide())
        self.invoke('run','--manifest-path',app/'crux.toml','--offline',expected=22)
        # SA.11: a `.crn` file is no compiler input (legacy loader path cut): still a no-op.
        # A module shadowing a symbol import is a recorded probe.
        stray=app/'src/math.crn'
        stray.write_text('module math; pub fn twice(x:i32):i32{return 3*x;}')
        self.assertTrue(decide())
        stray.unlink()
        shadow=app/'src/math/twice.cx'
        shadow.parent.mkdir()
        shadow.write_text('module math::twice; pub fn other():i32{return 0;}')
        self.assertFalse(decide(expected=1))
        shutil.rmtree(shadow.parent)
        self.assertTrue(decide())
        # The source plan: a new dependency alias changes it.
        self.invoke('add','again','--path',library,'--manifest-path',app/'crux.toml')
        self.assertFalse(decide())
        self.assertTrue(decide())
        # `crux test` checks in process too.
        (app/'tests').mkdir()
        (app/'tests/answer.cx').write_text('module answer; import dep; fn main():i32{if(dep::v()==20){return 0;}return 1;}')
        self.assertNotIn('input_manifest',phases(self.invoke('test','--manifest-path',app/'crux.toml','--offline')))
        report=self.invoke('test','--manifest-path',app/'crux.toml','--offline')
        self.assertEqual(phases(report)[-2:],['input_manifest','execution'])
        self.assertEqual(report['tests'][0]['exit_code'],0)

    def test_crux_explain_cache(self):
        """crux build --explain-cache prints [cache] noop and CGU reasons while keeping JSON clean."""
        app=self.new('explain-app')
        (app/'src/main.cx').write_text('module main; fn main():i32{return 5;}')
        cold=self.invoke('build','--manifest-path',app/'crux.toml','--offline','--explain-cache')
        self.assertIn('[cache] no input manifest',cold['compiler_stderr'])
        self.assertIn('[cache] no cgu manifest',cold['compiler_stderr'])
        hit=self.invoke('build','--manifest-path',app/'crux.toml','--offline','--explain-cache')
        self.assertIn('[cache] noop manifest hit',hit['compiler_stderr'])
        self.assertIn('[cache] object_bytes_reused=0 object_digest_hits=0 object_bytes_streamed=0',
                      hit['compiler_stderr'])
        (app/'src/main.cx').write_text('module main; fn main():i32{return 6;}')
        miss=self.invoke('build','--manifest-path',app/'crux.toml','--offline','--explain-cache')
        self.assertIn('[cache] source/vendor file changed or exceeded limit:',miss['compiler_stderr'])
        self.assertIn('key miss',miss['compiler_stderr'])
        self.assertEqual(miss['compiler_stderr'].count('[cache] object_bytes_reused='), 1)

    def test_noop_miss_hint_skips_cruxc_check(self):
        """P2 b1: crux's in-process no-op miss tells the cruxc it spawns
        (CRUX_INTERNAL_NOOP_CHECKED=miss), which then skips its own repeat of the check (no stage
        `input_manifest`). Without crux's check (CRUX_INTERNAL_NOOP=spawn) cruxc checks itself. A
        wrong hint only costs the rebuild path: on an unchanged state the build still succeeds,
        reuses every object and the program is right."""
        app=self.new('hint-app')
        (app/'src/main.cx').write_text('module main; fn main():i32{return 9;}')
        timings=self.root/'timings.json'
        def build(env=None,command='build',expected=0):
            timings.unlink(missing_ok=True)
            report=self.invoke(command,'--manifest-path',app/'crux.toml','--offline','--timings',timings,
                               env=env,expected=expected)
            return report,json.loads(timings.read_text())
        _,data=build()
        self.assertNotIn('input_manifest',data['milliseconds'])
        (app/'src/main.cx').write_text('module main; fn main():i32{return 8;}')
        _,data=build(env={**os.environ,'CRUX_INTERNAL_NOOP':'spawn'})
        self.assertIn('input_manifest',data['milliseconds'])
        _,data=build(env={**os.environ,'CRUX_INTERNAL_NOOP':'spawn','CRUX_INTERNAL_NOOP_CHECKED':'miss'})
        self.assertNotIn('input_manifest',data['milliseconds'])
        self.assertEqual(data['counters'].get('cgus_built',0),0)
        build(command='run',expected=8)

    def test_incremental_kill_switch_and_verify(self):
        """P2 b8: `crux build --no-incremental` skips crux's own no-op and passes the switch to
        cruxc (nothing reused); `--verify-incremental` reaches cruxc, whose clean shadow build
        matches and leaves its temp directory empty."""
        app=self.new('kill-app')
        (app/'src/main.cx').write_text('module main; fn main():i32{return 9;}')
        timings=self.root/'timings.json'
        temp=self.root/'verify-tmp'; temp.mkdir()
        env={**os.environ,'TMP':str(temp),'TEMP':str(temp),'TMPDIR':str(temp)}
        def build(*extra):
            timings.unlink(missing_ok=True)
            report=self.invoke('build','--manifest-path',app/'crux.toml','--offline','--timings',timings,*extra,env=env)
            return report,json.loads(timings.read_text())
        build()
        report,data=build('--no-incremental')
        self.assertNotIn('input_manifest',[phase['name'] for phase in report['phases']])
        self.assertEqual(data['counters']['cgus_reused'],0)
        self.assertGreater(data['counters']['cgus_built'],0)
        report,_=build('--verify-incremental')
        self.assertIn('--verify-incremental: matches a clean build',report['compiler_stderr'])
        self.assertEqual(list(temp.iterdir()),[])
        # CRUX_VERIFY_INCREMENTAL=1 is the flag's alias: the unchanged rebuild skips crux's own
        # no-op too, so cruxc runs and compares (no silent no-op hit with nothing compared). The
        # default Windows debug build skips cruxc's no-op under verify (D-P2.57): "(1 CGUs)" there.
        build() # a plain build records the no-op state first
        timings.unlink(missing_ok=True)
        report=self.invoke('build','--manifest-path',app/'crux.toml','--offline','--timings',timings,
                           env={**env,'CRUX_VERIFY_INCREMENTAL':'1'})
        self.assertNotIn('input_manifest',[phase['name'] for phase in report['phases']])
        self.assertIn('matches a clean build',report['compiler_stderr'])
        self.assertEqual(list(temp.iterdir()),[])

    def test_build_timings_cannot_overwrite_metadata(self):
        app=self.new('app')
        self.invoke('build','--manifest-path',app/'crux.toml','--offline')
        metadata={name:(app/name).read_bytes() for name in ('crux.toml','crux.lock')}
        for name in metadata:
            for command in ('build','run'):
                failed=self.invoke(command,'--manifest-path',app/'crux.toml','--offline','--timings',app/name,expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
                for kept,data in metadata.items():
                    self.assertEqual((app/kept).read_bytes(),data,(command,name,kept))

    def test_committed_example_lock_checks_offline(self):
        examples=Path(__file__).resolve().parents[1]/'examples/packages'
        copy=self.root/'packages'
        shutil.copytree(examples,copy,ignore=shutil.ignore_patterns('.crux'))
        self.invoke('check','--manifest-path',copy/'vortex-packer/crux.toml','--locked','--offline')

    def test_c_abi_integration_is_unavailable(self):
        caps=self.invoke('capabilities')
        self.assertIn('C_ABI_execution',caps['unsupported'])
        self.skipTest('C ABI execution is not implemented; no Crux-to-C call is counted as passed')

    def manifest_limit(self,app,expected=1):
        # The 256 MiB bound, lowered to 1 MiB by the test-only override.
        failed=self.invoke('check','--manifest-path',app/'crux.toml','--offline',expected=expected,
                           env=self.limited_metadata(1024*1024))
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        self.assertIn('1048576-byte metadata limit',failed['diagnostics'][0]['message'])

    def test_manifest_over_limit_is_refused(self):
        app=self.new('large-manifest')
        manifest=app/'crux.toml'
        manifest.write_bytes(manifest.read_bytes()+b'#'*(1024*1024))
        self.manifest_limit(app)

    @unittest.skipUnless(sys.platform.startswith('linux'),'needs a /proc file that reports size 0')
    def test_manifest_limit_counts_bytes_read(self):
        # /proc/kallsyms reports st_size 0 but holds megabytes: the stat-based check passed it,
        # so the whole file was read before the limit applied.
        with open('/proc/kallsyms','rb') as kallsyms:
            if len(kallsyms.read(1024*1024+1))<=1024*1024:
                self.skipTest('/proc/kallsyms is under 1 MiB here')
        app=self.new('proc-manifest')
        (app/'crux.toml').unlink()
        os.symlink('/proc/kallsyms',app/'crux.toml')
        self.manifest_limit(app)

    def test_vg_g1b_bench_runner_and_ab(self):
        app = self.new('bench-app')
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import std::hint;\n'
            'import std::test;\n'
            'fn main(): i32 { return 0; }\n'
            'bench "sum_loop" (b: &mut test::Bencher) {\n'
            '    b.bytes(64);\n'
            '    var seed: u64 = 1;\n'
            '    while (b.next()) {\n'
            '        var acc: u64 = seed;\n'
            '        for (i in 0..32) {\n'
            '            acc = acc +% hint::black_box((i as u64) * 3 + 1);\n'
            '        }\n'
            '        seed = hint::black_box(acc);\n'
            '    }\n'
            '}\n'
        )
        # D-GX.2: `crux test` smoke-runs each `bench` once (N=1).
        test_rep = self.invoke('test', '--manifest-path', app / 'crux.toml', '--offline')
        self.assertEqual(test_rep['test_summary'], {'passed': 1, 'failed': 0, 'skipped': 0, 'filtered': 0})
        self.assertEqual(test_rep['test_cases'][0]['name'], 'bench sum_loop')

        # `crux bench --json --save <file>` builds release, calibrates, collects samples.
        saved_json = self.root / 'saved-bench.json'
        bench_rep = self.invoke('bench', 'sum_loop', '--manifest-path', app / 'crux.toml',
                                '--offline', '--save', str(saved_json))
        self.assertEqual(len(bench_rep['bench_cases']), 1, bench_rep)
        row = bench_rep['bench_cases'][0]
        self.assertEqual(row['module'], 'main')
        self.assertEqual(row['name'], 'sum_loop')
        self.assertEqual(row['samples'], 25)
        self.assertGreater(row['iters_per_sample'], 0)
        self.assertGreater(row['median_ns'], 0.0)
        self.assertGreaterEqual(row['p95_ns'], row['median_ns'])
        self.assertGreater(row['mb_per_sec'], 0.0)
        self.assertTrue(saved_json.exists())

        # `crux bench --ab <other_bin> --max-ratio`: pass on loose threshold, fail on impossible threshold.
        built_bin = app / '.crux/build/release/bench/bench-app-bench.exe'
        other_bin = self.root / 'other-bench.exe'
        if os.name != 'nt':
            built_bin = app / '.crux/build/release/bench/bench-app-bench'
            other_bin = self.root / 'other-bench'
        shutil.copy2(built_bin, other_bin)
        ab_ok = self.invoke('bench', 'sum_loop', '--manifest-path', app / 'crux.toml',
                            '--offline', '--ab', str(other_bin), '--max-ratio', '10.0')
        ab_row = ab_ok['bench_cases'][0]
        self.assertIsNotNone(ab_row['ratio_median'], ab_row)
        self.assertLessEqual(ab_row['ratio_min'], ab_row['ratio_median'])
        self.assertGreaterEqual(ab_row['ratio_max'], ab_row['ratio_median'])

        self.invoke('bench', 'sum_loop', '--manifest-path', app / 'crux.toml',
                    '--offline', '--ab', str(other_bin), '--max-ratio', '0.0001', expected=1)

    def test_vg_g3a_c_source_c_tier(self):
        import tomllib
        app = self.new('csource-c')
        (app / 'vendor_c/include').mkdir(parents=True)
        (app / 'vendor_c/LICENSE').write_text('MIT License\n')
        (app / 'vendor_c/include/calc.h').write_text(
            '#pragma once\n'
            'int calc_add(int a, int b);\n'
        )
        (app / 'vendor_c/include/bias.h').write_text('#define EXTRA_VAL 0\n')
        (app / 'vendor_c/calc.c').write_text(
            '#include "calc.h"\n'
            '#include "bias.h"\n'
            'int calc_add(int a, int b) { return a + b + CALC_BIAS + EXTRA_VAL; }\n'
        )
        (app / 'vendor_opt').mkdir(parents=True)
        (app / 'vendor_opt/opt.c').write_text('int opt_fn(void) { return 7; }\n')

        dep_a = self.new('dep-a', library=True)
        (dep_a / 'shared_src').mkdir(parents=True)
        (dep_a / 'shared_src/s.c').write_text('int shared_helper(void) { return 3; }\n')
        (dep_a / 'crux.toml').write_text(
            '[package]\nname = "dep-a"\nversion = "0.1.0"\n'
            '[c-source.shared_s]\npath = "shared_src"\nfiles = ["s.c"]\n'
        )
        dep_b = self.new('dep-b', library=True)
        (dep_b / 'shared_src').mkdir(parents=True)
        (dep_b / 'shared_src/s.c').write_text('int shared_helper(void) { return 3; }\n')
        # git+rev/path uniqueness uses hash; let's test same-spec dedup through a common shared crate
        dep_b_manifest = dep_b / 'crux.toml'
        dep_b_manifest.write_text(
            '[package]\nname = "dep-b"\nversion = "0.1.0"\n'
            '[dependencies]\ndep_a = { path = "../dep-a" }\n'
        )

        (app / 'crux.toml').write_text(
            '[package]\nname = "csource-c"\nversion = "0.1.0"\n\n'
            '[dependencies]\n'
            'dep_a = { path = "../dep-a" }\n'
            'dep_b = { path = "../dep-b" }\n\n'
            '[features]\n'
            'extra = []\n\n'
            '[c-source.calc]\n'
            'lang = "c"\n'
            'std = "c11"\n'
            'path = "vendor_c"\n'
            'files = ["calc.c"]\n'
            'includes = ["include"]\n'
            'defines = { CALC_BIAS = "10" }\n'
            'headers = ["include/calc.h"]\n'
            'module = "calc"\n'
            'license = "MIT"\n'
            'notice = "LICENSE"\n\n'
            '[c-source.opt_c]\n'
            'path = "vendor_opt"\n'
            'files = ["opt.c"]\n'
            'feature = "extra"\n'
        )
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import calc;\n'
            'fn main(): i32 {\n'
            '    unsafe { return calc::calc_add(20, 12); }\n'
            '}\n'
        )
        # 1. Build & run: feature gate keeps opt_c out; calc compiles, binds, links, returns 42.
        self.invoke('run', '--manifest-path', app / 'crux.toml', '--offline', expected=42)
        self.assertFalse((app / '.crux/c-source/opt_c').exists())
        lock_data = tomllib.loads((app / 'crux.lock').read_text())
        self.assertEqual(lock_data['format_version'], 3)
        cs_rows = {r['name']: r for r in lock_data.get('c_source', [])}
        self.assertEqual(cs_rows['calc']['license'], 'MIT')
        self.assertEqual(cs_rows['calc']['notice'], 'LICENSE')

        # 2. Header change tracked via depfile (crux-cobj-1) invalidates cache and relinks.
        (app / 'vendor_c/include/bias.h').write_text('#define EXTRA_VAL 5\n')
        self.invoke('run', '--manifest-path', app / 'crux.toml', '--offline', expected=47)

        # 3. Feature gate open compiles opt_c cleanly.
        self.invoke('build', '--manifest-path', app / 'crux.toml', '--offline',
                    '--features', 'extra', expected=0)
        self.assertTrue((app / '.crux/c-source/opt_c/libopt_c.a').is_file())

        # 4. Clash check (D-GX.16): same [c-source.shared_s] name with different spec fails PKG0001.
        dep_b_manifest.write_text(
            '[package]\nname = "dep-b"\nversion = "0.1.0"\n'
            '[dependencies]\ndep_a = { path = "../dep-a" }\n'
            '[c-source.shared_s]\npath = "shared_src"\nfiles = ["s.c"]\ndefines = { DIFF = "1" }\n'
        )
        clash = self.invoke('build', '--manifest-path', app / 'crux.toml', '--offline', expected=1)
        self.assertEqual(clash['diagnostics'][0]['code'], 'PKG0001', clash)

    def test_vg_g3a_c_source_security_bounds(self):
        app = self.new('csource-sec')
        (app / 'csrc').mkdir(parents=True)
        (app / 'csrc/ok.c').write_text('int ok_fn(void) { return 1; }\n')
        (app / 'src/main.cx').write_text('module main;\nfn main(): i32 { return 0; }\n')

        bad_manifests = [
            ('raw_cflags', '[c-source.bad]\npath = "csrc"\nfiles = ["ok.c"]\ncflags = ["-fplugin=x"]\n'),
            ('bad_std', '[c-source.bad]\npath = "csrc"\nstd = "gnu11"\nfiles = ["ok.c"]\n'),
            ('dotdot_file', '[c-source.bad]\npath = "csrc"\nfiles = ["../ok.c"]\n'),
            ('leading_dash', '[c-source.bad]\npath = "csrc"\nfiles = ["-ok.c"]\n'),
            ('bad_def_key', '[c-source.bad]\npath = "csrc"\nfiles = ["ok.c"]\ndefines = { "1BAD" = "1" }\n'),
            ('huge_def_val', f'[c-source.bad]\npath = "csrc"\nfiles = ["ok.c"]\ndefines = {{ X = "{"A"*1025}" }}\n'),
        ]
        for label, section in bad_manifests:
            with self.subTest(case=label):
                (app / 'crux.toml').write_text(
                    '[package]\nname = "csource-sec"\nversion = "0.1.0"\n' + section
                )
                rep = self.invoke('build', '--manifest-path', app / 'crux.toml', '--offline', expected=1)
                self.assertEqual(rep['diagnostics'][0]['code'], 'PKG0001', (label, rep))

        # Outside header include caught by depfile confinement check.
        (app / 'outside_secret.h').write_text('#define SECRET 99\n')
        (app / 'csrc/esc.c').write_text('#include "../outside_secret.h"\nint f(void) { return SECRET; }\n')
        (app / 'crux.toml').write_text(
            '[package]\nname = "csource-sec"\nversion = "0.1.0"\n'
            '[c-source.esc]\npath = "csrc"\nfiles = ["esc.c"]\n'
        )
        rep = self.invoke('build', '--manifest-path', app / 'crux.toml', '--offline', expected=1)
        self.assertEqual(rep['diagnostics'][0]['code'], 'PKG0001', rep)

        # Symlink escape in files refused.
        sym = app / 'csrc/link.c'
        sym.symlink_to(app / 'outside_secret.h')
        (app / 'crux.toml').write_text(
            '[package]\nname = "csource-sec"\nversion = "0.1.0"\n'
            '[c-source.sym]\npath = "csrc"\nfiles = ["link.c"]\n'
        )
        rep = self.invoke('build', '--manifest-path', app / 'crux.toml', '--offline', expected=1)
        self.assertIn(rep['diagnostics'][0]['code'], ('PKG0001', 'PKG0002', 'PKG0003'), rep)

        # Lock tamper on [[c_source]] refused with PKG0007.
        sym.unlink()
        (app / 'crux.toml').write_text(
            '[package]\nname = "csource-sec"\nversion = "0.1.0"\n'
            '[c-source.good]\npath = "csrc"\nfiles = ["ok.c"]\n'
        )
        self.invoke('build', '--manifest-path', app / 'crux.toml', '--offline', expected=0)
        lock_file = app / 'crux.lock'
        lock_file.write_text(lock_file.read_text() + '\n[[c_source]]\nname = "1bad"\nsource = "git"\n')
        rep = self.invoke('build', '--manifest-path', app / 'crux.toml', '--offline', expected=1)
        self.assertEqual(rep['diagnostics'][0]['code'], 'PKG0007', rep)

    def test_vg_g3b_c_source_cpp_tier(self):
        app = self.new('csource-cpp')
        (app / 'cpp_lib/include').mkdir(parents=True)
        (app / 'cpp_lib/include/bridge.h').write_text(
            '#pragma once\n'
            '#ifdef __cplusplus\n'
            'extern "C" {\n'
            '#endif\n'
            'int cpp_vec_sum(void);\n'
            '#ifdef __cplusplus\n'
            '}\n'
            '#endif\n'
        )
        (app / 'cpp_lib/bridge.cpp').write_text(
            '#include "bridge.h"\n'
            '#include <vector>\n'
            'int cpp_vec_sum(void) {\n'
            '    std::vector<int> xs{10, 20, CPP_TAIL};\n'
            '    int total = 0;\n'
            '    for (int v : xs) total += v;\n'
            '    return total;\n'
            '}\n'
        )
        (app / 'crux.toml').write_text(
            '[package]\nname = "csource-cpp"\nversion = "0.1.0"\n\n'
            '[c-source.bridge]\n'
            'lang = "c++"\n'
            'std = "c++17"\n'
            'path = "cpp_lib"\n'
            'files = ["bridge.cpp"]\n'
            'includes = ["include"]\n'
            'defines = { CPP_TAIL = "12" }\n'
            'headers = ["include/bridge.h"]\n'
            'module = "cppbridge"\n'
        )
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import cppbridge;\n'
            'fn main(): i32 {\n'
            '    unsafe { return cppbridge::cpp_vec_sum(); }\n'
            '}\n'
        )
        self.invoke('run', '--manifest-path', app / 'crux.toml', '--offline', expected=42)

    @unittest.skipUnless(platform.machine().lower() in ('amd64', 'x86_64', 'x64'),
                         'requires x86_64 host for <immintrin.h>')
    def test_c_source_simd_immintrin_links_on_host(self):
        app = self.new('csource-simd')
        (app / 'simd_lib/include').mkdir(parents=True)
        (app / 'simd_lib/include/simd.h').write_text(
            '#pragma once\n'
            '#ifdef __cplusplus\n'
            'extern "C" {\n'
            '#endif\n'
            'int simd_add_f32(void);\n'
            '#ifdef __cplusplus\n'
            '}\n'
            '#endif\n'
        )
        (app / 'simd_lib/simd.cpp').write_text(
            '#include "simd.h"\n'
            '#include <immintrin.h>\n'
            'static_assert(sizeof(__m128) == 16, "SSE2 vector type missing");\n'
            'static_assert(sizeof(__m256) == 32, "AVX2 vector type missing");\n'
            'static_assert(sizeof(__m512) == 64, "AVX-512 vector type missing");\n'
            '__attribute__((target("avx2"))) __m256 simd_avx2_probe(__m256 x) {\n'
            '    return _mm256_add_ps(x, x);\n'
            '}\n'
            '__attribute__((target("avx512f"))) __m512 simd_avx512_probe(__m512 x) {\n'
            '    return _mm512_add_ps(x, x);\n'
            '}\n'
            'int simd_add_f32(void) {\n'
            '    const __m128 a = _mm_set1_ps(1.5f);\n'
            '    const __m128 b = _mm_set1_ps(2.5f);\n'
            '    const __m128 sum = _mm_add_ps(a, b);\n'
            '    return static_cast<int>(_mm_cvtss_f32(sum));\n'
            '}\n'
        )
        (app / 'crux.toml').write_text(
            '[package]\nname = "csource-simd"\nversion = "0.1.0"\n\n'
            '[c-source.simd]\n'
            'lang = "c++"\n'
            'std = "c++17"\n'
            'path = "simd_lib"\n'
            'files = ["simd.cpp"]\n'
            'includes = ["include"]\n'
            'headers = ["include/simd.h"]\n'
            'module = "simdbridge"\n'
        )
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import simdbridge;\n'
            'fn main(): i32 {\n'
            '    unsafe { return simdbridge::simd_add_f32(); }\n'
            '}\n'
        )
        self.invoke('run', '--manifest-path', app / 'crux.toml', '--offline', expected=4)

    def test_r10_opt_level_3_and_profile(self):
        app = self.new('o3-app')
        manifest = app / 'crux.toml'
        base = manifest.read_text()
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'fn sum_to(n: i32): i32 {\n'
            '    var acc: i32 = 0;\n'
            '    var i: i32 = 1;\n'
            '    while (i <= n) { acc += i; i += 1; }\n'
            '    return acc;\n'
            '}\n'
            'fn main(): i32 { return sum_to(8); }\n'
        )
        timings = self.root / 'o3-timings.json'
        self.invoke('build', '--manifest-path', manifest, '--offline', '--opt-level=3',
                    '--timings', timings)
        data = json.loads(timings.read_text())
        self.assertEqual(data['counters']['cgus_built'], 1)
        exe = next((app / '.crux/build/dev').glob('*.exe' if os.name == 'nt' else 'o3-app'))
        self.assertEqual(subprocess.run([str(exe)], timeout=30 * SLOW).returncode, 36)

        # Switching to --opt-level=2 uses distinct CGU keys; back to 3 reuses the O3 CGU.
        timings.unlink()
        self.invoke('build', '--manifest-path', manifest, '--offline', '--opt-level=2',
                    '--timings', timings)
        self.assertEqual(json.loads(timings.read_text())['counters']['cgus_reused'], 0)
        timings.unlink()
        self.invoke('build', '--manifest-path', manifest, '--offline', '--opt-level=3',
                    '--timings', timings)
        back = json.loads(timings.read_text())['counters']
        self.assertEqual(back['cgus_built'], 0)
        self.assertEqual(back['cgus_reused'], 1)

        # [profile.release] opt-level = 3
        manifest.write_text(base + '\n[profile.release]\nopt-level = 3\n')
        timings.unlink()
        self.invoke('build', '--manifest-path', manifest, '--offline', '--release',
                    '--timings', timings)
        rel_data = json.loads(timings.read_text())
        self.assertEqual(rel_data['counters']['cgus_built'], 1)
        self.assertIn('llvm_passes', rel_data['milliseconds'])
        self.assertIn('llvm_mc_emit', rel_data['milliseconds'])
        rel_exe = next((app / '.crux/build/release').glob('*.exe' if os.name == 'nt' else 'o3-app'))
        self.assertEqual(subprocess.run([str(rel_exe)], timeout=30 * SLOW).returncode, 36)

    def test_r10_cpu_native_manifest_and_timings(self):
        app = self.new('native-cpu-app')
        manifest = app / 'crux.toml'
        base = manifest.read_text()
        alias = 'windows-x64' if os.name == 'nt' else 'linux-x64'
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'fn main(): i32 { return 7; }\n'
        )
        manifest.write_text(base + f'\n[target.{alias}]\ncpu = "native"\n')
        timings = self.root / 'native-timings.json'
        first = self.invoke('build', '--manifest-path', manifest, '--offline', '--release',
                            '--timings', timings)
        self.assertNotIn('input_manifest', [p['name'] for p in first['phases']])
        cold = json.loads(timings.read_text())
        stages = cold['milliseconds']
        nested = set(cold['nested_stages'])
        self.assertIn('object_generation', stages)
        self.assertIn('llvm_passes', stages)
        self.assertIn('llvm_mc_emit', stages)
        self.assertIn('llvm_passes', nested)
        self.assertIn('llvm_mc_emit', nested)
        self.assertGreaterEqual(stages['object_generation'] + 0.01,
                                stages['llvm_passes'] + stages['llvm_mc_emit'])
        top = sum(ms for name, ms in stages.items() if name not in nested)
        self.assertAlmostEqual(cold['untimed_ms'], cold['total_ms'] - top, delta=0.05)

        exe = next((app / '.crux/build/release').glob('*.exe' if os.name == 'nt' else 'native-cpu-app'))
        self.assertEqual(subprocess.run([str(exe)], timeout=30 * SLOW).returncode, 7)

        # Second build is an in-process no-op hit without loading LLVM.
        timings.unlink()
        second = self.invoke('build', '--manifest-path', manifest, '--offline', '--release',
                             '--timings', timings)
        phases = [p['name'] for p in second['phases']]
        self.assertIn('input_manifest', phases)
        self.assertNotIn('compiler_build_and_link', phases)
        hit_data = json.loads(timings.read_text())
        self.assertTrue(hit_data['cache_hit'])
        self.assertFalse(hit_data['llvm_loaded'])

        # Cross-target cpu = "native" is rejected by crux with PKG0001 before cruxc starts.
        manifest.write_text(base + '\n[target.linux-arm64]\ncpu = "native"\n')
        bad = self.invoke('check', '--manifest-path', manifest, '--offline',
                          '--target', 'linux-arm64', expected=1)
        self.assertEqual(bad['diagnostics'][0]['code'], 'PKG0001', bad)
        self.assertNotIn('compiler_report_json', bad)

    def test_dx_clean_and_fix_commands(self):
        app = self.new('dx-fix-app')
        manifest = app / 'crux.toml'
        main_cx = app / 'src/main.cx'
        original = (
            'module main;\n'
            'import std::io;\n'
            'fn keep(x: i32): i32 { return x as i32; }\n'
            'fn main(): i32 { return keep(0); }\n'
        )
        main_cx.write_text(original, encoding='utf-8')

        dry = subprocess.run(
            [str(TOOL), 'fix', '--dry-run', '--manifest-path', str(manifest), '--offline', '--color=never'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=45 * SLOW,
        )
        self.assertEqual(dry.returncode, 0, dry.stdout + dry.stderr)
        self.assertIn('would fix', dry.stderr)
        self.assertIn('Dry run:', dry.stderr)
        self.assertEqual(main_cx.read_text(encoding='utf-8'), original)

        fixed = subprocess.run(
            [str(TOOL), 'fix', '--manifest-path', str(manifest), '--offline', '--color=never'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=45 * SLOW,
        )
        self.assertEqual(fixed.returncode, 0, fixed.stdout + fixed.stderr)
        self.assertIn('Fixed 2 issue(s)', fixed.stderr)
        updated = main_cx.read_text(encoding='utf-8')
        self.assertNotIn('import std::io;', updated)
        self.assertNotIn('x as i32', updated)
        self.assertIn('return x;', updated)

        noop_fix = subprocess.run(
            [str(TOOL), 'fix', '--manifest-path', str(manifest), '--offline'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=45 * SLOW,
        )
        self.assertEqual(noop_fix.returncode, 0, noop_fix.stdout + noop_fix.stderr)
        self.assertIn('No fixable issues found', noop_fix.stderr)

        self.invoke('run', '--manifest-path', manifest, '--offline', expected=0)
        self.assertTrue((app / '.crux').exists())

        cleaned = subprocess.run(
            [str(TOOL), 'clean', '--manifest-path', str(manifest), '--color=never'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=45 * SLOW,
        )
        self.assertEqual(cleaned.returncode, 0, cleaned.stdout + cleaned.stderr)
        self.assertIn('Cleaned', cleaned.stderr)
        self.assertFalse((app / '.crux').exists())

        cleaned_again = subprocess.run(
            [str(TOOL), 'clean', '--manifest-path', str(manifest)],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=45 * SLOW,
        )
        self.assertEqual(cleaned_again.returncode, 0, cleaned_again.stdout + cleaned_again.stderr)
        self.assertIn('Nothing to clean', cleaned_again.stderr)

    def test_dx_check_lint_doc_check_quiet_verbose_color_style_and_help(self):
        help_run = subprocess.run(
            [str(TOOL), '--help'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=30 * SLOW,
        )
        self.assertEqual(help_run.returncode, 0, help_run.stderr)
        for word in ('explain', 'clean', 'fix', '--quiet', '--verbose', '--color=', '--diagnostic-style='):
            self.assertIn(word, help_run.stdout)

        exp_color = subprocess.run(
            [str(TOOL), 'explain', 'E0102', '--color=always'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=30 * SLOW,
        )
        self.assertEqual(exp_color.returncode, 0, exp_color.stderr)
        self.assertIn('\x1b[', exp_color.stdout)
        exp_plain = subprocess.run(
            [str(TOOL), 'explain', 'E0102', '--color=never'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=30 * SLOW,
        )
        self.assertEqual(exp_plain.returncode, 0, exp_plain.stderr)
        self.assertNotIn('\x1b[', exp_plain.stdout)

        app = self.new('dx-flags-app')
        manifest = app / 'crux.toml'
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import std::io;\n'
            'pub fn undocumented() {}\n'
            'test "quiet_pass" {}\n'
            'fn main(): i32 { return 0; }\n',
            encoding='utf-8',
        )

        lint_doc = self.invoke(
            'check', '--manifest-path', manifest, '--offline', '--lint', '--doc-check',
        )
        comp = json.loads(lint_doc['compiler_report_json'])
        codes = {d['code'] for d in comp['diagnostics']}
        self.assertIn('W0922', codes, comp)
        self.assertIn('W0700', codes, comp)

        verbose_run = subprocess.run(
            [str(TOOL), 'build', '--manifest-path', str(manifest), '--offline', '-v'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=45 * SLOW,
        )
        self.assertEqual(verbose_run.returncode, 0, verbose_run.stdout + verbose_run.stderr)
        self.assertIn('[crux] target=', verbose_run.stderr)
        self.assertIn('[crux] running:', verbose_run.stderr)
        self.assertIn('--verbose', verbose_run.stderr)
        self.assertIn('[cruxc] target=', verbose_run.stderr)

        quiet_test = subprocess.run(
            [str(TOOL), 'test', '--manifest-path', str(manifest), '--offline', '-q', '--color=never'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=45 * SLOW,
        )
        self.assertEqual(quiet_test.returncode, 0, quiet_test.stdout + quiet_test.stderr)
        self.assertNotIn('test main::quiet_pass ... ok', quiet_test.stdout)
        self.assertIn('test result: ok.', quiet_test.stdout)

        bad_combo = self.invoke('check', '--manifest-path', manifest, '--offline', '-q', '-v', expected=1)
        self.assertEqual(bad_combo['diagnostics'][0]['code'], 'PKG0001', bad_combo)

        (app / 'src/main.cx').write_text('module main;\nfn main(): i32 { return "bad"; }\n', encoding='utf-8')
        rich_color = subprocess.run(
            [str(TOOL), 'check', '--manifest-path', str(manifest), '--offline',
             '--color=always', '--diagnostic-style=rich'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=45 * SLOW,
        )
        self.assertNotEqual(rich_color.returncode, 0)
        self.assertIn('\x1b[', rich_color.stderr)
        self.assertIn('-->', rich_color.stderr)

        short_plain = subprocess.run(
            [str(TOOL), 'check', '--manifest-path', str(manifest), '--offline',
             '--color=never', '--diagnostic-style=short'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=45 * SLOW,
        )
        self.assertNotEqual(short_plain.returncode, 0)
        self.assertNotIn('\x1b[', short_plain.stderr)
        self.assertNotIn('-->', short_plain.stderr)

    def test_dx_check_deny_warnings(self):
        app = self.new('deny-warnings-app')
        manifest = app / 'crux.toml'
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'fn narrow(x: i32): u8 { return x as u8; }\n'
            'fn main(): i32 { let n = narrow(7); if (n == 7) { return 0; } return 1; }\n',
            encoding='utf-8',
        )

        # Default `crux check --lint` succeeds on warnings.
        lint_ok = self.invoke('check', '--manifest-path', manifest, '--offline', '--lint')
        lint_comp = json.loads(lint_ok['compiler_report_json'])
        self.assertEqual(lint_comp['status'], 'success', lint_comp)
        self.assertIn('W0925', {d['code'] for d in lint_comp['diagnostics']}, lint_comp)

        # `crux check --lint --deny-warnings` fails with non-zero exit code.
        deny_fail = self.invoke(
            'check', '--manifest-path', manifest, '--offline', '--lint', '--deny-warnings',
            expected=1,
        )
        self.assertEqual(deny_fail['status'], 'error', deny_fail)
        deny_comp = json.loads(deny_fail['compiler_report_json'])
        self.assertEqual(deny_comp['status'], 'error', deny_comp)
        self.assertIn('W0925', {d['code'] for d in deny_comp['diagnostics']}, deny_comp)

        human_fail = subprocess.run(
            [str(TOOL), 'check', '--manifest-path', str(manifest), '--offline', '--lint', '--deny-warnings'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=45 * SLOW,
        )
        self.assertNotEqual(human_fail.returncode, 0, human_fail.stdout + human_fail.stderr)
        self.assertIn('W0925', human_fail.stderr)

        # Replacing lossy cast with `.clamp(0, 255) as u8` clears W0925 and exits 0.
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import std::math;\n'
            'fn narrow(x: i32): u8 { return x.clamp(0, 255) as u8; }\n'
            'fn main(): i32 { let n = narrow(7); if (n == 7) { return 0; } return 1; }\n',
            encoding='utf-8',
        )
        deny_clean = self.invoke(
            'check', '--manifest-path', manifest, '--offline', '--lint', '--deny-warnings',
        )
        self.assertEqual(deny_clean['status'], 'success', deny_clean)
        clean_comp = json.loads(deny_clean['compiler_report_json'])
        self.assertEqual(clean_comp['diagnostics'], [], clean_comp)

        bad_flag = self.invoke('build', '--manifest-path', manifest, '--offline', '--deny-warnings', expected=1)
        self.assertEqual(bad_flag['diagnostics'][0]['code'], 'PKG0001', bad_flag)

    def test_build_dir_manifest_env_cli_precedence_and_clean(self):
        app = self.new('build-dir-app')
        manifest = app / 'crux.toml'
        base = manifest.read_text(encoding='utf-8')
        exe_name = 'build-dir-app' + ('.exe' if os.name == 'nt' else '')

        # 1. [build] dir relative path
        manifest.write_text(base + '\n[build]\ndir = "out/artifacts"\n', encoding='utf-8')
        built = self.invoke('build', '--manifest-path', manifest, '--offline')
        self.assertEqual(built['status'], 'success', built)
        self.assertTrue((app / 'out/artifacts/dev' / exe_name).is_file())
        self.assertFalse((app / '.crux/build').exists())

        # 2. CRUX_BUILD_DIR overrides [build] dir
        env_dir = self.root / 'env-build-root'
        env = dict(os.environ, CRUX_BUILD_DIR=str(env_dir))
        self.invoke('build', '--manifest-path', manifest, '--offline', env=env)
        self.assertTrue((env_dir / 'dev' / exe_name).is_file())

        # 3. --build-dir overrides CRUX_BUILD_DIR and [build] dir
        cli_dir = self.root / 'cli-build-root'
        self.invoke('build', '--manifest-path', manifest, '--build-dir', cli_dir, '--offline', env=env)
        self.assertTrue((cli_dir / 'dev' / exe_name).is_file())

        # 4. ${ENV_VAR}/sub in [build] dir (target does not exist ahead of time)
        sdk_root = self.root / 'custom-sdk-root'
        sdk_root.mkdir()
        manifest.write_text(base + '\n[build]\ndir = "${CRUX_TEST_BUILD_ROOT}/sub/out"\n', encoding='utf-8')
        env_var = dict(os.environ, CRUX_TEST_BUILD_ROOT=str(sdk_root))
        self.invoke('build', '--manifest-path', manifest, '--offline', env=env_var)
        self.assertTrue((sdk_root / 'sub/out/dev' / exe_name).is_file())

        # 5. crux test uses [build] dir for both unit tests and tests/*.cx integration binaries
        (app / 'src/main.cx').write_text(
            'module main;\ntest "ok" {}\nfn main(): i32 { return 0; }\n', encoding='utf-8'
        )
        (app / 'tests').mkdir(exist_ok=True)
        (app / 'tests/smoke.cx').write_text('module smoke;\nfn main(): i32 { return 0; }\n', encoding='utf-8')
        tested = self.invoke('test', '--manifest-path', manifest, '--offline', env=env_var)
        self.assertEqual(tested['status'], 'success', tested)
        self.assertTrue((sdk_root / 'sub/out/dev/tests' / ('build-dir-app-tests' + ('.exe' if os.name == 'nt' else ''))).is_file())
        self.assertTrue((sdk_root / 'sub/out/dev/tests' / ('smoke' + ('.exe' if os.name == 'nt' else ''))).is_file())
        self.assertFalse((app / '.crux/build').exists())

        # 6. crux clean removes custom build directory (and refuses unsafe ancestor/root)
        cleaned = self.invoke('clean', '--manifest-path', manifest, env=env_var)
        self.assertEqual(cleaned['status'], 'success', cleaned)
        self.assertFalse((sdk_root / 'sub/out').exists())

        unsafe_self = self.invoke('clean', '--manifest-path', manifest, '--build-dir', app, expected=1)
        self.assertEqual(unsafe_self['diagnostics'][0]['code'], 'PKG0003', unsafe_self)
        self.assertTrue((app / 'crux.toml').is_file())

        unsafe_parent = self.invoke('clean', '--manifest-path', manifest, '--build-dir', app.parent, expected=1)
        self.assertEqual(unsafe_parent['diagnostics'][0]['code'], 'PKG0003', unsafe_parent)
        self.assertTrue((app / 'crux.toml').is_file())

        # 7. Validation errors (PKG0001 / PKG0002) and option gate
        abs_path = str(self.root / 'abs-out').replace('\\', '/')
        for bad_toml in (
            '[build]\ndir = "' + abs_path + '"\n',
            '[build]\ndir = "../escape"\n',
            '[build]\ncopy_to = "../escape"\n',
            '[build]\ndir = "${CRUX_TEST_BUILD_ROOT}/../escape"\n',
            '[build]\nunknown = "x"\n',
            'build = "bad"\n',
        ):
            with self.subTest(bad_toml=bad_toml):
                manifest.write_text(base + '\n' + bad_toml, encoding='utf-8')
                err = self.invoke('build', '--manifest-path', manifest, '--offline', expected=1)
                self.assertEqual(err['diagnostics'][0]['code'], 'PKG0001' if 'build = "bad"' not in bad_toml else 'PKG0901', err)

        manifest.write_text(base + '\n[build]\ndir = "${CRUX_MISSING_BUILD_ENV}/out"\n', encoding='utf-8')
        missing_env = {k: v for k, v in os.environ.items() if k != 'CRUX_MISSING_BUILD_ENV'}
        err_missing = self.invoke('build', '--manifest-path', manifest, '--offline', expected=1, env=missing_env)
        self.assertEqual(err_missing['diagnostics'][0]['code'], 'PKG0002', err_missing)

        manifest.write_text(base, encoding='utf-8')
        for bad_cmd in (
            ('check', '--build-dir', cli_dir),
            ('doc', '--build-dir', cli_dir),
            ('plan', '--build-dir', cli_dir),
            ('check', '--copy-to', cli_dir),
            ('test', '--copy-to', cli_dir),
            ('clean', '--copy-to', cli_dir),
        ):
            with self.subTest(bad_cmd=bad_cmd):
                err = self.invoke(*bad_cmd, '--manifest-path', manifest, expected=1)
                self.assertEqual(err['diagnostics'][0]['code'], 'PKG0001', err)

        # 8. Dependency setting [build] is rejected with PKG0001
        dep = self.new('build-dep', True)
        (dep / 'crux.toml').write_text((dep / 'crux.toml').read_text(encoding='utf-8') + '\n[build]\ndir = "dep-out"\n', encoding='utf-8')
        self.invoke('add', 'build_dep', '--path', dep, '--manifest-path', manifest, '--offline')
        dep_err = self.invoke('build', '--manifest-path', manifest, '--offline', expected=1)
        self.assertEqual(dep_err['diagnostics'][0]['code'], 'PKG0001', dep_err)
        self.assertIn('root package only', dep_err['diagnostics'][0]['message'])

        # 9. --help documents --build-dir, --copy-to, CRUX_BUILD_DIR, and [build]
        help_run = subprocess.run([str(TOOL), '--help'], cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=30 * SLOW)
        self.assertEqual(help_run.returncode, 0, help_run.stderr)
        for token in ('--build-dir', '--copy-to', 'CRUX_BUILD_DIR', '[build]'):
            self.assertIn(token, help_run.stdout)

    def test_copy_to_manifest_cli_cached_rebuild_and_lib_sidecars(self):
        windows = os.name == 'nt'
        app = self.new('copy-app')
        manifest = app / 'crux.toml'
        base = manifest.read_text(encoding='utf-8')
        dist_manifest = app / 'dist-manifest'
        dist_cli = self.root / 'dist-cli'
        exe_name = 'copy-app' + ('.exe' if windows else '')

        # 1. [build] copy_to on initial build and cached no-op rebuild, plus `crux run`
        manifest.write_text(base + '\n[build]\ncopy_to = "dist-manifest"\n', encoding='utf-8')
        built = self.invoke('build', '--manifest-path', manifest, '--offline')
        self.assertIn(str(dist_manifest / exe_name), built.get('copied_artifacts', []), built)
        self.assertTrue((dist_manifest / exe_name).is_file())
        if windows:
            self.assertTrue((dist_manifest / 'copy-app.pdb').is_file())
            self.assertIn(str(dist_manifest / 'copy-app.pdb'), built.get('copied_artifacts', []), built)

        # Delete copied artifact and run cached no-op rebuild: must re-copy!
        (dist_manifest / exe_name).unlink()
        cached = self.invoke('build', '--manifest-path', manifest, '--offline')
        self.assertTrue(any(p['name'] == 'input_manifest' and p.get('cache_hit') for p in cached['phases']), cached)
        self.assertTrue((dist_manifest / exe_name).is_file())
        self.assertIn(str(dist_manifest / exe_name), cached.get('copied_artifacts', []), cached)

        # --copy-to overrides [build] copy_to and works on `crux run`
        ran = self.invoke('run', '--manifest-path', manifest, '--copy-to', dist_cli, '--offline')
        self.assertEqual(ran['status'], 'success', ran)
        self.assertTrue((dist_cli / exe_name).is_file())
        self.assertIn(str(dist_cli / exe_name), ran.get('copied_artifacts', []), ran)

        # `crux test` must NOT trigger [build] copy_to
        (dist_manifest / exe_name).unlink()
        tested = self.invoke('test', '--manifest-path', manifest, '--offline')
        self.assertEqual(tested['status'], 'success', tested)
        self.assertNotIn('copied_artifacts', tested)
        self.assertFalse((dist_manifest / exe_name).exists())

        # Verbose text mode prints [crux] copied
        verb = subprocess.run(
            [str(TOOL), 'build', '--manifest-path', str(manifest), '--offline', '-v'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=45 * SLOW,
        )
        self.assertEqual(verb.returncode, 0, verb.stdout + verb.stderr)
        self.assertIn('[crux] copied', verb.stderr)

        # 2. [lib] shared library + generated header + Windows .lib/.pdb sidecars
        clib = self.new('copy-clib', True)
        (clib / 'src/lib.cx').write_text('module lib;\nexport C fn clib_one(): i32 { return 1; }\n', encoding='utf-8')
        lib_manifest = clib / 'crux.toml'
        lib_base = lib_manifest.read_text(encoding='utf-8')
        lib_manifest.write_text(
            lib_base + '\n[lib]\nkind = "shared"\nname = "cmod"\nheader = "include/cmod.h"\n',
            encoding='utf-8',
        )
        lib_dist = self.root / 'lib-dist'
        lib_built = self.invoke('build', '--manifest-path', lib_manifest, '--copy-to', lib_dist, '--offline')
        lib_file = 'cmod.dll' if windows else 'libcmod.so'
        self.assertTrue((lib_dist / lib_file).is_file(), lib_built)
        self.assertTrue((lib_dist / 'cmod.h').is_file(), lib_built)
        copied = lib_built.get('copied_artifacts', [])
        self.assertIn(str(lib_dist / lib_file), copied)
        self.assertIn(str(lib_dist / 'cmod.h'), copied)
        if windows:
            self.assertTrue((lib_dist / 'cmod.lib').is_file(), copied)
            self.assertTrue((lib_dist / 'cmod.pdb').is_file(), copied)
            self.assertIn(str(lib_dist / 'cmod.lib'), copied)
            self.assertIn(str(lib_dist / 'cmod.pdb'), copied)

        # Cached no-op rebuild of [lib] also re-copies sidecars if removed
        (lib_dist / lib_file).unlink()
        (lib_dist / 'cmod.h').unlink()
        lib_cached = self.invoke('build', '--manifest-path', lib_manifest, '--copy-to', lib_dist, '--offline')
        self.assertTrue(any(p['name'] == 'input_manifest' and p.get('cache_hit') for p in lib_cached['phases']), lib_cached)
        self.assertTrue((lib_dist / lib_file).is_file())
        self.assertTrue((lib_dist / 'cmod.h').is_file())

    def test_priority_option_and_forwarding(self):
        app = self.new('prio-app')
        manifest = app / 'crux.toml'
        bad = self.invoke('build', '--manifest-path', manifest, '--priority=invalid', '--offline', expected=1)
        self.assertEqual(bad['diagnostics'][0]['code'], 'PKG0001', bad)
        ok = self.invoke('build', '--manifest-path', manifest, '--priority=high', '--offline')
        self.assertEqual(ok['status'], 'success', ok)

    def test_test_programs_run_at_normal_priority(self):
        # `--priority=below-normal` lowers the compiler and linker only: the unit-test binary and
        # tests/*.cx programs it runs are the user's code and keep this process's priority (a
        # lowered test program starves under host load, and its timing tests then fail).
        if os.name == 'nt':
            import ctypes
            kernel32 = ctypes.windll.kernel32
            kernel32.GetCurrentProcess.restype = ctypes.c_void_p
            kernel32.GetPriorityClass.argtypes = [ctypes.c_void_p]
            if kernel32.GetPriorityClass(kernel32.GetCurrentProcess()) in (0x4000, 0x40):
                self.skipTest('the harness itself runs below normal priority')
            baseline = 0
        else:
            baseline = os.getpriority(os.PRIO_PROCESS, 0)
        probe = (
            '@target::os("windows")\n'
            'extern C fn GetCurrentProcess(): usize;\n'
            '@target::os("windows")\n'
            'extern C fn GetPriorityClass(process: usize): u32;\n'
            '@target::family("posix")\n'
            'extern C fn getpriority(which: i32, who: u32): i32;\n'
            '@target::os("windows")\n'
            'fn lowered(): bool {\n'
            '    var class: u32 = 0;\n'
            '    unsafe { class = GetPriorityClass(GetCurrentProcess()); }\n'
            '    return class == 16384 || class == 64; // BELOW_NORMAL / IDLE_PRIORITY_CLASS\n'
            '}\n'
            '@target::family("posix")\n'
            'fn lowered(): bool {\n'
            '    var nice: i32 = 0;\n'
            '    unsafe { nice = getpriority(0, 0); } // PRIO_PROCESS, this thread on Linux\n'
            f'    return nice > {baseline};\n'
            '}\n'
        )
        app = self.new('prio-tests')
        manifest = app / 'crux.toml'
        (app / 'tests').mkdir()
        for name in ('prio_a', 'prio_b'):
            (app / 'tests' / f'{name}.cx').write_text(
                f'module {name};\n' + probe +
                'fn main(): i32 { if (lowered()) { return 3; } return 0; }\n',
                encoding='utf-8',
            )
        # Standalone tests/*.cx programs alone, then with a unit test (whose failure would stop
        # the run before the standalone programs).
        for unit in (False, True):
            with self.subTest(unit_test=unit):
                (app / 'src/main.cx').write_text(
                    'module main;\n' + probe + 'fn main(): i32 { return 0; }\n' +
                    ('test "unit_priority" { assert(!lowered()); }\n' if unit else ''),
                    encoding='utf-8',
                )
                res = self.invoke('test', '--priority=below-normal', '--manifest-path', manifest,
                                  '--offline', timeout=120)
                if unit:
                    self.assertEqual(res['test_summary']['passed'], 1, res)
                self.assertEqual([(t['path'], t['exit_code']) for t in res['tests']],
                                 [('tests/prio_a.cx', 0), ('tests/prio_b.cx', 0)], res)

    def test_unit_test_headroom_and_jobs_overrides(self):
        app = self.new('unit-jobs-app')
        manifest = app / 'crux.toml'
        lock_file = (app / 'active.lock').as_posix()
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import std::fs;\n'
            'import std::string::StringView;\n'
            'import std::thread;\n'
            'import std::time::Duration;\n'
            'fn main(): i32 { return 0; }\n'
            'fn exclusive_step(p: StringView) {\n'
            '    match fs::exists(p) { ok(e) => { assert(!e); }, err(_) => { assert(false); } }\n'
            '    match fs::write_file(p, "1".bytes()) { ok() => {}, err(_) => { assert(false); } }\n'
            '    thread::sleep(Duration.from_millis(20));\n'
            '    match fs::exists(p) { ok(e) => { assert(e); }, err(_) => { assert(false); } }\n'
            '    match fs::remove_file(p) { ok() => {}, err(_) => { assert(false); } }\n'
            '}\n'
            f'test "u1" {{ exclusive_step("{lock_file}"); }}\n'
            f'test "u2" {{ exclusive_step("{lock_file}"); }}\n'
            f'test "u3" {{ exclusive_step("{lock_file}"); }}\n'
            f'test "u4" {{ exclusive_step("{lock_file}"); }}\n',
            encoding='utf-8',
        )
        expected_names = ['u1', 'u2', 'u3', 'u4']
        # Serial overrides: --test-jobs=1, -j 1, and CLYNX_JOBS=1 must never overlap exclusive_step.
        for label, extra_args, extra_env in (
            ('test-jobs-1', ['--test-jobs', '1'], {}),
            ('dash-j-1', ['-j', '1'], {}),
            ('clynx-jobs-1', [], {'CLYNX_JOBS': '1'}),
        ):
            with self.subTest(mode=label):
                env = dict(os.environ)
                env.pop('CLYNX_JOBS', None)
                env.pop('CRUX_JOBS', None)
                env.update(extra_env)
                res = self.invoke('test', *extra_args, '--manifest-path', manifest, '--offline', env=env)
                self.assertEqual([c['name'] for c in res['test_cases']], expected_names, res)
                self.assertEqual(res['test_summary']['passed'], 4, res)

        # Default headroom-capped parallel run, CLYNX_JOBS=2, explicit --test-jobs=3, and --priority modes.
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'fn main(): i32 { return 0; }\n'
            'test "u1" { assert(1 + 1 == 2); }\n'
            'test "u2" { assert(2 + 2 == 4); }\n'
            'test "u3" { assert(3 + 3 == 6); }\n'
            'test "u4" { assert(4 + 4 == 8); }\n'
            'test "u5" { assert(5 + 5 == 10); }\n'
            'test "u6" { assert(6 + 6 == 12); }\n',
            encoding='utf-8',
        )
        all_names = ['u1', 'u2', 'u3', 'u4', 'u5', 'u6']
        for label, extra_args, extra_env in (
            ('default', [], {}),
            ('clynx-jobs-2', [], {'CLYNX_JOBS': '2'}),
            ('override-env-with-flag', ['--test-jobs=3'], {'CLYNX_JOBS': '1'}),
            ('priority-below-normal', ['--priority=below-normal'], {}),
            ('priority-normal', ['--priority=normal'], {}),
            ('priority-high', ['--priority=high'], {}),
        ):
            with self.subTest(mode=label):
                env = dict(os.environ)
                env.pop('CLYNX_JOBS', None)
                env.pop('CRUX_JOBS', None)
                env.update(extra_env)
                res = self.invoke('test', *extra_args, '--manifest-path', manifest, '--offline', env=env)
                self.assertEqual([c['name'] for c in res['test_cases']], all_names, res)
                self.assertEqual(res['test_summary'], {'passed': 6, 'failed': 0, 'skipped': 0, 'filtered': 0})

    def test_integration_tests_parallel_deterministic_and_fail_fast(self):
        lib = self.new('par-integ', True)
        manifest = lib / 'crux.toml'
        (lib / 'src/lib.cx').write_text(
            'module lib;\n'
            'pub fn scale(x: i32): i32 { return x * 10 + 1; }\n',
            encoding='utf-8',
        )
        tests_dir = lib / 'tests'
        tests_dir.mkdir()
        # Descending sleep delays so later files finish first when parallelized; output & JSON must
        # still be emitted in strict sorted filename order.
        delays = [90, 75, 60, 45, 30, 15]
        for i, delay in enumerate(delays, start=1):
            (tests_dir / f't0{i}.cx').write_text(
                'module main;\n'
                'import par_integ;\n'
                'import std::io;\n'
                'import std::thread;\n'
                'import std::time::Duration;\n'
                'fn main(): i32 {\n'
                f'    thread::sleep(Duration.from_millis({delay}));\n'
                f'    if (par_integ::scale({i}) != {i * 10 + 1}) {{ return 1; }}\n'
                f'    discard io::println("ok-t0{i}");\n'
                '    return 0;\n'
                '}\n',
                encoding='utf-8',
            )
        expected_paths = [f'tests/t0{i}.cx' for i in range(1, 7)]
        expected_outs = [f'ok-t0{i}\n' for i in range(1, 7)]

        # Cold parallel run (shared compiler cache & object store).
        par = self.invoke('test', '--manifest-path', manifest, '--offline', timeout=90)
        self.assertEqual([t['path'] for t in par['tests']], expected_paths, par)
        self.assertEqual([t['exit_code'] for t in par['tests']], [0] * 6, par)
        self.assertEqual([t['stdout'].replace('\r\n', '\n') for t in par['tests']], expected_outs, par)

        # Serial (--test-jobs=1) produces identical JSON tests array.
        ser = self.invoke('test', '--test-jobs=1', '--manifest-path', manifest, '--offline', timeout=90)
        self.assertEqual([t['path'] for t in ser['tests']], expected_paths, ser)
        self.assertEqual([t['stdout'].replace('\r\n', '\n') for t in ser['tests']], expected_outs, ser)

        # Human mode output stays strictly sorted even with descending execution times.
        human_par = subprocess.run(
            [str(TOOL), 'test', '--manifest-path', str(manifest), '--offline'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=90 * SLOW,
        )
        self.assertEqual(human_par.returncode, 0, human_par.stdout + human_par.stderr)
        markers = [line.strip() for line in human_par.stdout.splitlines() if line.strip().startswith('ok-t0')]
        self.assertEqual(markers, [f'ok-t0{i}' for i in range(1, 7)], human_par.stdout)

        # Quiet parallel human mode matches serial `report.emit` formatting and stays sorted.
        quiet_par = subprocess.run(
            [str(TOOL), 'test', '--quiet', '--manifest-path', str(manifest), '--offline'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=90 * SLOW,
        )
        self.assertEqual(quiet_par.returncode, 0, quiet_par.stdout + quiet_par.stderr)
        q_markers = [line.strip() for line in quiet_par.stdout.splitlines() if line.strip().startswith('ok-t0')]
        self.assertEqual(q_markers, [f'ok-t0{i}' for i in range(1, 7)], quiet_par.stdout)

        # Verbose parallel human mode serializes std::cerr and preserves sorted stdout markers.
        verbose_par = subprocess.run(
            [str(TOOL), 'test', '--verbose', '--manifest-path', str(manifest), '--offline'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=90 * SLOW,
        )
        self.assertEqual(verbose_par.returncode, 0, verbose_par.stdout + verbose_par.stderr)
        v_markers = [line.strip() for line in verbose_par.stdout.splitlines() if line.strip().startswith('ok-t0')]
        self.assertEqual(v_markers, [f'ok-t0{i}' for i in range(1, 7)], verbose_par.stdout)
        self.assertIn('[crux] target=', verbose_par.stderr)

        # Fail-fast & deterministic failure reporting when t03.cx fails.
        (tests_dir / 't03.cx').write_text(
            'module main;\n'
            'import par_integ;\n'
            'import std::io;\n'
            'fn main(): i32 {\n'
            '    discard io::println("boom-t03");\n'
            '    return 7;\n'
            '}\n',
            encoding='utf-8',
        )
        # `--fail-fast`: the old behaviour, nothing after the first failure is run or shown.
        fail_par = self.invoke('test', '--fail-fast', '--manifest-path', manifest, '--offline',
                               expected=7, timeout=90)
        self.assertEqual(fail_par['diagnostics'][0]['code'], 'PKG0010', fail_par)
        self.assertIn('t03.cx', fail_par['diagnostics'][0]['message'], fail_par)
        self.assertEqual([t['path'] for t in fail_par['tests']], expected_paths[:3], fail_par)
        self.assertEqual([t['exit_code'] for t in fail_par['tests']], [0, 0, 7], fail_par)

        fail_human = subprocess.run(
            [str(TOOL), 'test', '--fail-fast', '--manifest-path', str(manifest), '--offline'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=90 * SLOW,
        )
        self.assertEqual(fail_human.returncode, 7, fail_human.stdout + fail_human.stderr)
        self.assertIn('ok-t01', fail_human.stdout)
        self.assertIn('ok-t02', fail_human.stdout)
        self.assertIn('boom-t03', fail_human.stdout)
        for later in ('ok-t04', 'ok-t05', 'ok-t06'):
            self.assertNotIn(later, fail_human.stdout)
        self.assertIn('PKG0010', fail_human.stderr)
        self.assertIn('t03.cx', fail_human.stderr)

        # Default: every program runs after a failure (old code stopped at t03.cx and hid the
        # rest); each one's output and status is shown, then a summary of every failure. The
        # exit code is the first failed program's.
        (tests_dir / 't05.cx').write_text(
            'module main;\n'
            'import par_integ;\n'
            'import std::io;\n'
            'fn main(): i32 {\n'
            '    discard io::println("boom-t05");\n'
            '    return 5;\n'
            '}\n',
            encoding='utf-8',
        )
        all_par = self.invoke('test', '--manifest-path', manifest, '--offline', expected=7, timeout=90)
        self.assertEqual([t['path'] for t in all_par['tests']], expected_paths, all_par)
        self.assertEqual([t['exit_code'] for t in all_par['tests']], [0, 0, 7, 0, 5, 0], all_par)
        self.assertEqual(all_par['diagnostics'][0]['code'], 'PKG0010', all_par)
        self.assertEqual(all_par['diagnostics'][0]['message'],
                         '2 test programs failed: t03.cx, t05.cx', all_par)
        all_human = subprocess.run(
            [str(TOOL), 'test', '--manifest-path', str(manifest), '--offline', '--color=never'],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8', timeout=90 * SLOW,
        )
        self.assertEqual(all_human.returncode, 7, all_human.stdout + all_human.stderr)
        lines = [line.strip() for line in all_human.stdout.splitlines()]
        self.assertEqual([line for line in lines if line.startswith(('ok-t0', 'boom-t0'))],
                         ['ok-t01', 'ok-t02', 'boom-t03', 'ok-t04', 'boom-t05', 'ok-t06'],
                         all_human.stdout)
        self.assertIn('program tests/t03.cx ... FAILED (exit 7)', lines)
        self.assertIn('program tests/t04.cx ... ok', lines)
        self.assertIn('program result: FAILED. 4 passed; 2 failed; 0 filtered out', lines)
        self.assertIn('failed: tests/t03.cx (exit 7)', lines)
        self.assertIn('failed: tests/t05.cx (exit 5)', lines)
        self.assertIn('PKG0010: 2 test programs failed: t03.cx, t05.cx', all_human.stderr)

        # A failed unit test no longer skips the programs either; exit code 1 as before.
        (lib / 'src/lib.cx').write_text(
            'module lib;\n'
            'pub fn scale(x: i32): i32 { return x * 10 + 1; }\n'
            'test "unit_fails" { assert(false); }\n',
            encoding='utf-8',
        )
        unit_fail = self.invoke('test', '--manifest-path', manifest, '--offline', expected=1, timeout=90)
        self.assertEqual(unit_fail['test_summary']['failed'], 1, unit_fail)
        self.assertEqual([t['exit_code'] for t in unit_fail['tests']], [0, 0, 7, 0, 5, 0], unit_fail)
        self.assertEqual(unit_fail['diagnostics'][0]['message'],
                         '1 test(s) failed; 2 test programs failed: t03.cx, t05.cx', unit_fail)
        unit_fast = self.invoke('test', '--fail-fast', '--manifest-path', manifest, '--offline',
                                expected=1, timeout=90)
        self.assertEqual(unit_fast['tests'], [], unit_fast)

    def test_test_cooperative_jobserver_throttling(self):
        # The jobserver refuses a lock dir others could write (chmod 0700 must stick), so on a
        # filesystem without modes it is off and nothing throttles.
        if os.name!='nt' and not self.keeps_posix_modes():
            self.skipTest('filesystem under %s does not keep POSIX modes'%WORK)
        app = self.new('jobserver-test-app')
        manifest = app / 'crux.toml'
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'fn main(): i32 { return 0; }\n'
            'test "ut1" { assert(true); }\n'
            'test "ut2" { assert(true); }\n'
            'test "ut3" { assert(true); }\n'
            'test "ut4" { assert(true); }\n',
            encoding='utf-8',
        )
        active_dir = self.root / 'js-active'
        active_dir.mkdir()
        tests_dir = app / 'tests'
        tests_dir.mkdir()
        n_files = 6
        for i in range(n_files):
            marker = (active_dir / f'm{i}').as_posix()
            checks = '\n'.join(
                f'    match fs::exists("{(active_dir / f"m{j}").as_posix()}") {{ ok(e) => {{ if (e) {{ c += 1; }} }}, err(_) => {{}} }}'
                for j in range(n_files)
            )
            (tests_dir / f'j0{i}.cx').write_text(
                'module main;\n'
                'import std::fs;\n'
                'import std::io;\n'
                'import std::thread;\n'
                'import std::time::Duration;\n'
                'fn count_active(): i32 {\n'
                '    var c: i32 = 0;\n'
                f'{checks}\n'
                '    return c;\n'
                '}\n'
                'fn main(): i32 {\n'
                f'    match fs::write_file("{marker}", "1".bytes()) {{ ok() => {{}}, err(_) => {{ return 2; }} }}\n'
                '    thread::sleep(Duration.from_millis(60));\n'
                '    let c1 = count_active();\n'
                '    thread::sleep(Duration.from_millis(40));\n'
                '    let c2 = count_active();\n'
                f'    match fs::remove_file("{marker}") {{ ok() => {{}}, err(_) => {{ return 3; }} }}\n'
                '    var peak: i32 = c1;\n'
                '    if (c2 > peak) { peak = c2; }\n'
                '    if (peak == 1) { discard io::println("1"); }\n'
                '    else if (peak == 2) { discard io::println("2"); }\n'
                '    else if (peak == 3) { discard io::println("3"); }\n'
                '    else if (peak == 4) { discard io::println("4"); }\n'
                '    else if (peak == 5) { discard io::println("5"); }\n'
                '    else if (peak == 6) { discard io::println("6"); }\n'
                '    else { discard io::println("0"); }\n'
                '    return 0;\n'
                '}\n',
                encoding='utf-8',
            )

        for cap in (2, 1):
            with self.subTest(jobserver_cap=cap):
                js_dir = self.root / f'js-cap-{cap}'
                env = dict(os.environ)
                env.pop('CRUX_INTERNAL_JOBSERVER', None)
                env['CRUX_INTERNAL_JOBSERVER_DIR'] = str(js_dir)
                env['CLYNX_MAX_GLOBAL_JOBS'] = str(cap)
                env['CRUX_MAX_GLOBAL_JOBS'] = str(cap)
                res = self.invoke('test', '--manifest-path', manifest, '--offline', env=env, timeout=90)
                self.assertEqual(res['test_summary'], {'passed': 4, 'failed': 0, 'skipped': 0, 'filtered': 0}, res)
                self.assertEqual([t['path'] for t in res['tests']], [f'tests/j0{i}.cx' for i in range(n_files)], res)
                peaks = [int(t['stdout'].strip()) for t in res['tests']]
                for peak in peaks:
                    self.assertGreaterEqual(peak, 1, peaks)
                    self.assertLessEqual(peak, cap, f'observed {peak} concurrent tests under cap={cap}: {peaks}')

    def test_daemon_subcommand_and_project_builds(self):
        # Phase 4A: `crux daemon start|status|stop` and `--daemon`/`--no-daemon` forwarding.
        app = self.new('daemon-proj')
        manifest = app / 'crux.toml'
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import std::io;\n'
            'fn main(): i32 { discard io::println("proj-v1"); return 0; }\n',
            encoding='utf-8',
        )
        daemon_id = f'proj-daemon-{os.getpid()}-{time.monotonic_ns()}'
        env = dict(os.environ)
        env['CLYNX_DAEMON_ID'] = daemon_id
        env['CLYNX_DAEMON'] = 'off'
        env.pop('CRUX_DAEMON', None)

        def run_tool(*args, env_override=None):
            return subprocess.run(
                [str(TOOL), *map(str, args)],
                cwd=self.root, capture_output=True, text=True,
                encoding='utf-8', timeout=60 * SLOW, env=env_override or env,
            )

        try:
            # 1. Initially stopped.
            st0 = run_tool('daemon', 'status', '--format', 'json')
            self.assertEqual(st0.returncode, 1, st0.stdout + st0.stderr)
            self.assertEqual(json.loads(st0.stdout)['status'], 'stopped')

            # 2. Start daemon via `crux daemon start`.
            started = run_tool('daemon', 'start', '--idle-timeout=60')
            self.assertEqual(started.returncode, 0, started.stdout + started.stderr)
            st1 = run_tool('daemon', 'status', '--format', 'json')
            self.assertEqual(st1.returncode, 0, st1.stdout + st1.stderr)
            d1 = json.loads(st1.stdout)
            self.assertEqual(d1['status'], 'running')
            self.assertEqual(d1['requests_served'], 0)

            # 3. `crux build --daemon` forwards `--daemon` to cruxc and increments requests_served.
            built = self.invoke('build', '--manifest-path', manifest, '--offline', '--daemon', env=env)
            self.assertEqual(built['status'], 'success', built)
            st2 = json.loads(run_tool('daemon', 'status', '--format', 'json').stdout)
            self.assertGreaterEqual(st2['requests_served'], 1, st2)
            reqs_after_build = st2['requests_served']

            # 4. Edit and `crux run --daemon` rebuilds via the same daemon and runs updated binary.
            (app / 'src/main.cx').write_text(
                'module main;\n'
                'import std::io;\n'
                'fn main(): i32 { discard io::println("proj-v2"); return 0; }\n',
                encoding='utf-8',
            )
            ran = self.invoke('run', '--manifest-path', manifest, '--offline', '--daemon', env=env)
            self.assertEqual(ran['program_stdout'].strip(), 'proj-v2', ran)
            st3 = json.loads(run_tool('daemon', 'status', '--format', 'json').stdout)
            self.assertGreater(st3['requests_served'], reqs_after_build, st3)
            reqs_after_run = st3['requests_served']

            # 5. `--no-daemon` bypasses the running daemon even when CLYNX_DAEMON=1.
            env_on = {**env, 'CLYNX_DAEMON': '1'}
            (app / 'src/main.cx').write_text(
                'module main;\n'
                'import std::io;\n'
                'fn main(): i32 { discard io::println("proj-v3"); return 0; }\n',
                encoding='utf-8',
            )
            built_no = self.invoke('build', '--manifest-path', manifest, '--offline', '--no-daemon', env=env_on)
            self.assertEqual(built_no['status'], 'success', built_no)
            st4 = json.loads(run_tool('daemon', 'status', '--format', 'json').stdout)
            self.assertEqual(st4['requests_served'], reqs_after_run, st4)

            # 6. `crux daemon stop` stops cleanly.
            stopped = run_tool('daemon', 'stop')
            self.assertEqual(stopped.returncode, 0, stopped.stdout + stopped.stderr)
            st5 = run_tool('daemon', 'status', '--format', 'json')
            self.assertEqual(st5.returncode, 1)
            self.assertEqual(json.loads(st5.stdout)['status'], 'stopped')
        finally:
            subprocess.run([str(TOOL), 'daemon', 'stop'], cwd=self.root,
                           capture_output=True, text=True, timeout=15, env=env)

    def test_bare_compiler_override_uses_selected_executable(self):
        env = compiler_pair.daemon_environment(f"override-{os.getpid()}-{time.monotonic_ns()}")
        original = subprocess.run([str(COMPILER), '--daemon-status', '--format', 'json'],
                                  env=env, capture_output=True, timeout=15 * SLOW)
        selected = self.root / COMPILER.name
        expected = compiler_pair.alternate_compiler(COMPILER, selected, json.loads(original.stdout)['build_id'])
        # CreateProcessW searches the driver's directory first for a bare name,
        # even when the driver has already checked the file in cwd.
        env['CLYNX_COMPILER'] = selected.name
        status = subprocess.run([str(TOOL), 'daemon', 'status', '--format', 'json'],
                                cwd=self.root, env=env, capture_output=True, timeout=15 * SLOW)
        self.assertEqual(status.returncode, 1, status.stdout)
        self.assertEqual(json.loads(status.stdout)['build_id'], expected)

    def test_compiler_swap_keeps_metadata_but_invalidates_driver_and_worker(self):
        for shared in (False, True):
            with self.subTest(shared_socket=shared):
                self.check_compiler_swap(shared)

    def check_compiler_swap(self, shared):
        app = self.new('swap-' + ('shared' if shared else 'default'))
        tools = app / 'bin'
        tools.mkdir()
        driver = tools / ('crux' + TOOL.suffix)
        selected = tools / ('cruxc' + COMPILER.suffix)
        replacement = tools / ('next' + COMPILER.suffix)
        shutil.copy2(TOOL, driver)
        shutil.copy2(COMPILER, selected)
        source = app / 'src/main.cx'
        source.write_text("module main; fn main(): i32 { return 18; }", encoding='utf-8')
        timings = app / 'timings.json'
        env = compiler_pair.daemon_environment(f"swap-{os.getpid()}-{time.monotonic_ns()}")

        def status(binary, settings):
            return json.loads(subprocess.run([str(binary), '--daemon-status', '--format', 'json'],
                                             env=settings, capture_output=True, timeout=15 * SLOW).stdout)

        def run():
            report = self.invoke('run', '--manifest-path', app / 'crux.toml', '--offline', '--daemon',
                                 '--timings', timings, expected=expected, tool=driver, env=env)
            return [phase['name'] for phase in report['phases']]

        original = status(selected, env)
        other_id = compiler_pair.alternate_compiler(selected, replacement, original['build_id'])
        worker = {**env, 'CLYNX_DAEMON_SOCKET': original['endpoint']}
        if shared:
            env = worker
        try:
            expected = 18
            self.assertIn('compiler_build_and_link', run())
            self.assertIn('input_manifest', run())
            warm = status(COMPILER, worker)
            self.assertEqual(warm['requests_served'], 1)
            # Rename the loaded image before replacing its path on Windows.
            selected.rename(tools / ('previous' + COMPILER.suffix))
            replacement.rename(selected)
            if not shared:
                result = subprocess.run([str(driver), 'daemon', 'status', '--format', 'json'],
                                        capture_output=True, env=env, timeout=15 * SLOW)
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertEqual(json.loads(result.stdout)['build_id'], other_id)
            for expected in (18, 19):
                if expected == 19:
                    source.write_text("module main; fn main(): i32 { return 19; }", encoding='utf-8')
                phases = run()
                self.assertIn('compiler_build_and_link', phases)
                self.assertNotIn('input_manifest', phases)
                data = json.loads(timings.read_text())
                self.assertIn('input_manifest', data['milliseconds'])
                self.assertFalse(data['cache_hit'])
                after = status(COMPILER, worker)
                self.assertEqual(after['pid'], warm['pid'])
                self.assertEqual(after['requests_served'], warm['requests_served'])
                if not shared:
                    self.assertEqual(status(selected, env)['status'], 'stopped',
                                     'mismatched driver must not auto-start a B worker')
                clean = subprocess.run([str(selected), 'run', str(source), '--no-incremental',
                                        '--no-daemon'], env=env, cwd=app, capture_output=True, timeout=60 * SLOW)
                self.assertEqual(clean.returncode, expected, clean.stderr)
            # B's own no-op remains usable. The driver must still launch B.
            self.assertIn('compiler_build_and_link', run())
            self.assertTrue(json.loads(timings.read_text())['cache_hit'])
        finally:
            subprocess.run([str(COMPILER), '--daemon-stop'], env=worker, capture_output=True, timeout=15 * SLOW)
            subprocess.run([str(selected), '--daemon-stop'], env=env, capture_output=True, timeout=15 * SLOW)

    def test_daemon_direct_ipc_and_fallback(self):
        # Phase 6B: `crux build/check --daemon` connects directly to the resident daemon (zero
        # middle `cruxc` spawn), preserves warm root rechecks across edits, and falls back
        # cleanly on `--no-daemon` or `--no-incremental`.
        app = self.new('daemon-direct')
        manifest = app / 'crux.toml'
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import std::io;\n'
            'fn main(): i32 { discard io::println("direct-v1"); return 0; }\n',
            encoding='utf-8',
        )
        daemon_id = f'proj-direct-{os.getpid()}-{time.monotonic_ns()}'
        env = {**os.environ, 'CLYNX_DAEMON_ID': daemon_id, 'CLYNX_DAEMON': 'off',
               'CLYNX_DAEMON_IDLE_SECS': '60'}
        env.pop('CRUX_DAEMON', None)

        def run_tool(*args, env_override=None):
            return subprocess.run(
                [str(TOOL), *map(str, args)],
                cwd=self.root, capture_output=True, text=True,
                encoding='utf-8', timeout=60 * SLOW, env=env_override or env,
            )

        try:
            # Auto-spawn via direct `crux build --daemon`.
            tim1 = app / 'tim1.json'
            b1 = self.invoke('build', '--manifest-path', manifest, '--offline', '--daemon',
                             '--timings', tim1, env=env)
            self.assertEqual(b1['status'], 'success', b1)
            st1 = json.loads(run_tool('daemon', 'status', '--format', 'json').stdout)
            self.assertEqual(st1['status'], 'running', st1)
            self.assertEqual(st1['active_workers'], 1, st1)
            self.assertEqual(st1['requests_served'], 1, st1)

            # Warm root edit via direct IPC -> increments requests_served and hits warm cache (modules_checked == 1).
            (app / 'src/main.cx').write_text(
                'module main;\n'
                'import std::io;\n'
                'fn main(): i32 { discard io::println("direct-v2"); return 0; }\n',
                encoding='utf-8',
            )
            tim2 = app / 'tim2.json'
            b2 = self.invoke('build', '--manifest-path', manifest, '--offline', '--daemon',
                             '--timings', tim2, env=env)
            self.assertEqual(b2['status'], 'success', b2)
            self.assertEqual(json.loads(tim2.read_text())['counters']['modules_checked'], 1)
            st2 = json.loads(run_tool('daemon', 'status', '--format', 'json').stdout)
            self.assertEqual(st2['requests_served'], 2, st2)

            # `crux check --daemon` also goes directly to the daemon.
            c1 = self.invoke('check', '--manifest-path', manifest, '--offline', '--daemon', env=env)
            self.assertEqual(c1['status'], 'success', c1)
            st3 = json.loads(run_tool('daemon', 'status', '--format', 'json').stdout)
            self.assertEqual(st3['requests_served'], 3, st3)

            # Bypass flags (`--no-incremental` and `--no-daemon`) fall back cleanly without touching daemon.
            b_noinc = self.invoke('build', '--manifest-path', manifest, '--offline', '--daemon',
                                  '--no-incremental', env=env)
            self.assertEqual(b_noinc['status'], 'success', b_noinc)
            st4 = json.loads(run_tool('daemon', 'status', '--format', 'json').stdout)
            self.assertEqual(st4['requests_served'], 3, st4)

            # Unreachable/invalid custom socket falls back cleanly to direct `cruxc --no-daemon`.
            bad_sock = ('\\\\.\\pipe\\' if os.name == 'nt'
                        # A missing directory is created by the daemon. A file cannot be.
                        else str(app / 'src/main.cx' / 'bad.sock'))
            env_bad = {**env, 'CLYNX_DAEMON': '1', 'CLYNX_DAEMON_SOCKET': bad_sock}
            (app / 'src/main.cx').write_text(
                'module main;\n'
                'import std::io;\n'
                'fn main(): i32 { discard io::println("direct-fallback"); return 0; }\n',
                encoding='utf-8',
            )
            b_fb = self.invoke('run', '--manifest-path', manifest, '--offline', '--daemon', env=env_bad)
            self.assertEqual(b_fb['status'], 'success', b_fb)
            self.assertEqual(b_fb['program_stdout'].strip(), 'direct-fallback', b_fb)
            st_bad = run_tool('daemon', 'status', '--format', 'json', env_override=env_bad)
            self.assertEqual(st_bad.returncode, 1, st_bad.stdout + st_bad.stderr)
            st5 = json.loads(run_tool('daemon', 'status', '--format', 'json').stdout)
            self.assertEqual(st5['requests_served'], 3, st5)
        finally:
            subprocess.run([str(TOOL), 'daemon', 'stop'], cwd=self.root,
                           capture_output=True, text=True, timeout=15, env=env)

    def test_daemon_parallel_integration_test_pool(self):
        # Phase 6B: parallel `crux test --daemon` (`tests/*.cx`) dispatches across warm daemon
        # pool workers (bounded by CLYNX_DAEMON_MAX_WORKERS), preserves deterministic output, and
        # `crux daemon stop` cleanly shuts down primary + all pool workers leaving 0 stray daemons.
        lib = self.new('daemon-pool-lib', '--lib')
        manifest = lib / 'crux.toml'
        (lib / 'src/lib.cx').write_text(
            'module lib;\n'
            'pub fn mul(a: i32, b: i32): i32 { return a * b; }\n',
            encoding='utf-8',
        )
        tests_dir = lib / 'tests'
        tests_dir.mkdir(exist_ok=True)
        n_files = 8
        for i in range(n_files):
            (tests_dir / f't0{i}.cx').write_text(
                'module main;\n'
                'import daemon_pool_lib;\n'
                'import std::io;\n'
                f'fn main(): i32 {{ discard io::println("pool-test-{i}"); '
                f'if (daemon_pool_lib::mul({i}, 2) == {i * 2}) {{ return 0; }} return 1; }}\n',
                encoding='utf-8',
            )

        daemon_id = f'proj-pool-{os.getpid()}-{time.monotonic_ns()}'
        env = {
            **os.environ,
            'CLYNX_DAEMON_ID': daemon_id,
            'CLYNX_DAEMON': '1',
            'CLYNX_DAEMON_MAX_WORKERS': '3',
            'CLYNX_DAEMON_IDLE_SECS': '60',
        }
        env.pop('CRUX_DAEMON', None)

        def run_tool(*args):
            return subprocess.run(
                [str(TOOL), *map(str, args)],
                cwd=self.root, capture_output=True, text=True,
                encoding='utf-8', timeout=120 * SLOW, env=env,
            )

        worker_pids = []
        try:
            res = self.invoke('test', '--manifest-path', manifest, '--offline', '--daemon',
                              '--test-jobs', '4', env=env)
            self.assertEqual(res['status'], 'success', res)
            self.assertEqual([t['path'] for t in res['tests']],
                             [f'tests/t0{i}.cx' for i in range(n_files)], res)
            self.assertEqual([t['stdout'].strip() for t in res['tests']],
                             [f'pool-test-{i}' for i in range(n_files)], res)

            st_proc = run_tool('daemon', 'status', '--format', 'json')
            self.assertEqual(st_proc.returncode, 0, st_proc.stdout + st_proc.stderr)
            st = json.loads(st_proc.stdout)
            self.assertEqual(st['status'], 'running', st)
            self.assertGreaterEqual(st['active_workers'], 2, st)
            self.assertLessEqual(st['active_workers'], 3, st)
            self.assertGreaterEqual(st['total_requests_served'], n_files, st)
            worker_pids = [w['pid'] for w in st['workers']]
            self.assertEqual(len(set(worker_pids)), len(worker_pids), st)

            # Stop primary + all pool workers cleanly.
            stop_proc = run_tool('daemon', 'stop')
            self.assertEqual(stop_proc.returncode, 0, stop_proc.stdout + stop_proc.stderr)
            st_after = run_tool('daemon', 'status', '--format', 'json')
            self.assertEqual(st_after.returncode, 1, st_after.stdout + st_after.stderr)
            after_json = json.loads(st_after.stdout)
            self.assertEqual(after_json['status'], 'stopped', after_json)
            self.assertEqual(after_json['active_workers'], 0, after_json)
            self.assertEqual(after_json['workers'], [], after_json)
        finally:
            subprocess.run([str(TOOL), 'daemon', 'stop'], cwd=self.root,
                           capture_output=True, text=True, timeout=15, env=env)

    def test_daemon_status_nonblocking_during_build(self):
        # Phase 6B: `crux daemon status` responds immediately without blocking behind an active compile.
        app = self.new('daemon-nonblock')
        manifest = app / 'crux.toml'
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import std::json;\n'
            'import std::io;\n'
            'import std::string::String;\n'
            'fn main(): i32 { let s = String.from("nb"); discard io::println("nb"); return s.len() as i32 - 2; }\n',
            encoding='utf-8',
        )
        daemon_id = f'proj-nonblock-{os.getpid()}-{time.monotonic_ns()}'
        env = {**os.environ, 'CLYNX_DAEMON_ID': daemon_id, 'CLYNX_DAEMON': 'off',
               'CLYNX_DAEMON_IDLE_SECS': '60'}
        env.pop('CRUX_DAEMON', None)

        def run_tool(*args):
            return subprocess.run(
                [str(TOOL), *map(str, args)],
                cwd=self.root, capture_output=True, text=True,
                encoding='utf-8', timeout=60 * SLOW, env=env,
            )

        try:
            self.assertEqual(run_tool('daemon', 'start', '--idle-timeout=60').returncode, 0)
            build_proc = subprocess.Popen(
                [str(TOOL), 'build', '--manifest-path', str(manifest), '--offline', '--daemon'],
                cwd=self.root, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env,
            )
            probes = 0
            while build_proc.poll() is None and probes < 5:
                t0 = time.monotonic()
                st = run_tool('daemon', 'status', '--format', 'json')
                dt = time.monotonic() - t0
                self.assertEqual(st.returncode, 0, st.stdout + st.stderr)
                self.assertEqual(json.loads(st.stdout)['status'], 'running')
                self.assertLess(dt, 2.0 * SLOW, f'daemon status took {dt:.2f}s during build')
                probes += 1
                time.sleep(0.02)
            out, err = build_proc.communicate(timeout=60 * SLOW)
            self.assertEqual(build_proc.returncode, 0, out + err)
            st_final = json.loads(run_tool('daemon', 'status', '--format', 'json').stdout)
            self.assertEqual(st_final['status'], 'running', st_final)
            self.assertGreaterEqual(st_final['requests_served'], 1, st_final)
        finally:
            subprocess.run([str(TOOL), 'daemon', 'stop'], cwd=self.root,
                           capture_output=True, text=True, timeout=15, env=env)

    def test_daemon_check_then_test_user_annotations_and_default_interface(self):
        # V-019: `crux check --offline --daemon` followed by `crux test --offline --daemon`
        # must preserve `@meta::annotation("field")` + default interface `const for` validation
        # and match `CLYNX_DAEMON=0`.
        app = self.new('daemon-ua-default')
        manifest = app / 'crux.toml'
        (app / 'src/ann.cx').write_text(
            'module ann;\n'
            '@meta::annotation("field")\n'
            'pub struct Range { pub min: i32; pub max: i32; }\n',
            encoding='utf-8',
        )
        (app / 'src/iface.cx').write_text(
            'module iface;\n'
            'import std::meta;\n'
            'import ann;\n'
            'pub interface Validate {\n'
            '    fn is_valid(self: &Self): bool {\n'
            '        const for (f in meta::fields<Self>()) {\n'
            '            if let r = f.annotation<ann::Range>() {\n'
            '                if let val = f.get_if<i32>(self) {\n'
            '                    if (*val < r.min || *val > r.max) { return false; }\n'
            '                }\n'
            '            }\n'
            '        }\n'
            '        return true;\n'
            '    }\n'
            '}\n',
            encoding='utf-8',
        )
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import ann;\n'
            'import iface;\n'
            'struct Config impl iface::Validate {\n'
            '    @ann::Range { min: 1, max: 10 }\n'
            '    pub port: i32;\n'
            '}\n'
            'fn main(): i32 { return 0; }\n'
            'test "daemon_default_validate" {\n'
            '    let ok_cfg = Config { port: 5 };\n'
            '    let bad_cfg = Config { port: 99 };\n'
            '    assert(ok_cfg.is_valid());\n'
            '    assert(!bad_cfg.is_valid());\n'
            '}\n',
            encoding='utf-8',
        )

        env_nodaemon = {**os.environ, 'CLYNX_DAEMON': '0'}
        env_nodaemon.pop('CRUX_DAEMON', None)
        nd_check = self.invoke('check', '--manifest-path', manifest, '--offline', env=env_nodaemon)
        self.assertEqual(nd_check['status'], 'success', nd_check)
        nd_test = self.invoke('test', '--manifest-path', manifest, '--offline', env=env_nodaemon)
        self.assertEqual(nd_test['status'], 'success', nd_test)
        self.assertEqual(nd_test['test_summary'], {'passed': 1, 'failed': 0, 'skipped': 0, 'filtered': 0})

        daemon_id = f'proj-v019-{os.getpid()}-{time.monotonic_ns()}'
        env_dm = {**os.environ, 'CLYNX_DAEMON_ID': daemon_id, 'CLYNX_DAEMON': '1',
                  'CLYNX_DAEMON_IDLE_SECS': '60'}
        env_dm.pop('CRUX_DAEMON', None)
        try:
            dm_check = self.invoke('check', '--manifest-path', manifest, '--offline', '--daemon', env=env_dm)
            self.assertEqual(dm_check['status'], 'success', dm_check)
            dm_test = self.invoke('test', '--manifest-path', manifest, '--offline', '--daemon', env=env_dm)
            self.assertEqual(dm_test['status'], 'success', dm_test)
            self.assertEqual(dm_test['test_summary'], nd_test['test_summary'], dm_test)
            self.assertEqual(
                [(c['module'], c['name'], c['status']) for c in dm_test['test_cases']],
                [(c['module'], c['name'], c['status']) for c in nd_test['test_cases']],
            )
        finally:
            subprocess.run([str(TOOL), 'daemon', 'stop'], cwd=self.root,
                           capture_output=True, text=True, timeout=15, env=env_dm)

    def test_dev_shared_deps_copy_to_integrity(self):
        # Phase 8B Minor #5: `crux build --dev-shared-deps --copy-to <dir>` verifies MAC-authenticated
        # `dev-deps-sidecar` AND adjacent DLL `(size, product_digest)` before copying; fails closed
        # and refuses to copy a tampered DLL!
        app = self.new('dev-deps-copyto')
        manifest = app / 'crux.toml'
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import std::json;\n'
            'import std::io;\n'
            'import std::fs;\n'
            'import std::string::String;\n'
            'fn main(): i32 {\n'
            '    let s = json::encode(&String.from("copyto"), json::Format.compact());\n'
            '    var so = io::stdout();\n'
            '    discard io::write_all(&mut so, s.as_bytes());\n'
            '    if (s.len() == 999999) { discard fs::exists("nope"); }\n'
            '    return 0;\n'
            '}\n',
            encoding='utf-8',
        )
        copy_dir = app / 'copied_ok'
        r1 = subprocess.run(
            [str(TOOL), 'build', '--manifest-path', str(manifest), '--offline',
             '--dev-shared-deps', '--copy-to', str(copy_dir)],
            cwd=app, capture_output=True, text=True, encoding='utf-8', timeout=60 * SLOW,
        )
        self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
        exe_ext = '.exe' if os.name == 'nt' else ''
        copied_exe = copy_dir / f'{app.name}{exe_ext}'
        self.assertTrue(copied_exe.is_file(), list(copy_dir.iterdir()))
        run_c = subprocess.run([str(copied_exe)], capture_output=True, text=True, timeout=15 * SLOW)
        self.assertEqual((run_c.returncode, run_c.stdout), (0, '"copyto"'))
        if os.name == 'nt':
            copied_dlls = list(copy_dir.glob('dev-deps-*.dll'))
            self.assertEqual(len(copied_dlls), 1, copied_dlls)
            # Tamper the built adjacent DLL AND run via a wrapper compiler that exits 0 (simulating
            # a race/tamper between cruxc finishing and crux executing --copy-to): `crux` MUST fail
            # closed and NEVER copy the tampered DLL!
            built_dlls = list((app / '.crux' / 'build').rglob('dev-deps-*.dll'))
            self.assertGreaterEqual(len(built_dlls), 1)
            for bd in built_dlls:
                bd.write_bytes(b'TAMPERED-DLL-BYTES')
            fake_cc = app / 'noop_cruxc.cmd'
            fake_cc.write_text('@echo {"ok":true}\n@exit /b 0\n', encoding='utf-8')
            bad_copy = app / 'copied_bad'
            env_bad = {**os.environ, 'CLYNX_COMPILER': str(fake_cc), 'CRUX_COMPILER': str(fake_cc)}
            r_bad = subprocess.run(
                [str(TOOL), 'build', '--manifest-path', str(manifest), '--offline',
                 '--dev-shared-deps', '--copy-to', str(bad_copy)],
                cwd=app, capture_output=True, text=True, encoding='utf-8', timeout=30 * SLOW,
                env=env_bad,
            )
            self.assertNotEqual(r_bad.returncode, 0, 'tampered DLL must fail closed on --copy-to')
            self.assertIn('integrity verification', r_bad.stderr + r_bad.stdout)
            self.assertEqual(list(bad_copy.glob('dev-deps-*.dll')) if bad_copy.exists() else [], [])
            # Validation runs BEFORE publishing the EXE so no orphan EXE is left behind.
            self.assertEqual(list(bad_copy.glob(f'{app.name}{exe_ext}')) if bad_copy.exists() else [], [])

    def test_v011_bench_links_root_and_transitive_c_source(self):
        dep = self.new('bench-c-dep', library=True)
        (dep / 'csrc').mkdir(parents=True)
        (dep / 'csrc/dep.c').write_text(
            'int dep_c_mul(int a, int b) { return a * b; }\n'
        )
        (dep / 'crux.toml').write_text(
            '[package]\nname = "bench-c-dep"\nversion = "0.1.0"\n\n'
            '[c-source.depc]\n'
            'lang = "c"\n'
            'std = "c11"\n'
            'path = "csrc"\n'
            'files = ["dep.c"]\n'
        )
        (dep / 'src/lib.cx').write_text(
            'module lib;\n'
            'extern C fn dep_c_mul(a: i32, b: i32): i32;\n'
            'pub fn call_dep_c(a: i32, b: i32): i32 {\n'
            '    unsafe { return dep_c_mul(a, b); }\n'
            '}\n'
        )

        app = self.new('bench-c-app')
        (app / 'rootc/include').mkdir(parents=True)
        (app / 'rootc/include/rootc.h').write_text(
            '#pragma once\n'
            'int root_c_add(int a, int b);\n'
        )
        (app / 'rootc/root.c').write_text(
            '#include "rootc.h"\n'
            'int root_c_add(int a, int b) { return a + b; }\n'
        )
        (app / 'crux.toml').write_text(
            '[package]\nname = "bench-c-app"\nversion = "0.1.0"\n\n'
            '[dependencies]\n'
            'bench_c_dep = { path = "../bench-c-dep" }\n\n'
            '[c-source.rootc]\n'
            'lang = "c"\n'
            'std = "c11"\n'
            'path = "rootc"\n'
            'files = ["root.c"]\n'
            'includes = ["include"]\n'
            'headers = ["include/rootc.h"]\n'
            'module = "rootc"\n'
        )
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import bench_c_dep;\n'
            'import rootc;\n'
            'import std::hint;\n'
            'import std::test;\n'
            'fn main(): i32 { return 0; }\n'
            'bench "c_source_transitive" (b: &mut test::Bencher) {\n'
            '    while (b.next()) {\n'
            '        var res: i32 = 0;\n'
            '        unsafe {\n'
            '            res = rootc::root_c_add(bench_c_dep::call_dep_c(3, 4), 5);\n'
            '        }\n'
            '        assert(res == 17);\n'
            '        discard hint::black_box(res);\n'
            '    }\n'
            '}\n'
        )
        # Start from an unlocked/unprepared state so `crux bench --offline` itself must prepare
        # dependencies, compile root + transitive [c-source.*], and link both archives.
        lock_file = app / 'crux.lock'
        if lock_file.exists():
            lock_file.unlink()
        rep = self.invoke('bench', 'c_source_transitive', '--manifest-path', app / 'crux.toml',
                          '--offline')
        self.assertEqual(len(rep['bench_cases']), 1, rep)
        self.assertEqual(rep['bench_cases'][0]['name'], 'c_source_transitive')
        self.assertEqual(rep['bench_cases'][0]['samples'], 25)
        lock_data = tomllib.loads(lock_file.read_text())
        cs_names = {r['name'] for r in lock_data.get('c_source', [])}
        self.assertEqual(cs_names, {'depc', 'rootc'}, lock_data)

    def test_nested_worktree_crux_lock_preserves_junction_paths(self):
        def plant(link, target):
            if os.name == 'nt':
                subprocess.run(['cmd', '/d', '/c', 'mklink', '/J', str(link), str(target)],
                               check=True, capture_output=True)
            else:
                os.symlink(target, link, target_is_directory=True)

        depth1 = self.root / 'depth1'
        (depth1 / 'ext_a/src').mkdir(parents=True)
        (depth1 / 'ext_a/crux.toml').write_text('[package]\nname = "ext_a"\nversion = "0.1.0"\n')
        (depth1 / 'ext_a/src/lib.cx').write_text('module lib;\npub fn val_a(): i32 { return 19; }\n')

        (depth1 / 'ext_b/src').mkdir(parents=True)
        (depth1 / 'ext_b/crux.toml').write_text(
            '[package]\nname = "ext_b"\nversion = "0.1.0"\n'
            '[dependencies]\next_a = { path = "../ext_a" }\n'
        )
        (depth1 / 'ext_b/src/lib.cx').write_text(
            'module lib;\nimport ext_a;\npub fn val_b(): i32 { return ext_a::val_a() + 23; }\n'
        )

        (depth1 / 'builder/lib/src').mkdir(parents=True)
        (depth1 / 'builder/lib/crux.toml').write_text(
            '[package]\nname = "lib"\nversion = "0.1.0"\n'
            '[dependencies]\n'
            'ext_a = { path = "../../ext_a" }\n'
            'ext_b = { path = "../../ext_b" }\n'
        )
        (depth1 / 'builder/lib/src/lib.cx').write_text(
            'module lib;\nimport ext_a;\nimport ext_b;\n'
            'pub fn total(): i32 { return ext_a::val_a() + ext_b::val_b(); }\n'
        )

        (depth1 / 'builder/app/src').mkdir(parents=True)
        (depth1 / 'builder/app/crux.toml').write_text(
            '[package]\nname = "app"\nversion = "0.1.0"\n'
            '[dependencies]\nlib = { path = "../lib" }\n'
        )
        (depth1 / 'builder/app/src/main.cx').write_text(
            'module main;\nimport lib;\nimport std::test;\n'
            'fn main(): i32 { return 0; }\n'
            'test "junction_total" { assert(lib::total() == 61); }\n'
        )

        self.invoke('fetch', '--manifest-path', depth1 / 'builder/app/crux.toml', '--offline')
        depth1_lock = (depth1 / 'builder/app/crux.lock').read_bytes()
        depth1_text = depth1_lock.decode()
        self.assertIn("'../../ext_a'", depth1_text)
        self.assertIn("'../../ext_b'", depth1_text)

        # 3-level nested worktree: out/wt/builder/app -> ../lib -> ../../ext_a, ../../ext_b
        # where out/wt/ext_a and out/wt/ext_b are junctions/symlinks to depth1/ext_a, depth1/ext_b.
        wt = self.root / 'out/wt'
        wt.mkdir(parents=True)
        shutil.copytree(depth1 / 'builder', wt / 'builder')
        plant(wt / 'ext_a', depth1 / 'ext_a')
        plant(wt / 'ext_b', depth1 / 'ext_b')

        wt_manifest = wt / 'builder/app/crux.toml'
        wt_lock = wt / 'builder/app/crux.lock'
        self.assertEqual(wt_lock.read_bytes(), depth1_lock)

        # (a) Checked-in depth-1 crux.lock passes `crux test --offline --locked`.
        locked_rep = self.invoke('test', '--manifest-path', wt_manifest, '--offline', '--locked')
        self.assertEqual(locked_rep['test_summary'],
                         {'passed': 1, 'failed': 0, 'skipped': 0, 'filtered': 0})

        # (b) Unlocked `crux test --offline` leaves crux.lock byte-identical.
        unlocked_rep = self.invoke('test', '--manifest-path', wt_manifest, '--offline')
        self.assertEqual(unlocked_rep['test_summary'],
                         {'passed': 1, 'failed': 0, 'skipped': 0, 'filtered': 0})
        self.assertEqual(wt_lock.read_bytes(), depth1_lock)

        # Unnormalized lockfile paths like `../../ext_b/../ext_a` must still fail PKG0007.
        tampered = depth1_text.replace("'../../ext_a'", "'../../ext_b/../ext_a'")
        self.assertNotEqual(tampered, depth1_text)
        wt_lock.write_text(tampered)
        bad = self.invoke('test', '--manifest-path', wt_manifest, '--offline', '--locked',
                          expected=1)
        self.assertEqual(bad['diagnostics'][0]['code'], 'PKG0007', bad)
        wt_lock.write_bytes(depth1_lock)

        # `crux add --path` pointing through a junction writes the logical relative path.
        (depth1 / 'ext_c/src').mkdir(parents=True)
        (depth1 / 'ext_c/crux.toml').write_text('[package]\nname = "ext_c"\nversion = "0.1.0"\n')
        (depth1 / 'ext_c/src/lib.cx').write_text('module lib;\npub fn val_c(): i32 { return 7; }\n')
        plant(wt / 'ext_c', depth1 / 'ext_c')
        self.invoke('add', 'ext_c', '--path', wt / 'ext_c', '--manifest-path', wt_manifest,
                    '--offline')
        self.assertIn("'../../ext_c'", wt_manifest.read_text().replace('"', "'"))
        self.assertIn("'../../ext_c'", wt_lock.read_text())

    def test_v018_parallel_c_source_multi_tu_and_error(self):
        app = self.new('csource-multi')
        (app / 'csrc/include').mkdir(parents=True)
        (app / 'csrc/include/multi.h').write_text(
            '#pragma once\n'
            'int tu0(void);\n'
            'int tu1(void);\n'
            'int tu2(void);\n'
            'int tu3(void);\n'
        )
        for idx, val in enumerate((10, 11, 12, 9)):
            (app / f'csrc/tu{idx}.c').write_text(
                '#include "multi.h"\n'
                f'int tu{idx}(void) {{ return {val}; }}\n'
            )
        (app / 'crux.toml').write_text(
            '[package]\nname = "csource-multi"\nversion = "0.1.0"\n\n'
            '[c-source.multi]\n'
            'lang = "c"\n'
            'std = "c11"\n'
            'path = "csrc"\n'
            'files = ["tu0.c", "tu1.c", "tu2.c", "tu3.c"]\n'
            'includes = ["include"]\n'
            'headers = ["include/multi.h"]\n'
            'module = "multi"\n'
        )
        (app / 'src/main.cx').write_text(
            'module main;\n'
            'import multi;\n'
            'fn main(): i32 {\n'
            '    unsafe {\n'
            '        return multi::tu0() + multi::tu1() + multi::tu2() + multi::tu3();\n'
            '    }\n'
            '}\n'
        )
        self.invoke('run', '--manifest-path', app / 'crux.toml', '--offline', expected=42)
        objs = list((app / '.crux/c-source/multi').glob('obj_*.o'))
        self.assertEqual(len(objs), 4, objs)

        # One failing TU in a multi-TU parallel compile reports PKG0001 cleanly.
        (app / 'csrc/tu2.c').write_text(
            '#include "multi.h"\n'
            'int tu2(void) { return UNDEFINED_SYMBOL_ERROR; }\n'
        )
        failed = self.invoke('build', '--manifest-path', app / 'crux.toml', '--offline', expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'], 'PKG0001', failed)
        self.assertIn('tu2.c', failed['diagnostics'][0]['message'], failed)

if __name__=='__main__':
    unittest.main(verbosity=2,failfast=True)
