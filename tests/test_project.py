"""Native project-tool acceptance; compiler diagnostics remain their own protocol."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest

TOOL=Path(sys.argv[1]).resolve()
COMPILER=Path(sys.argv[2]).resolve()
WORK=Path(sys.argv[3]).resolve()
WORK.mkdir(parents=True,exist_ok=True)
sys.argv[1:]=sys.argv[4:]

class ProjectTests(unittest.TestCase):
    def setUp(self):
        self.root=Path(tempfile.mkdtemp(prefix='packages $ & with spaces-',dir=WORK))

    def invoke(self,*args,expected=0,tool=TOOL):
        run=subprocess.run([str(tool),*map(str,args),'--format','json'],cwd=self.root,capture_output=True,text=True,timeout=45)
        self.assertEqual(run.returncode,expected,run.stdout+run.stderr)
        data=json.loads(run.stdout)
        self.assertEqual(data['schema_version'],'1.0')
        self.assertEqual(data['component'],'coval')
        if expected==0 and data.get('compiler_report_json'):
            compiler=json.loads(data['compiler_report_json'])
            self.assertEqual(compiler['schema_version'],'1.0')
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
        self.invoke('add','vortex_common','--path',library,'--manifest-path',app/'coval.toml','--offline')
        (app/'src/main.coval').write_text('module main; import vortex_common; fn main():i32{if(vortex_common::value()==42){return 0;}return 1;}')
        locked=(app/'coval.lock').read_bytes()
        for mode in ([],['--release']):
            built=self.invoke('run','--manifest-path',app/'coval.toml','--offline','--locked',*mode)
            self.assertEqual(len(built['packages']),2)
            self.assertIn('execution',[phase['name'] for phase in built['phases']])
        objects=lambda: {str(p):p.stat().st_mtime_ns for p in (app/'.coval/compiler/cache').glob('*/module.o')}
        initial_objects=objects()
        self.assertEqual(len(initial_objects),2)
        noop=self.invoke('run','--manifest-path',app/'coval.toml','--offline','--locked')
        self.assertTrue(noop['phases'][0]['cache_hit'])
        self.assertEqual(objects(),initial_objects,'no-op must reuse compiler objects')
        (library/'src/lib.coval').write_text('module lib; pub fn value():i32{return 6*7;}')
        self.invoke('run','--manifest-path',app/'coval.toml','--offline','--locked')
        self.assertNotEqual(objects(),initial_objects,'dependency body edit must invalidate its build')
        self.assertEqual((app/'coval.lock').read_bytes(),locked)
        self.assertTrue(list((app/'.coval/compiler/cache').glob('*/metadata.json')))
        self.assertNotIn(str(self.root).replace('\\','/'),locked.decode())

    def test_symbol_imports_across_package_aliases(self):
        app=self.new('import-app')
        library=self.new('import-library',True)
        self.invoke('add','first','--path',library,'--manifest-path',app/'coval.toml')
        self.invoke('add','second','--path',library,'--manifest-path',app/'coval.toml')
        (library/'src/lib.coval').write_text('module lib; pub struct Value{pub n:i32;} pub fn take(v:Value):i32{return v.n;} pub const count:i32=42;')
        (library/'src/other.coval').write_text('module other; pub fn extra():i32{return 0;}')
        (app/'src/main.coval').write_text('module main; import first::Value; import second::lib::take; import first::count as answer; import first::other::extra; fn main():i32{let v:Value={n:answer};if(take(v)==42){return extra();}return 1;}')
        locked=(app/'coval.lock').read_bytes()
        for mode in ([],['--release']):
            self.invoke('run','--manifest-path',app/'coval.toml','--offline','--locked',*mode)
        self.assertEqual((app/'coval.lock').read_bytes(),locked)
        before=self.snapshot(app)
        self.invoke('check','--manifest-path',app/'coval.toml','--offline','--locked')
        self.assertEqual(self.snapshot(app),before)

    def test_missing_symbol_import_does_not_acquire_dependency(self):
        app=self.new('import-app')
        (app/'src/main.coval').write_text('module main; import std::collection::Array; fn main(){}')
        before=self.snapshot(app)
        report=self.invoke('check','--manifest-path',app/'coval.toml','--offline','--locked',expected=1)
        compiler=json.loads(report['compiler_report_json'])
        self.assertEqual(compiler['diagnostics'][0]['code'],'E0110')
        self.assertEqual(self.snapshot(app),before)

    def test_target_cross_check_uses_configured_profile(self):
        app=self.new('target-check')
        (app/'src/main.coval').write_text('''module main;
            @target::arch("x86_64") fn choose(value:i32){}
            @target::arch("aarch64") fn choose(value:bool){}
            fn check(){choose(true);}''')
        before=self.snapshot(app)
        report=self.invoke('check','--manifest-path',app/'coval.toml','--offline','--locked','--target','macos-arm64')
        self.assertEqual(report['target_model']['os'],'macos')
        self.assertEqual(report['target_model']['arch'],'aarch64')
        self.assertEqual(json.loads(report['compiler_report_json'])['target'],'macos-arm64')
        self.assertEqual(self.snapshot(app),before)
        caps=self.invoke('capabilities','--target','linux-arm64')
        self.assertEqual(caps['target_model']['os'],'linux');self.assertTrue(caps['cross_target_checking'])

    def test_target_dependency_filtering_precedes_import_resolution(self):
        app=self.new('target-app');library=self.new('target-library',True)
        self.invoke('add','library','--path',library,'--manifest-path',app/'coval.toml')
        (library/'src/lib.coval').write_text('''module lib;
            @target::os("windows") import unavailable::windows_sdk;
            @target::family("posix") pub struct Value{pub n:bool;}
            @target::os("windows") pub struct Value{pub n:i32;}''')
        (app/'src/main.coval').write_text('module main;import library::Value;fn check(){let value:Value={n:true};}')
        before=self.snapshot(app)
        for target in ('linux-x64','macos-arm64'):
            self.invoke('check','--manifest-path',app/'coval.toml','--offline','--locked','--target',target)
        self.assertEqual(self.snapshot(app),before)

    def test_target_nonhost_build_does_not_execute_host_backend(self):
        app=self.new('target-app')
        before=self.snapshot(app)
        failed=self.invoke('build','--manifest-path',app/'coval.toml','--target','macos-arm64',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0901')
        self.assertNotIn('compiler_report_json',failed)
        self.assertEqual(self.snapshot(app),before)

    def test_check_and_fetch_do_not_execute_or_mutate_sources(self):
        app=self.new('app')
        before=self.snapshot(app)
        self.invoke('check','--manifest-path',app/'coval.toml','--offline','--locked')
        self.assertEqual(self.snapshot(app),before)
        tools=self.root/'without compiler'
        tools.mkdir()
        copied=tools/TOOL.name
        shutil.copyfile(TOOL,copied)
        copied.chmod(copied.stat().st_mode|0o111)
        (app/'src/main.coval').write_text('this is deliberately invalid language source')
        self.invoke('fetch','--manifest-path',app/'coval.toml','--offline',tool=copied)
        missing=self.invoke('build','--manifest-path',app/'coval.toml','--offline',tool=copied,expected=1)
        self.assertIn('covalc is missing',missing['diagnostics'][0]['message'])

    def test_locked_failures_and_alias_validation(self):
        app=self.new('app')
        library=self.new('common',True)
        before=self.snapshot(app)
        self.invoke('add','bad-alias','--path',library,'--manifest-path',app/'coval.toml',expected=1)
        self.assertEqual(self.snapshot(app),before)
        self.invoke('add','common','--path',library,'--manifest-path',app/'coval.toml','--locked',expected=1)
        self.assertEqual(self.snapshot(app),before)
        (app/'coval.lock').unlink()
        before=self.snapshot(app)
        self.invoke('build','--manifest-path',app/'coval.toml','--locked','--offline',expected=1)
        self.assertEqual(self.snapshot(app),before)

    def test_dependency_cycles_do_not_change_declarations(self):
        app=self.new('app')
        library=self.new('library',True)
        self.invoke('add','app','--path',app,'--manifest-path',library/'coval.toml')
        before=self.snapshot(app)
        failed=self.invoke('add','library','--path',library,'--manifest-path',app/'coval.toml',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0005')
        self.assertEqual(self.snapshot(app),before)

    def test_v16_root_alias_and_entry_submodule_share_identity(self):
        app=self.new('app')
        library=self.new('common',True)
        self.invoke('add','first','--path',library,'--manifest-path',app/'coval.toml')
        self.invoke('add','second','--path',library,'--manifest-path',app/'coval.toml')
        (library/'src/lib.coval').write_text('module lib; pub struct Value{pub n:i32;} pub fn make():Value{return {n:42};} pub fn take(v:Value):i32{return v.n;}')
        (app/'src/main.coval').write_text('module main; import first::lib as a; import second as b; fn main():i32{if(b::take(a::make())==42){return 0;}return 1;}')
        self.invoke('run','--manifest-path',app/'coval.toml','--offline','--locked')

    def test_v15_project_output_cannot_overwrite_metadata(self):
        app=self.new('app')
        before=self.snapshot(app)
        failed=self.invoke('build','--manifest-path',app/'coval.toml','-o',app/'coval.toml',expected=1)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0003')
        self.assertEqual((app/'coval.toml').read_bytes(),before['coval.toml'][0])

    def test_manifest_and_source_migration(self):
        app=self.root/'legacy'
        (app/'src').mkdir(parents=True)
        (app/'cairn.toml').write_text('[package]\nname="legacy"\nversion="0.1.0"\nentry="src/main.crn"\n[tool.settings]\nkeep="unchanged"\n')
        body='module main; fn main():i32{return 0;}\n'
        (app/'src/main.crn').write_text(body)
        self.invoke('migrate',app,'--offline')
        self.assertFalse((app/'cairn.toml').exists())
        self.assertEqual((app/'src/main.coval').read_text(),body)
        manifest=tomllib.loads((app/'coval.toml').read_text())
        self.assertEqual(manifest['tool']['settings']['keep'],'unchanged')
        self.assertEqual(manifest['package']['entry'],'src/main.coval')
        self.invoke('run','--manifest-path',app/'coval.toml','--offline')

    def test_project_tests_execute_separate_programs(self):
        app=self.new('app')
        library=self.new('common',True)
        self.invoke('add','common','--path',library,'--manifest-path',app/'coval.toml')
        (app/'tests').mkdir()
        (app/'tests/answer.coval').write_text('module answer; import common; fn main():i32{if(common::value()==42){return 0;}return 1;}')
        (app/'tests/empty.coval').write_text('module empty; fn main(){}')
        locked=(app/'coval.lock').read_bytes()
        for mode in ([],['--release']):
            report=self.invoke('test','--manifest-path',app/'coval.toml','--offline','--locked',*mode)
            self.assertEqual(len(report['tests']),2)
        (app/'tests/answer.coval').write_text('module answer; fn main():i32{return 7;}')
        report=self.invoke('test','--manifest-path',app/'coval.toml','--offline','--locked',expected=7)
        self.assertEqual(report['tests'][0]['exit_code'],7)
        self.assertEqual(report['diagnostics'][0]['code'],'PKG0010')
        self.assertEqual((app/'coval.lock').read_bytes(),locked)

    def test_explicit_paths_and_inapplicable_options_do_not_mutate(self):
        app=self.new('app')
        before=self.snapshot(app)
        for args in (['--manifest-path',app/'missing.toml'],['--manifest-path',app/'coval.toml','--path','ignored']):
            self.invoke('build',*args,expected=1)
            self.assertEqual(self.snapshot(app),before)
        self.invoke('new',self.root/'bad name',expected=1)
        self.assertFalse((self.root/'bad name').exists())

    def test_malformed_known_lock_migration_is_nonmutating(self):
        app=self.new('legacy')
        original=(app/'coval.lock').read_text()
        (app/'coval.toml').rename(app/'cairn.toml')
        (app/'coval.lock').rename(app/'cairn.lock')
        (app/'src/main.coval').rename(app/'src/main.crn')
        for corrupt in (original.replace('root = ', 'wrong_root = '),
                        original.replace('[packages.dependencies]','[packages.dependencies]\nmissing = "unknown"'),
                        original + '\n[[packages]]\nid="duplicate"\nsource="path"\npath="."\n'):
            (app/'cairn.lock').write_text(corrupt)
            before=self.snapshot(app)
            self.invoke('migrate',app,expected=1)
            self.assertEqual(self.snapshot(app),before)

    def test_known_lock_migration_preserves_selections(self):
        app=self.new('legacy')
        before=tomllib.loads((app/'coval.lock').read_text())
        (app/'coval.toml').rename(app/'cairn.toml')
        (app/'coval.lock').rename(app/'cairn.lock')
        (app/'src/main.coval').rename(app/'src/main.crn')
        self.invoke('migrate',app)
        after=tomllib.loads((app/'coval.lock').read_text())
        self.assertEqual(before,after)
        self.invoke('run','--manifest-path',app/'coval.toml','--locked','--offline')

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
        (app/'src/main.coval').write_text('module main; fn main(){}')
        before=self.snapshot(app)
        self.invoke('migrate',app,expected=1)
        self.assertEqual(self.snapshot(app),before)

    def test_c_abi_integration_is_unavailable(self):
        caps=self.invoke('capabilities')
        self.assertIn('C_ABI_execution',caps['unsupported'])
        self.skipTest('C ABI execution is not implemented; no Coval-to-C call is counted as passed')

    def test_migrate_public_visibility_tokens(self):
        app=self.root/'legacy-visibility'
        (app/'src').mkdir(parents=True)
        (app/'cairn.toml').write_text('[package]\nname="legacy-visibility"\nversion="0.1.0"\nentry="src/main.crn"\n')
        (app/'src/main.crn').write_text('// public remains in comments\nmodule main; public fn main():i32{return 0;} fn public_api(){}')
        foreign='// public\nextern C fn public_api() as "public"; /* public */\n'
        (app/'src/foreign.coval').write_text(foreign)
        self.invoke('migrate',app)
        self.assertEqual((app/'src/main.coval').read_text(),'// public remains in comments\nmodule main; pub fn main():i32{return 0;} fn public_api(){}')
        self.assertEqual((app/'src/foreign.coval').read_text(),foreign)
        self.invoke('run','--manifest-path',app/'coval.toml','--offline')
        before=self.snapshot(app)
        self.invoke('add','pub','--path',app,'--manifest-path',app/'coval.toml',expected=1)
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
        literal='extern C fn public_api() as "public.old"; // a.b.coval\n'
        (app/'src/foreign.coval').write_text(literal)
        self.invoke('migrate',app)
        migrated=(app/'src/main.coval').read_text()
        self.assertIn('module app::tools;',migrated)
        self.assertIn('t:g::Texture=g::Texture.create(40);t.resize(42)',migrated)
        self.assertIn('1.25;return t.width-42',migrated)
        self.assertTrue(migrated.startswith(body.splitlines()[0]))
        self.assertEqual((app/'src/foreign.coval').read_text(),literal)
        self.invoke('run','--manifest-path',app/'coval.toml','--offline','--locked',expected=1)
        self.invoke('run','--manifest-path',app/'coval.toml','--offline')
        before=self.snapshot(app)
        self.invoke('migrate',app)
        self.assertEqual(self.snapshot(app),before)

    def test_punctuation_migration_preserves_lock_and_rejects_ambiguity(self):
        app=self.new('app')
        library=self.new('common',True)
        self.invoke('add','common','--path',library,'--manifest-path',app/'coval.toml')
        body='module app.tools; import common; fn main():i32{return common.value()-42;}'
        (app/'src/main.coval').write_text(body)
        locked=(app/'coval.lock').read_bytes()
        self.invoke('migrate',app)
        self.assertEqual((app/'coval.lock').read_bytes(),locked)
        self.invoke('run','--manifest-path',app/'coval.toml','--offline','--locked')
        (app/'src/main.coval').write_text('module main; import common; struct Value{n:i32;} fn main(){let common=Value{n:1};let n=common.n;}')
        before=self.snapshot(app)
        result=self.invoke('migrate',app,expected=1)
        self.assertIn('ambiguous',result['diagnostics'][0]['message'])
        self.assertEqual(self.snapshot(app),before)

    def manifest_limit(self,app,expected=1):
        failed=self.invoke('check','--manifest-path',app/'coval.toml','--offline',expected=expected)
        self.assertEqual(failed['diagnostics'][0]['code'],'PKG0001',failed)
        self.assertIn('1 MiB',failed['diagnostics'][0]['message'])

    def test_manifest_over_limit_is_refused(self):
        app=self.new('large-manifest')
        manifest=app/'coval.toml'
        manifest.write_bytes(manifest.read_bytes()+b'#'*(1024*1024))
        self.manifest_limit(app)

    def test_migrate_refuses_oversized_sources(self):
        app=self.new('large-source')
        (app/'src/main.coval').write_bytes(b'module main; fn main(){}\n//'+b'x'*(4*1024*1024)+b'\n')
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
        (app/'coval.toml').unlink()
        os.symlink('/proc/kallsyms',app/'coval.toml')
        self.manifest_limit(app)

if __name__=='__main__':
    unittest.main(verbosity=2,failfast=True)
