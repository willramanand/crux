"""Native project-tool acceptance; compiler diagnostics remain their own protocol."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import tomllib
import unittest

from ctest_shard import load_tests  # noqa: F401  (CRUX_TEST_SHARD=i/n, gate-speed-t1.md ### 8)
from host_timing import SCALE
from work_dir import work_dir

TOOL=Path(sys.argv[1]).resolve()
COMPILER=Path(sys.argv[2]).resolve()
WORK=work_dir(sys.argv[3])
sys.argv[1:]=sys.argv[4:]
# The interim name before Crux (docs/Crux_Rename_Update.md); spelled in pieces so the rename
# script never rewrites it.
INTERIM='co'+'val'
INTERIM_EXT='.'+INTERIM
# D152: the TSan build runs every compile several times slower; wall-clock timeouts scale with it.
SLOW=float(os.environ.get('CRUX_SANITIZER_CPU_FACTOR','1'))
if SLOW<1:
    raise SystemExit(f'CRUX_SANITIZER_CPU_FACTOR={SLOW}: must be >= 1')
SLOW*=SCALE # shared-host load (host_timing.py; gates.ps1 sets CRUX_TEST_TIMEOUT_SCALE)

class ProjectTests(unittest.TestCase):
    def setUp(self):
        self.root=Path(tempfile.mkdtemp(prefix='packages $ & with spaces-',dir=WORK))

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
        # Two modules: the debug build has one CGU per module, the release build one (P1c D33).
        self.assertEqual(len(initial_objects),3)
        noop=self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked')
        self.assertTrue(noop['phases'][0]['cache_hit'])
        self.assertEqual(objects(),initial_objects,'no-op must reuse compiler objects')
        (library/'src/lib.cx').write_text('module lib; pub fn value():i32{return 6*7;}')
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked')
        self.assertNotEqual(objects(),initial_objects,'dependency body edit must invalidate its build')
        self.assertEqual((app/'crux.lock').read_bytes(),locked)
        self.assertTrue(list((app/'.crux/compiler/cache').glob('*/metadata.json')))
        self.assertNotIn(str(self.root).replace('\\','/'),locked.decode())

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
        self.assertEqual(report['test_summary'],{'passed':4,'failed':2,'filtered':0})
        self.assertEqual(report['diagnostics'][0]['code'],'PKG0010')
        filtered=self.invoke('test','after','--manifest-path',app/'crux.toml','--offline')
        self.assertEqual([c['name'] for c in filtered['test_cases']],['after the panics'])
        self.assertEqual(filtered['test_summary'],{'passed':1,'failed':0,'filtered':5})
        human=subprocess.run([str(TOOL),'test','util::','--manifest-path',app/'crux.toml',
                              '--offline'],cwd=self.root,capture_output=True,text=True,
                             timeout=45*SLOW)
        self.assertEqual(human.returncode,0,human.stdout+human.stderr)
        self.assertIn('test util::half of four ... ok',human.stdout)
        self.assertIn('test result: ok. 1 passed; 0 failed; 5 filtered out',human.stdout)
        # The normal build still links `main` and runs no test.
        self.invoke('run','--manifest-path',app/'crux.toml','--offline',expected=2)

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
        self.assertEqual(report['test_summary'],{'passed':2,'failed':1,'filtered':0})
        # A module added after a build is not a stale no-op hit: the new test is seen.
        (app/'src/lonely.cx').write_text('module lonely; test "never imported" { assert(true); }')
        (app/'src/later.cx').write_text('module later; test "added later" { assert(true); }')
        again=self.invoke('test','--manifest-path',app/'crux.toml','--offline')
        self.assertEqual(sorted(c['name'] for c in again['test_cases']),
                         ['added later','deep one','entry','never imported'])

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
                if os.name!='nt':
                    os.chmod(app/'crux.lock',0o600)
                self.invoke('add','link_%s_lib'%kind,'--path',library,'--manifest-path',app/'crux.toml','--offline')
                self.assertEqual(victim.read_bytes(),b'victim\n')
                self.assertEqual(os.stat(victim).st_nlink,1)
                manifest=app/'crux.toml'
                self.assertFalse(manifest.is_symlink())
                self.assertEqual(os.stat(manifest).st_nlink,1)
                self.assertIn('link_%s_lib'%kind,manifest.read_text())
                self.assertFalse(os.path.lexists(staged))
                if os.name!='nt':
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
        panic_code=3 if os.name=='nt' else 134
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
        ]
        if os.name=='nt':
            # Drive letters compare case-insensitively: `c:` is the project's own `C:` root, not
            # "another root" that only an absolute spelling can name. Names Windows cannot
            # resolve are PKG0007, never an uncaught filesystem_error.
            spelled=decoy.resolve().as_posix()
            folded=spelled[0].swapcase()+spelled[1:]
            cases+=[('drive letter case',path_line(original,"'"+folded+"'"),'locked package paths must be relative'),
                    ('unresolvable name',path_line(original,"'../"+'x'*40000+"'"),'invalid locked package path')]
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

    def test_manifest_and_source_migration(self):
        app=self.root/'legacy'
        (app/'src').mkdir(parents=True)
        (app/'cairn.toml').write_text('[package]\nname="legacy"\nversion="0.1.0"\nentry="src/main.crn"\n[tool.settings]\nkeep="unchanged"\n')
        body='module main; fn main():i32{return 0;}\n'
        (app/'src/main.crn').write_text(body)
        self.invoke('migrate',app,'--offline')
        self.assertFalse((app/'cairn.toml').exists())
        self.assertEqual((app/'src/main.cx').read_text(),body)
        manifest=tomllib.loads((app/'crux.toml').read_text())
        self.assertEqual(manifest['tool']['settings']['keep'],'unchanged')
        self.assertEqual(manifest['package']['entry'],'src/main.cx')
        self.invoke('run','--manifest-path',app/'crux.toml','--offline')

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
            self.assertEqual(stages(),{'input_manifest'},'crux hit where cruxc missed')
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
        # A new legacy counterpart (E0115) and a module shadowing a symbol import: recorded probes.
        counterpart=app/'src/math.crn'
        counterpart.write_text('module math; pub fn twice(x:i32):i32{return 3*x;}')
        self.assertFalse(decide(expected=1))
        report=build(expected=1)
        self.assertIn('E0115',report['compiler_report_json'])
        counterpart.unlink()
        self.assertTrue(decide())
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

    def test_malformed_known_lock_migration_is_nonmutating(self):
        app=self.new('legacy')
        original=(app/'crux.lock').read_text()
        (app/'crux.toml').rename(app/'cairn.toml')
        (app/'crux.lock').rename(app/'cairn.lock')
        (app/'src/main.cx').rename(app/'src/main.crn')
        for corrupt in (original.replace('root = ', 'wrong_root = '),
                        original.replace('[packages.dependencies]','[packages.dependencies]\nmissing = "unknown"'),
                        original + '\n[[packages]]\nid="duplicate"\nsource="path"\npath="."\n'):
            (app/'cairn.lock').write_text(corrupt)
            before=self.snapshot(app)
            self.invoke('migrate',app,expected=1)
            self.assertEqual(self.snapshot(app),before)

    def test_known_lock_migration_preserves_selections(self):
        app=self.new('legacy')
        before=tomllib.loads((app/'crux.lock').read_text())
        (app/'crux.toml').rename(app/'cairn.toml')
        (app/'crux.lock').rename(app/'cairn.lock')
        (app/'src/main.cx').rename(app/'src/main.crn')
        self.invoke('migrate',app)
        after=tomllib.loads((app/'crux.lock').read_text())
        self.assertEqual(before,after)
        self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline')

    def test_unknown_lock_and_duplicate_migration_are_nonmutating(self):
        app=self.root/'legacy'
        (app/'src').mkdir(parents=True)
        (app/'cairn.toml').write_text('[package]\nname="legacy"\nversion="0.1.0"\nentry="src/main.crn"\n')
        (app/'src/main.crn').write_text('module main; fn main(){}')
        (app/'cairn.lock').write_text('format_version=99\n')
        before=self.snapshot(app)
        self.invoke('migrate',app,expected=1)
        self.assertEqual(self.snapshot(app),before)
        (app/'cairn.lock').unlink()
        (app/'src/main.cx').write_text('module main; fn main(){}')
        before=self.snapshot(app)
        self.invoke('migrate',app,expected=1)
        self.assertEqual(self.snapshot(app),before)

    def interim_project(self, name, lock=True):
        """A project in the interim pre-Crux format. With a lock, the manifest keeps the entry the
        lock was resolved against (as the Cairn-era lock test does); without one, the manifest
        names the interim-extension entry."""
        app=self.new(name)
        selections=tomllib.loads((app/'crux.lock').read_text())
        manifest=(app/'crux.toml').read_text()
        if lock:
            (app/'crux.lock').rename(app/('%s.lock'%INTERIM))
        else:
            (app/'crux.lock').unlink()
            manifest=manifest.replace('src/main.cx','src/main'+INTERIM_EXT)+'[tool.settings]\nkeep="unchanged"\n'
        (app/('%s.toml'%INTERIM)).write_text(manifest)
        (app/'crux.toml').unlink()
        (app/'src/main.cx').rename(app/('src/main'+INTERIM_EXT))
        return app,selections

    def test_interim_name_lock_migration_preserves_selections(self):
        app,selections=self.interim_project('interim')
        self.invoke('migrate',app)
        self.assertFalse((app/('%s.lock'%INTERIM)).exists())
        self.assertEqual(tomllib.loads((app/'crux.lock').read_text()),selections)
        self.invoke('run','--manifest-path',app/'crux.toml','--locked','--offline')

    def test_interim_name_migration_renames_sources_and_settings(self):
        app,_=self.interim_project('interim',lock=False)
        (app/'tests').mkdir()
        (app/('tests/answer'+INTERIM_EXT)).write_text('module answer; fn main():i32{return 0;}')
        cache=app/('.'+INTERIM)/'compiler'
        cache.mkdir(parents=True)
        (cache/('stale'+INTERIM_EXT)).write_text('not a source')
        before=self.snapshot(app)
        for command in ('build','check','fetch'):
            failed=self.invoke(command,'--manifest-path',app,'--offline',expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003')
            self.assertEqual(self.snapshot(app),before)
        self.invoke('migrate',app)
        self.assertFalse((app/('%s.toml'%INTERIM)).exists())
        self.assertFalse((app/('src/main'+INTERIM_EXT)).exists())
        self.assertTrue((app/'src/main.cx').is_file())
        self.assertTrue((app/'tests/answer.cx').is_file())
        self.assertTrue((cache/('stale'+INTERIM_EXT)).is_file())
        manifest=tomllib.loads((app/'crux.toml').read_text())
        self.assertEqual(manifest['package']['entry'],'src/main.cx')
        self.assertEqual(manifest['tool']['settings']['keep'],'unchanged')
        self.invoke('run','--manifest-path',app/'crux.toml','--offline')
        self.assertEqual(len(self.invoke('test','--manifest-path',app/'crux.toml','--offline')['tests']),1)

    def interim_workspace(self, name):
        """The examples/packages pair exactly as committed before the Crux rename, including the
        lock fingerprints its manifests (interim-extension entries) produced."""
        root=self.root/name
        files={
            'vortex-common/%s.toml'%INTERIM:'[package]\nname = "vortex-common"\nversion = "0.1.0"\nentry = "src/lib%s"\n'%INTERIM_EXT,
            'vortex-common/src/lib'+INTERIM_EXT:'module lib;\n\npub fn value(): i32 {\n    return 42;\n}\n',
            'vortex-packer/%s.toml'%INTERIM:'[package]\nname = "vortex-packer"\nversion = "0.1.0"\nentry = "src/main%s"\n\n[dependencies]\nvortex_common = { path = "../vortex-common", version = "0.1.0" }\n'%INTERIM_EXT,
            'vortex-packer/src/main'+INTERIM_EXT:'module main;\nimport vortex_common;\n\nfn main(): i32 {\n    if (vortex_common::value() == 42) {\n        return 0;\n    }\n    return 1;\n}\n',
            'vortex-packer/tests/answer'+INTERIM_EXT:'module answer;\nimport vortex_common;\n\nfn main(): i32 {\n    if (vortex_common::value() == 6 * 7) {\n        return 0;\n    }\n    return 1;\n}\n',
            'vortex-packer/%s.lock'%INTERIM:"format_version = 1\nroot = 'p_c0c8753635583b97370fab09714e6cf2'\n\n"
                "[[packages]]\ndeclaration = 'fe5b111a62424a3b1f855d0d2b4927ea'\nid = 'p_189bfe3823db96af59b84e08e12f2500'\nname = 'vortex-common'\npath = '../vortex-common'\nsource = 'path'\nversion = '0.1.0'\n\n    [packages.dependencies]\n\n"
                "[[packages]]\ndeclaration = '1f801ce36e4cb4b197a60731faf7146a'\nid = 'p_c0c8753635583b97370fab09714e6cf2'\nname = 'vortex-packer'\npath = '.'\nsource = 'path'\nversion = '0.1.0'\n\n    [packages.dependencies]\n    vortex_common = 'p_189bfe3823db96af59b84e08e12f2500'\n",
        }
        for path,content in files.items():
            (root/path).parent.mkdir(parents=True,exist_ok=True)
            (root/path).write_text(content)
        return root/'vortex-common',root/'vortex-packer'

    def test_interim_workspace_lock_migrates_in_either_order(self):
        locks=[]
        for dependency_first in (True,False):
            with self.subTest(dependency_first=dependency_first):
                common,packer=self.interim_workspace('first' if dependency_first else 'second')
                ids={node['name']:node['id'] for node in tomllib.loads((packer/('%s.lock'%INTERIM)).read_text())['packages']}
                order=(common,packer) if dependency_first else (packer,common)
                untouched=self.snapshot(order[1])
                self.invoke('migrate',order[0])
                self.assertEqual(self.snapshot(order[1]),untouched,'migration stays inside its package')
                if not dependency_first:
                    failed=self.invoke('check','--manifest-path',packer/'crux.toml','--offline','--locked',expected=1)
                    self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003')
                self.invoke('migrate',order[1])
                lock=(packer/'crux.lock').read_text()
                self.assertEqual({node['name']:node['id'] for node in tomllib.loads(lock)['packages']},ids)
                self.invoke('check','--manifest-path',packer/'crux.toml','--offline','--locked')
                self.assertEqual(len(self.invoke('test','--manifest-path',packer/'crux.toml','--offline','--locked')['tests']),1)
                locks.append(lock)
        self.assertEqual(locks[0],locks[1])

    def test_interim_migration_bounds_untrusted_inputs(self):
        """Legacy manifests and locks are untrusted: sizes, counts, links and paths are bounded
        before migration mutates anything, and nothing outside the package is touched."""
        decoy=self.new('decoy',True)
        decoy_before=self.snapshot(decoy)
        def refused(app,code,message=None):
            before=self.snapshot(app)
            failed=self.invoke('migrate',app,expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],code,failed)
            if message:
                self.assertIn(message,failed['diagnostics'][0]['message'])
            self.assertEqual(self.snapshot(app),before)
            self.assertEqual(self.snapshot(decoy),decoy_before)
        app,_=self.interim_project('large-manifest')
        manifest=app/('%s.toml'%INTERIM)
        manifest.write_bytes(manifest.read_bytes()+b'#'*(1024*1024))
        refused(app,'PKG0001','1 MiB')
        app,_=self.interim_project('large-lock')
        lock=app/('%s.lock'%INTERIM)
        lock.write_bytes(lock.read_bytes()+b'#'*(1024*1024))
        refused(app,'PKG0001','1 MiB')
        app,_=self.interim_project('many-selections')
        lock=app/('%s.lock'%INTERIM)
        lock.write_text(lock.read_text()+''.join(
            "\n[[packages]]\ndeclaration='d'\nid='p_%d'\nname='n%d'\npath='x%d'\nsource='path'\nversion='0.1.0'\n"%(i,i,i)
            for i in range(128)))
        refused(app,'PKG0007','1..128')
        app,_=self.interim_project('escaping-entry',lock=False)
        manifest=app/('%s.toml'%INTERIM)
        manifest.write_text(manifest.read_text().replace('src/main'+INTERIM_EXT,'../decoy/src/lib'+INTERIM_EXT))
        refused(app,'PKG0001','escapes')
        _,packer=self.interim_workspace('escaping-lock')
        lock=packer/('%s.lock'%INTERIM)
        original=lock.read_text()
        for target in ('../../decoy',decoy.as_posix()):
            lock.write_text(original.replace("path = '../vortex-common'","path = '%s'"%target))
            refused(packer,'PKG0007')
        lock.write_text(original)
        os.link(lock,self.root/'linked.lock')
        refused(packer,'PKG0003','linked')

    def test_migrate_caps_collected_sources(self):
        app,_=self.interim_project('many-sources',lock=False)
        (app/'tests').mkdir()
        for index in range(10000):
            (app/('tests/t%d%s'%(index,INTERIM_EXT))).write_bytes(b'module t; fn main(){}\n')
        before=self.snapshot(app)
        failed=self.invoke('migrate',app,expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        self.assertIn('10000 source files',failed['diagnostics'][0]['message'])
        self.assertEqual(self.snapshot(app),before)

    def test_migrate_caps_total_source_bytes(self):
        app=self.new('large-sources')
        (app/'tests').mkdir()
        # 65 sources just under the 4 MiB per-file limit exceed the 256 MiB total.
        chunk=b'module t; fn main(){}\n//'+b'x'*(4*1024*1024-64)+b'\n'
        for index in range(65):
            (app/('tests/t%d.cx'%index)).write_bytes(chunk)
        stamps=lambda: {str(p):(p.stat().st_size,p.stat().st_mtime_ns) for p in app.rglob('*') if p.is_file()}
        before=stamps()
        try:
            failed=self.invoke('migrate',app,expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
            self.assertIn('256 MiB',failed['diagnostics'][0]['message'])
            self.assertEqual(stamps(),before)
        finally:
            shutil.rmtree(app/'tests')

    def case_project(self,name):
        app,_=self.interim_project(name,lock=False)
        (app/'tests').mkdir()
        return app

    def test_migrate_refuses_case_colliding_destinations(self):
        # Two sources whose migrated names differ only in case are one file on a case-insensitive
        # filesystem; migrating them used to overwrite one with the other there.
        app=self.case_project('case-collision')
        (app/('tests/A'+INTERIM_EXT)).write_text('module a; public fn f(){}\n')
        (app/'tests/a.crn').write_text('module b; public fn g(){}\n')
        before=self.snapshot(app)
        failed=self.invoke('migrate',app,expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
        self.assertIn('duplicate migrated source',failed['diagnostics'][0]['message'])
        self.assertEqual(self.snapshot(app),before)

    def test_failed_migration_restores_only_what_it_changed(self):
        # Non-ASCII case folding is left to the filesystem: on a case-insensitive one the second
        # rename fails mid-run, and rollback must not write one source's text over the other.
        probe=self.root/'Ä-probe'
        probe.touch()
        if not (self.root/'ä-probe').exists():
            self.skipTest('filesystem distinguishes case; nothing collides')
        app=self.case_project('unicode-collision')
        (app/('tests/Ä'+INTERIM_EXT)).write_text('module a; public fn f(){}\n')
        (app/'tests/ä.crn').write_text('module b; public fn g(){}\n')
        before=self.snapshot(app)
        failed=self.invoke('migrate',app,expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
        self.assertEqual(self.snapshot(app),before)

    @unittest.skipIf(hasattr(os,'geteuid') and os.geteuid()==0,'root writes read-only files')
    def test_failed_rewrite_still_reverses_renames(self):
        # A rewrite that fails after the renames (here a read-only source) must leave the project
        # as it was; a failing restore used to skip reversing the renames.
        app=self.case_project('readonly-source')
        locked=app/'tests/locked.cx'
        locked.write_text('module locked; public fn f(){}\n')
        os.chmod(locked,0o444)
        try:
            before={path:content for path,(content,_) in self.snapshot(app).items()}
            self.invoke('migrate',app,expected=1)
            self.assertEqual({path:content for path,(content,_) in self.snapshot(app).items()},before)
        finally:
            os.chmod(locked,0o644)

    def test_incomplete_rollback_names_the_file_left_changed(self):
        # A restore that fails before its rename is reversed leaves the migrated text under the
        # legacy name; the report used to name the migrated path, which no longer exists.
        app=self.case_project('restore-fault')
        legacy=app/('tests/x'+INTERIM_EXT)
        legacy.write_text('module x; public fn f(){}\n')
        manifest=(app/('%s.toml'%INTERIM)).read_bytes()
        entry=(app/('src/main'+INTERIM_EXT)).read_bytes()
        env={k:v for k,v in os.environ.items() if k!='CRUX_INTERNAL_MIGRATE_FAULT'}
        env['CRUX_INTERNAL_MIGRATE_FAULT']='restore'
        failed=self.invoke('migrate',app,expected=1,env=env)
        message=failed['diagnostics'][0]['message']
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
        self.assertIn('rollback is incomplete',message)
        # Only the injected restore failed: every rename was reversed and the rest restored.
        self.assertFalse((app/'tests/x.cx').exists())
        self.assertEqual(legacy.read_text(),'module x; pub fn f(){}\n')
        self.assertEqual((app/('%s.toml'%INTERIM)).read_bytes(),manifest)
        self.assertEqual((app/('src/main'+INTERIM_EXT)).read_bytes(),entry)
        self.assertFalse((app/'crux.toml').exists())
        self.assertIn(str(legacy)+': contents not restored (it may hold the migrated text or be '
                      'partly written); restore its original contents',message)
        self.assertNotIn(str(app/'tests/x.cx'),message)

    def test_migrate_refuses_dangling_symlink_destinations(self):
        # fs::exists follows symlinks, so a dangling one at a destination read as free and the
        # rename replaced it silently; any entry at a destination must be a collision.
        missing=self.root/'missing-target'
        probe=self.root/'symlink-probe'
        try:
            os.symlink(missing,probe)
        except OSError as error:
            self.skipTest('cannot create symlinks here (Windows needs Developer Mode or '
                          'elevation): %s'%error)
        probe.unlink()
        # A source destination is also a source name, so the source scan refuses the link first.
        cases=[('source','tests/x.cx','symlinked source requires explicit manual migration'),
               ('manifest','crux.toml','both legacy and Crux manifest/lock paths exist'),
               ('lock','crux.lock','both legacy and Crux manifest/lock paths exist')]
        for kind,destination,message in cases:
            with self.subTest(kind=kind):
                app,_=self.interim_project('dangling-'+kind)
                (app/'tests').mkdir()
                (app/('tests/x'+INTERIM_EXT)).write_text('module x; public fn f(){}\n')
                link=app/destination
                os.symlink(missing,link)
                target=os.readlink(link)
                before=self.snapshot(app)
                failed=self.invoke('migrate',app,expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
                self.assertIn(message,failed['diagnostics'][0]['message'])
                self.assertTrue(os.path.islink(link))
                self.assertEqual(os.readlink(link),target)
                self.assertEqual(self.snapshot(app),before)
        # An entry outside the scanned roots: only the destination check sees its .cx name.
        with self.subTest(kind='entry'):
            app,_=self.interim_project('dangling-entry',lock=False)
            manifest=app/('%s.toml'%INTERIM)
            manifest.write_text(manifest.read_text().replace('src/main'+INTERIM_EXT,'main'+INTERIM_EXT))
            (app/('src/main'+INTERIM_EXT)).rename(app/('main'+INTERIM_EXT))
            link=app/'main.cx'
            os.symlink(missing,link)
            before=self.snapshot(app)
            failed=self.invoke('migrate',app,expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
            self.assertIn('duplicate migrated source',failed['diagnostics'][0]['message'])
            self.assertTrue(os.path.islink(link))
            self.assertEqual(self.snapshot(app),before)

    def test_migrate_refuses_directories_it_cannot_inspect(self):
        # An unreadable status inside the scan used to count as a nested project, so the
        # directory was pruned and its legacy sources were silently left unmigrated.
        if sys.platform=='win32':
            self.skipTest('POSIX permissions: a mode-0 directory still allows lookups on Windows')
        if os.geteuid()==0:
            self.skipTest('root bypasses directory permissions')
        app=self.case_project('uninspectable')
        locked=app/'tests/locked'
        locked.mkdir()
        (locked/('y'+INTERIM_EXT)).write_text('module y; public fn f(){}\n')
        before=self.snapshot(app)
        os.chmod(locked,0)
        try:
            failed=self.invoke('migrate',app,expected=1)
        finally:
            os.chmod(locked,0o755)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
        self.assertIn('cannot inspect '+str(locked),failed['diagnostics'][0]['message'])
        self.assertEqual(self.snapshot(app),before)

    def test_migrate_does_not_skip_dangling_symlinks(self):
        # The source scan, the legacy-manifest conflict check and the nested-project boundary
        # followed symlinks too, so a dangling one read as absent: a symlinked source was skipped,
        # a second legacy manifest went unnoticed and a nested project's sources were migrated.
        missing=self.root/'missing-target'
        probe=self.root/'symlink-probe'
        try:
            os.symlink(missing,probe)
        except OSError as error:
            self.skipTest('cannot create symlinks here (Windows needs Developer Mode or '
                          'elevation): %s'%error)
        probe.unlink()
        # (kind, interim lock?, dangling link, expected diagnostic). With a lock the manifest
        # declares src/main.cx, so a dangling one there beside main.coval is a duplicate entry.
        refused=[('source',False,'tests/y'+INTERIM_EXT,
                  'symlinked source requires explicit manual migration'),
                 ('manifest',False,'cairn.toml','multiple legacy manifests'),
                 ('lock',True,'cairn.lock','multiple legacy lockfiles'),
                 ('entry',True,'src/main.cx','duplicate old/new entry sources')]
        for kind,lock,name,message in refused:
            with self.subTest(kind=kind):
                app,_=self.interim_project('skipped-'+kind,lock=lock)
                (app/'tests').mkdir()
                (app/('tests/x'+INTERIM_EXT)).write_text('module x; public fn f(){}\n')
                os.symlink(missing,app/name)
                before=self.snapshot(app)
                failed=self.invoke('migrate',app,expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
                self.assertIn(message,failed['diagnostics'][0]['message'])
                self.assertTrue(os.path.islink(app/name))
                self.assertEqual(self.snapshot(app),before)
        for manifest in ('crux.toml','cairn.toml'):
            with self.subTest(kind='nested '+manifest):
                app,_=self.interim_project('skipped-nested-'+Path(manifest).stem,lock=False)
                nested=app/'tests/nested'
                nested.mkdir(parents=True)
                os.symlink(missing,nested/manifest)
                (nested/('z'+INTERIM_EXT)).write_text('module z; public fn f(){}\n')
                self.invoke('migrate',app)
                self.assertTrue((app/'crux.toml').is_file())
                self.assertEqual((nested/('z'+INTERIM_EXT)).read_text(),
                                 'module z; public fn f(){}\n')
                self.assertFalse((nested/'z.cx').exists())

    def test_build_refuses_dangling_legacy_metadata(self):
        # Discovery and resolve share the legacy-file check: a dangling legacy manifest or lock
        # beside crux.toml is a conflict to resolve, not an absence.
        missing=self.root/'missing-target'
        probe=self.root/'symlink-probe'
        try:
            os.symlink(missing,probe)
        except OSError as error:
            self.skipTest('cannot create symlinks here (Windows needs Developer Mode or '
                          'elevation): %s'%error)
        probe.unlink()
        for name,message in (('cairn.toml','legacy/conflicting project manifest'),
                             ('cairn.lock','legacy/conflicting lockfile')):
            with self.subTest(name=name):
                app=self.new('dangling-'+Path(name).suffix[1:])
                link=app/name
                os.symlink(missing,link)
                before=self.snapshot(app)
                failed=self.invoke('build','--manifest-path',app,'--offline',expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
                self.assertIn(message,failed['diagnostics'][0]['message'])
                self.assertTrue(os.path.islink(link))
                self.assertEqual(self.snapshot(app),before)

    def test_migrate_refuses_dangling_junction_sources(self):
        # A junction is not a symlink to the standard library, so a dangling one named like a
        # source was neither refused as a link nor seen as a file, and was silently skipped.
        if sys.platform!='win32':
            self.skipTest('junctions are a Windows reparse point')
        import _winapi
        app=self.case_project('dangling-junction')
        target=self.root/'junction-target'
        target.mkdir()
        link=app/('tests/y'+INTERIM_EXT)
        _winapi.CreateJunction(str(target),str(link))
        target.rmdir()
        before=self.snapshot(app)
        failed=self.invoke('migrate',app,expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
        self.assertIn('linked or special source requires explicit manual migration',
                      failed['diagnostics'][0]['message'])
        self.assertTrue(os.path.isjunction(link))
        self.assertEqual(self.snapshot(app),before)

    def test_legacy_lock_beside_crux_manifest_is_refused(self):
        app=self.new('app')
        library=self.new('common',True)
        (app/('%s.lock'%INTERIM)).write_bytes((app/'crux.lock').read_bytes())
        before=self.snapshot(app)
        for command in ('build','check','fetch'):
            failed=self.invoke(command,'--manifest-path',app,'--offline',expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
            self.assertIn('legacy/conflicting lockfile',failed['diagnostics'][0]['message'])
            self.assertEqual(self.snapshot(app),before)
        failed=self.invoke('add','common','--path',library,'--manifest-path',app/'crux.toml',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
        self.assertIn('before adding dependencies',failed['diagnostics'][0]['message'])
        self.assertEqual(self.snapshot(app),before)

    def test_multiple_legacy_lockfiles_conflict(self):
        app,_=self.interim_project('two-locks')
        (app/'cairn.lock').write_bytes((app/('%s.lock'%INTERIM)).read_bytes())
        before=self.snapshot(app)
        failed=self.invoke('migrate',app,expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
        self.assertIn('multiple legacy lockfiles',failed['diagnostics'][0]['message'])
        self.assertEqual(self.snapshot(app),before)

    def test_project_tests_refuse_legacy_sources(self):
        app=self.new('app')
        (app/'tests').mkdir()
        for extension in ('.crn',INTERIM_EXT):
            legacy=app/('tests/old'+extension)
            legacy.write_text('module old; fn main():i32{return 0;}')
            failed=self.invoke('test','--manifest-path',app/'crux.toml','--offline',expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
            self.assertIn('legacy test sources',failed['diagnostics'][0]['message'])
            legacy.unlink()

    def directory_links(self):
        """Ways to link a directory here: a symlink where permitted, and on Windows a junction
        (which needs no privilege)."""
        kinds=[]
        probe=self.root/'link-probe'
        try:
            os.symlink(self.root,probe,target_is_directory=True)
            probe.unlink()
            kinds.append('symlink')
        except OSError:
            pass
        if sys.platform=='win32':
            kinds.append('junction')
        if not kinds:
            self.skipTest('no directory links available without privilege')
        return kinds

    def link_directory(self,kind,target,link):
        if kind=='symlink':
            os.symlink(target,link,target_is_directory=True)
        else:
            import _winapi
            _winapi.CreateJunction(str(target),str(link))

    def outside_sources(self,name):
        outside=self.root/name
        outside.mkdir()
        (outside/('x'+INTERIM_EXT)).write_text('module x; public fn f(){}\n')
        return outside

    def test_migrate_skips_linked_directories(self):
        outside=self.outside_sources('outside')
        untouched=self.snapshot(outside)
        for kind in self.directory_links():
            with self.subTest(kind=kind):
                app=self.case_project('linked-directory-'+kind)
                self.link_directory(kind,outside,app/'src/linked')
                self.invoke('migrate',app)
                self.assertTrue((app/'src/main.cx').is_file())
                self.assertFalse((app/('src/main'+INTERIM_EXT)).exists())
                self.assertEqual(self.snapshot(outside),untouched)

    def test_migrate_refuses_linked_sources(self):
        outside=self.outside_sources('outside')
        untouched=self.snapshot(outside)
        links=[('hard link','linked',os.link)]
        try:
            os.symlink(outside/('x'+INTERIM_EXT),self.root/'file-probe')
            links.append(('symlink','symlinked source requires explicit manual migration',os.symlink))
        except OSError:
            pass
        for kind,message,make in links:
            with self.subTest(kind=kind):
                app=self.case_project('linked-source-'+kind.replace(' ','-'))
                make(outside/('x'+INTERIM_EXT),app/('tests/x'+INTERIM_EXT))
                before=self.snapshot(app)
                failed=self.invoke('migrate',app,expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003',failed)
                self.assertIn(message,failed['diagnostics'][0]['message'])
                self.assertEqual(self.snapshot(app),before)
                self.assertEqual(self.snapshot(outside),untouched)

    def test_migrate_refuses_tests_directory_linked_outside(self):
        outside=self.outside_sources('outside-tests')
        untouched=self.snapshot(outside)
        for kind in self.directory_links():
            with self.subTest(kind=kind):
                app,_=self.interim_project('linked-tests-'+kind,lock=False)
                self.link_directory(kind,outside,app/'tests')
                before=self.snapshot(app)
                failed=self.invoke('migrate',app,expected=1)
                self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
                self.assertIn('escapes',failed['diagnostics'][0]['message'])
                self.assertEqual(self.snapshot(app),before)
                self.assertEqual(self.snapshot(outside),untouched)

    def test_committed_example_lock_checks_offline(self):
        examples=Path(__file__).resolve().parents[1]/'examples/packages'
        copy=self.root/'packages'
        shutil.copytree(examples,copy,ignore=shutil.ignore_patterns('.crux'))
        self.invoke('check','--manifest-path',copy/'vortex-packer/crux.toml','--locked','--offline')

    def test_mixed_legacy_generations_are_nonmutating_conflicts(self):
        app,_=self.interim_project('mixed')
        (app/'cairn.toml').write_text((app/('%s.toml'%INTERIM)).read_text())
        before=self.snapshot(app)
        for command in (('migrate',app),('build','--manifest-path',app,'--offline')):
            failed=self.invoke(*command,expected=1)
            self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003')
            self.assertEqual(self.snapshot(app),before)
        (app/'cairn.toml').unlink()
        (app/'tests').mkdir()
        (app/'tests/x.crn').write_text('module x; fn main(){}')
        (app/('tests/x'+INTERIM_EXT)).write_text('module x; fn main(){}')
        before=self.snapshot(app)
        failed=self.invoke('migrate',app,expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003')
        self.assertIn('duplicate migrated source',failed['diagnostics'][0]['message'])
        self.assertIn('x.cx',failed['diagnostics'][0]['message'])
        self.assertEqual(self.snapshot(app),before)

    def test_c_abi_integration_is_unavailable(self):
        caps=self.invoke('capabilities')
        self.assertIn('C_ABI_execution',caps['unsupported'])
        self.skipTest('C ABI execution is not implemented; no Crux-to-C call is counted as passed')

    def test_migrate_public_visibility_tokens(self):
        app=self.root/'legacy-visibility'
        (app/'src').mkdir(parents=True)
        (app/'cairn.toml').write_text('[package]\nname="legacy-visibility"\nversion="0.1.0"\nentry="src/main.crn"\n')
        (app/'src/main.crn').write_text('// public remains in comments\nmodule main; public fn main():i32{return 0;} fn public_api(){}')
        foreign='// public\nextern C fn public_api() as "public"; /* public */\n'
        (app/'src/foreign.cx').write_text(foreign)
        self.invoke('migrate',app)
        self.assertEqual((app/'src/main.cx').read_text(),'// public remains in comments\nmodule main; pub fn main():i32{return 0;} fn public_api(){}')
        self.assertEqual((app/'src/foreign.cx').read_text(),foreign)
        self.invoke('run','--manifest-path',app/'crux.toml','--offline')
        before=self.snapshot(app)
        self.invoke('add','pub','--path',app,'--manifest-path',app/'crux.toml',expected=1)
        self.assertEqual(self.snapshot(app),before)

    def test_v19_module_punctuation_migration_and_idempotence(self):
        app=self.root/'legacy-modules'
        (app/'src').mkdir(parents=True)
        (app/'cairn.toml').write_text('[package]\nname="legacy-modules"\nversion="0.1.0"\nentry="src/main.crn"\n')
        body=('// graphics.old and https://example.com/a.b stay unchanged\n'
              'module app.tools; import graphics as g; fn main():i32{'
              'var t:g.Texture=g.Texture.create(40);t.resize(42);let decimal=1.25;return t.width-42;}')
        (app/'src/main.crn').write_text(body)
        (app/'src/graphics.crn').write_text('module graphics; public struct Texture{public width:i32;handle:i32;} enum Check{value{n:i32},} fn check(w:i32):i32{let c=Check.value{n:w};return match c{.value{n}=>n,};} public fn Texture.create(w:i32):Texture{return {width:w,handle:0};} public fn Texture.resize(self:&mut Texture,w:i32){self.width=check(w)+self.handle;}')
        literal='extern C fn public_api() as "public.old"; // a.b.crux\n'
        (app/'src/foreign.cx').write_text(literal)
        self.invoke('migrate',app)
        migrated=(app/'src/main.cx').read_text()
        self.assertIn('module app::tools;',migrated)
        self.assertIn('t:g::Texture=g::Texture.create(40);t.resize(42)',migrated)
        self.assertIn('1.25;return t.width-42',migrated)
        self.assertTrue(migrated.startswith(body.splitlines()[0]))
        self.assertEqual((app/'src/foreign.cx').read_text(),literal)
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked',expected=1)
        self.invoke('run','--manifest-path',app/'crux.toml','--offline')
        before=self.snapshot(app)
        self.invoke('migrate',app)
        self.assertEqual(self.snapshot(app),before)

    def test_punctuation_migration_preserves_lock_and_rejects_ambiguity(self):
        app=self.new('app')
        library=self.new('common',True)
        self.invoke('add','common','--path',library,'--manifest-path',app/'crux.toml')
        body='module app.tools; import common; fn main():i32{return common.value()-42;}'
        (app/'src/main.cx').write_text(body)
        locked=(app/'crux.lock').read_bytes()
        self.invoke('migrate',app)
        self.assertEqual((app/'crux.lock').read_bytes(),locked)
        self.invoke('run','--manifest-path',app/'crux.toml','--offline','--locked')
        (app/'src/main.cx').write_text('module main; import common; struct Value{n:i32;} fn main(){let common=Value{n:1};let n=common.n;}')
        before=self.snapshot(app)
        result=self.invoke('migrate',app,expected=1)
        self.assertIn('ambiguous',result['diagnostics'][0]['message'])
        self.assertEqual(self.snapshot(app),before)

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

    def test_migrate_refuses_oversized_sources(self):
        app=self.new('large-source')
        (app/'src/main.cx').write_bytes(b'module main; fn main(){}\n//'+b'x'*(4*1024*1024)+b'\n')
        before=self.snapshot(app)
        failed=self.invoke('migrate',app,expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        self.assertIn('4 MiB',failed['diagnostics'][0]['message'])
        self.assertEqual(self.snapshot(app),before)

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

if __name__=='__main__':
    unittest.main(verbosity=2,failfast=True)
