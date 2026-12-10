"""Shared frontend formatter acceptance; no compiler or dependency build is invoked."""
import json
import os
from pathlib import Path
import random
import shutil
import subprocess
import sys
import tempfile
import unittest

from work_dir import work_dir

TOOL=Path(sys.argv[1]).resolve()
WORK=work_dir(sys.argv[2])
ROOT=Path(__file__).resolve().parents[1]
sys.argv[1:]=sys.argv[3:]

class FormatterTests(unittest.TestCase):
    def setUp(self):
        self.root=Path(tempfile.mkdtemp(prefix='format $ & with spaces-',dir=WORK))
        (self.root/'crux-fmt.toml').write_bytes(b'')

    def invoke(self,*arguments,data=None,expected=0,tool=TOOL,env=None):
        run=subprocess.run([str(tool),'fmt',*map(str,arguments)],input=data,cwd=self.root,
                           capture_output=True,timeout=20,env=env)
        self.assertEqual(run.returncode,expected,run.stdout.decode(errors='replace')+run.stderr.decode(errors='replace'))
        return run

    def format(self,source,config=None,logical=None,tool=TOOL,env=None):
        if isinstance(source,str): source=source.encode()
        arguments=['--stdin','--stdin-filepath',logical or self.root/'main.cx']
        if config is not None:
            path=self.root/'explicit.toml'; path.write_text(config,encoding='utf-8')
            arguments+=['--config',path]
        return self.invoke(*arguments,data=source,tool=tool,env=env).stdout

    def stable(self,source,config=None):
        formatted=self.format(source,config)
        self.assertEqual(self.format(formatted,config),formatted)
        return formatted

    def test_capabilities_identify_the_actual_formatter(self):
        result=subprocess.run([str(TOOL),'capabilities'],capture_output=True,cwd=self.root,timeout=10)
        self.assertEqual(result.returncode,0,result.stderr)
        report=json.loads(result.stdout)
        self.assertIn('fmt',report['commands'])
        self.assertNotIn('formatter',report['unsupported'])
        self.assertEqual(report['formatter']['engine'],'shared_frontend')
        self.assertFalse(report['formatter']['semantic_checking'])

    def test_v26_declaration_and_match_statement_boundaries(self):
        source='module test;enum Event{None}fn f(){match event{.None=>{match other{_=>{}}*nested+=1;}}*pointer+=1;let n=match event{_=>1,}+2;}'
        formatted=self.stable(source)
        self.assertIn(b'}\nfn f()',formatted)
        self.assertIn(b'            }\n            *nested += 1;',formatted)
        self.assertIn(b'    }\n    *pointer += 1;',formatted)
        self.assertIn(b'    } + 2;',formatted)

    def test_thread_local_and_plain_statics(self):
        # R8.5 carry: `thread_local static` / `static` items format and stay stable.
        source='module main;\nimport std::cell::Cell;\nthread_local   static  COUNT : Cell<u32> = Cell.new(0);\nstatic N: u32 = 3;\nfn main(): i32 { COUNT.set(1); return COUNT.get() as i32; }\n'
        formatted=self.stable(source)
        self.assertIn(b'\nthread_local static COUNT: Cell<u32> = Cell.new(0);\nstatic N: u32 = 3;\n',formatted)

    def test_written_owner_args_are_kept(self):
        # fmt-cx-fuzz find: `type H<T>.I.Name = X;` (E0419 program) lost its `<T>` (the parser
        # skipped the owner args without recording layout tokens); `fn H<T>.m` already kept them.
        source=('module m;\ninterface G<A> { type Out; }\nstruct H<T> impl G<i32> { v: T; }\n'
                'type  H<T>.G<i32>.Out = T;\ntype H<H<u8>>.G<i32>.Out = u8;\nfn H<T>.m(self: &Self) {}\n')
        formatted=self.stable(source)
        self.assertIn(b'\ntype H<T>.G<i32>.Out = T;\ntype H<H<u8>>.G<i32>.Out = u8;\nfn H<T>.m(self: &Self) {}\n',formatted)

    def test_params_parameter_round_trips(self):
        # R5.8a (D615): the C++ formatter keeps `params` (layout polish = R5.8b).
        source='module test;fn sum(params   xs:Slice<i64>):i64{return 0;}fn f(){sum();sum(1,2);}'
        formatted=self.stable(source)
        self.assertIn(b'fn sum(params xs: Slice<i64>): i64 {',formatted)
        self.assertIn(b'    sum(1, 2);',formatted)
        # R5.8b: `params` after another parameter; a lone `params` stays a parameter name.
        formatted=self.stable('module test;fn g(a:i32,params   ys:Slice<u8>){}fn h(params:i32){}')
        self.assertIn(b'fn g(a: i32, params ys: Slice<u8>) {',formatted)
        self.assertIn(b'fn h(params: i32) {',formatted)

    def test_target_annotations_preserve_all_alternatives(self):
        source=r'''module targets;
            @target::os("\u{77}indows") @target::arch("x86_64") import windows::sdk as backend;
            @target::family("posix") import posix::sdk as backend;
            @target::os("windows") fn value():i32{return 1;}
            @target::os("linux") fn value():i32{return 2;}
            @target::os("macos") var unavailable:Missing=Nothing{};'''
        formatted=self.stable(source,'wrap="always"\ntrailing_commas="multiline"\n')
        self.assertIn(b'@target::os("\\u{77}indows")\n@target::arch("x86_64")\nimport',formatted)
        self.assertIn(b'@target::family("posix")\nimport',formatted)
        self.assertEqual(formatted.count(b'fn value'),2)
        self.assertIn(b'@target::os("macos")\nvar unavailable',formatted)

    def test_target_annotations_break_on_interfaces_and_impls(self):
        # D-C85: interfaces and conformance statements carry annotation ends too.
        source=('module targets;@target::os("linux") interface I{fn f();}'
                'struct S{}@target::os("linux") S impl I;'
                '@target::os("linux") S impl J;@target::os("linux") type S.T=i32;')
        formatted=self.stable(source)
        self.assertIn(b'@target::os("linux")\ninterface I',formatted)
        self.assertIn(b'@target::os("linux")\nS impl I;',formatted)
        self.assertIn(b'@target::os("linux")\nS impl J;',formatted)
        self.assertIn(b'@target::os("linux")\ntype S.T = i32;',formatted)

    def test_target_annotations_break_on_static_assert(self):
        # c-static-assert-ed4: an annotated module static_assert breaks after its annotation like
        # a fn (was joined: the parser dropped the annotation).
        source=('module targets;@target::os("linux") static_assert(true, "l");'
                '@target::os("windows")\n@target::arch("x86_64") static_assert(true, "w");')
        formatted=self.stable(source)
        self.assertIn(b'@target::os("linux")\nstatic_assert(true, "l");',formatted)
        self.assertIn(b'@target::os("windows")\n@target::arch("x86_64")\nstatic_assert(true, "w");',formatted)

    def test_invalid_target_annotations_refuse_edits(self):
        for annotation in ('@target::os("guess")','@target::family("guess")','@target::unknown("linux")','@target::os(false)'):
            path=self.root/'invalid-target.cx';content=f'module test;{annotation} fn f(){{}}'.encode();path.write_bytes(content)
            report=json.loads(self.invoke(path,'--format','json',expected=2).stdout)
            self.assertEqual(report['diagnostics'][0]['code'],'FMT0003')
            self.assertEqual(path.read_bytes(),content)

    def test_golden_fixtures(self):
        for path in sorted((ROOT/'tests/formatter').glob('*.input.cx')):
            with self.subTest(path=path.name):
                expected=path.with_name(path.name.replace('.input.','.expected.')).read_bytes()
                # newline_* fixtures are CRLF / mixed bytes (.gitattributes -text): compared
                # exactly (audit #11); the rest may be checked out CRLF, so they compare as LF.
                if not path.name.startswith('newline_'):
                    expected=expected.replace(b'\r\n',b'\n')
                self.assertEqual(self.stable(path.read_bytes()),expected)

    def test_comments_unicode_bom_and_literals(self):
        source=b'\xef\xbb\xbf// caf\xc3\xa9 \xf0\x9f\xaa\xa8  \r\nmodule test;/* exact\r\n   body\t*/\nfn f(x:i32):i32{let y=0x2a_i32; // keep  \r\nreturn y+x;/*tail*/}\n'
        formatted=self.stable(source)
        self.assertTrue(formatted.startswith(b'\xef\xbb\xbf// caf\xc3\xa9 \xf0\x9f\xaa\xa8  \r\n'))
        for content in (b'/* exact\r\n   body\t*/',b'// keep  \r',b'/*tail*/',b'0x2a_i32'):
            self.assertEqual(formatted.count(content),1)
        self.assertIn(b'let y = 0x2a_i32; // keep',formatted)

    def test_raw_text_literals_stay_byte_identical(self):
        # R2 step 6 F0: raw literals print verbatim (their value depends on the closing line's
        # indentation inside the token), even when the statement around them is re-indented.
        raw=b'"""\n        a "" b\n          c\n        """'
        source=b'module test;\nfn f(){\nif(true){let s='+raw+b';}\nlet t="""one "q" line""";}\n'
        formatted=self.stable(source)
        self.assertIn(raw,formatted)
        self.assertIn(b'let t = """one "q" line""";',formatted)

    def test_interpolated_text_literals_stay_byte_identical(self):
        # R2 step 6 F0 slice 2: `$"..."` / `$"""` print verbatim, holes included (hole
        # formatting = lane C debt), and formatting twice is stable.
        plain=b'$"a {  "x"+"y" } {{b}}"'
        raw=b'$"""\n        q{ "r" }\n        """'
        source=b'module test;\nfn f(){\nif(true){let s='+plain+b';}\nlet t='+raw+b';}\n'
        formatted=self.stable(source)
        self.assertIn(plain,formatted)
        self.assertIn(raw,formatted)

    NEWLINE_BODY=(b'module test;// head  @@@fn f(x:i32):i32{let y=0x2a_i32; // keep  @'
                  b'/* block\r\n  two\n*/ return y+x;}@@fn g(){return;}')

    def with_endings(self,endings):
        """NEWLINE_BODY with its n-th plain line end ('@') replaced by endings[n % len]; comment bytes intact."""
        pieces=self.NEWLINE_BODY.split(b'@'); out=pieces[0]
        for number,piece in enumerate(pieces[1:]):
            out+=endings[number%len(endings)]+piece
        return out

    def test_newline_key_matrix(self):
        """LF / CRLF / mixed inputs x auto / lf / crlf: one terminator outside comments, comments verbatim."""
        inputs={'lf':self.with_endings([b'\n']),'crlf':self.with_endings([b'\r\n']),
                'mixed_lf_first':self.with_endings([b'\n',b'\r\n']),
                'mixed_crlf_first':self.with_endings([b'\r\n',b'\n']),'none':b'module test;fn f(){return;}'}
        for name,source in inputs.items():
            for setting in (None,'auto','lf','crlf'):
                with self.subTest(input=name,newline=setting):
                    config=None if setting is None else f'newline="{setting}"\n'
                    formatted=self.stable(source,config)
                    want={'lf':b'\n','crlf':b'\r\n'}.get(setting)
                    if want is None:
                        want=b'\r\n' if name in ('crlf','mixed_crlf_first') else b'\n'
                    # remove the one comment that legitimately holds both kinds, then count the rest
                    stripped=formatted.replace(b'/* block\r\n  two\n*/',b'')
                    if want==b'\n': self.assertNotIn(b'\r',stripped)
                    else: self.assertEqual(stripped.count(b'\n'),stripped.count(b'\r\n'),formatted)
                    self.assertEqual(stripped.count(b'\r'),stripped.count(b'\r\n'),formatted)
                    if name!='none':
                        self.assertEqual(formatted.count(b'/* block\r\n  two\n*/'),1)
                        self.assertIn(b'// head  '+want,formatted)
                        self.assertIn(b'// keep  '+want,formatted)
                    # the formatted text is a fixed point of every setting that produced it
                    self.assertEqual(self.format(formatted,config),formatted)
                    if setting in (None,'auto'):
                        self.assertEqual(self.format(formatted,'newline="'+('crlf' if want==b'\r\n' else 'lf')+'"\n'),formatted)

    def test_newline_ignores_line_ends_inside_comments_for_auto(self):
        source=b'/* a\r\nb */module test;fn f(){return;}\n'
        self.assertNotIn(b'\r\n',self.format(source).replace(b'/* a\r\nb */',b''))
        source=b'/* a\nb */module test;\r\nfn f(){return;}\r\n'
        formatted=self.format(source)
        self.assertEqual(formatted.replace(b'/* a\nb */',b'').count(b'\n'),
                         formatted.replace(b'/* a\nb */',b'').count(b'\r\n'))
        self.assertIn(b'/* a\nb */',formatted)

    def test_newline_check_and_stdin_file_parity(self):
        crlf=self.with_endings([b'\r\n'])
        path=self.root/'main.cx'; path.write_bytes(crlf)
        (self.root/'crux-fmt.toml').write_text('newline="crlf"\n')
        stdin=self.format(crlf,logical=path)
        self.invoke(path)
        self.assertEqual(path.read_bytes(),stdin,'file and stdin results are byte-identical')
        self.invoke(path,'--check')
        self.invoke('--stdin','--stdin-filepath',path,'--check',data=stdin)
        # the same file is unformatted once the configuration asks for LF
        (self.root/'crux-fmt.toml').write_text('newline="lf"\n')
        self.invoke(path,'--check',expected=1)
        self.invoke('--stdin','--stdin-filepath',path,'--check',data=stdin,expected=1)
        self.assertEqual(path.read_bytes(),stdin,'--check never writes')
        lf=self.format(stdin,logical=path)
        self.invoke(path)
        self.assertEqual(path.read_bytes(),lf)
        self.assertNotIn(b'\r\n',lf.replace(b'/* block\r\n  two\n*/',b''))
        # auto keeps whatever the file already uses, so a formatted CRLF file stays clean
        (self.root/'crux-fmt.toml').write_text('newline="auto"\n')
        path.write_bytes(stdin)
        self.invoke(path,'--check')

    def test_block_comments_keep_token_attachment(self):
        source='module test; fn f(/* before */ x:i32 /* type */,y:i32):i32{ return x/* plus */+/* rhs */y; /* end */ }'
        formatted=self.stable(source)
        self.assertLess(formatted.index(b'/* before */'),formatted.index(b'x:'))
        self.assertLess(formatted.index(b'/* type */'),formatted.index(b', y:'))
        self.assertIn(b'x /* plus */ + /* rhs */ y',formatted)
        self.assertLess(formatted.index(b'/* end */'),formatted.rindex(b'}'))

    def test_configuration_indentation_tabs_and_braces(self):
        source='module test;fn f(){if(true){return;}else{return;}}'
        spaces=self.stable(source,'indent_width=2\nbrace_style="next_line"\n')
        self.assertIn(b'fn f()\n{\n  if (true)\n  {\n    return;',spaces)
        tabs=self.stable(source,'indent_width=4\nuse_tabs=true\n')
        self.assertIn(b'\n\tif (true) {\n\t\treturn;',tabs)

    def test_wrapping_width_preserve_always_and_commas(self):
        source='module test;fn example(first:i32,second:i32,third:i32):i32{return call(first,second,third);}'
        narrow=self.stable(source,'line_width=40\ntrailing_commas="multiline"\n')
        self.assertIn(b'fn example(\n    first: i32,\n    second: i32,\n    third: i32,\n)',narrow)
        wide=self.stable(source,'line_width=240\n')
        self.assertIn(b'fn example(first: i32, second: i32, third: i32)',wide)
        always=self.stable('module test;fn f(x:i32){call(x);}', 'wrap="always"\ntrailing_commas="multiline"\n')
        self.assertIn(b'call(\n        x,\n    );',always)
        preserve=self.stable('module test;fn f(x:i32,\ny:i32){}', 'wrap="preserve"\n')
        self.assertIn(b'fn f(\n    x: i32,\n    y: i32\n)',preserve)
        single=self.stable('module test;fn f(x:i32,y:i32){}', 'wrap="preserve"\nline_width=40\n')
        self.assertIn(b'fn f(x: i32, y: i32)',single)

    def test_wrapped_initializers_enums_and_trailing_comments(self):
        source='module test;enum Event{One{pub n:i32,pub m:i32},None}fn f(){let value=Value{n:1,m:2 /* keep */};discard match event{ok(x)=>x,err(e)=>0,};}'
        result=self.stable(source,'wrap="always"\ntrailing_commas="multiline"\n')
        self.assertIn(b'm: 2, /* keep */',result)
        self.assertIn(b'None,\n}',result)
        self.assertIn(b'ok(x) => x,',result)

    def test_configuration_matrix_on_representative_syntax(self):
        for wrapping in ('width','always','preserve'):
            for commas in ('preserve','multiline'):
                for braces in ('attached','next_line'):
                    config=f'wrap="{wrapping}"\ntrailing_commas="{commas}"\nbrace_style="{braces}"\nline_width=40\n'
                    for name in ('scalars','imports','results','arrays','aliases'):
                        with self.subTest(wrap=wrapping,commas=commas,braces=braces,fixture=name):
                            self.stable((ROOT/'tests/formatter'/f'{name}.input.cx').read_bytes(),config)

    def test_configuration_discovery_and_stdin_file_parity(self):
        (self.root/'crux-fmt.toml').write_text('indent_width=2\n')
        nested=self.root/'nested'; nested.mkdir()
        path=nested/'main.cx'; path.write_bytes(b'module test;fn f(){return;}')
        before=path.read_bytes()
        expected=self.format(before,logical=path)
        report=json.loads(self.invoke(path,'--format','json').stdout)
        self.assertEqual(path.read_bytes(),expected)
        self.assertTrue(report['files'][0]['written'])
        self.assertEqual(Path(report['files'][0]['config']),self.root/'crux-fmt.toml')
        self.assertIn(b'\n  return;',expected)
        (nested/'crux-fmt.toml').write_text('indent_width=3\n')
        expected=self.format(before,logical=path)
        self.assertIn(b'\n   return;',expected)
        explicit=self.root/'override.toml'; explicit.write_text('indent_width=5\n')
        result=self.invoke('--stdin','--stdin-filepath',path,'--config',explicit,data=before)
        self.assertIn(b'\n     return;',result.stdout)

    def test_ci_check_and_unchanged_files(self):
        path=self.root/'main.cx'; path.write_bytes(b'module test;fn f(){}')
        initial=(path.read_bytes(),path.stat().st_mtime_ns)
        report=json.loads(self.invoke(path,'--check','--format','json',expected=1).stdout)
        self.assertEqual(report['status'],'needs_formatting')
        self.assertFalse(report['files'][0]['written'])
        self.assertEqual((path.read_bytes(),path.stat().st_mtime_ns),initial)
        self.invoke(path)
        changed=(path.read_bytes(),path.stat().st_mtime_ns)
        self.invoke(path,'--check')
        self.invoke(path)
        self.assertEqual((path.read_bytes(),path.stat().st_mtime_ns),changed)
        self.assertFalse(list(self.root.glob('.crux-fmt-*')))

    def test_stdin_json_and_check_have_no_disk_writes(self):
        source=b'module test;fn f(){}'
        before=set(self.root.iterdir())
        report=json.loads(self.invoke('--stdin','--stdin-filepath',self.root/'unsaved.cx','--format','json',data=source).stdout)
        self.assertEqual(report['formatted_source'].encode(),self.format(source))
        self.assertFalse(report['files'][0]['written'])
        self.assertEqual(set(self.root.iterdir()),before)
        result=self.invoke('--stdin','--stdin-filepath',self.root/'unsaved.cx','--check',data=source,expected=1)
        self.assertEqual(result.stdout,b'')
        self.assertFalse((self.root/'unsaved.cx').exists())

    def test_raw_pointer_types(self):
        # H2.1a: pointer suffixes attach to the pointee, `const` stays spaced.
        source=b'module test;fn f(x:u8 *,y:const u8 * *,z:(const u8*)?,w:u8*[4]*){}'
        expected=b'module test;\nfn f(x: u8*, y: const u8**, z: (const u8*)?, w: u8*[4]*) {}\n'
        self.assertEqual(self.format(source),expected)
        self.stable(expected)
        # H2.1b: `&raw` / `&raw mut` keep `&` tight and the operand spaced.
        source=b'module test;fn f(r:&i32){var x:i32=1;let p=& raw mut x;let q=&raw  x;let s=&raw *r;}'
        formatted=self.format(source)
        for want in (b'= &raw mut x;',b'= &raw x;',b'= &raw *r;'):
            self.assertIn(want,formatted)
        self.stable(formatted)

    def test_invalid_or_unsupported_input_never_edits(self):
        cases=[b'',b'// comment only',b'module test;fn f(',b'module test;fn f(){let x=;}',
               b'module test;/* unterminated',b'module test;fn f(){let x=spawn g();}',
               b'module test;@unqualified struct A{}',b'module test;fn f(){let x=fn[move y](){};}',
               b'module test;\xff',b'module test;\x00',
               # IS1 A5: an `impl` block (E0003, SA.11) refuses like any syntax error, no crash.
               b'module test;interface I{fn a(self:&Self):i32;}struct S{}impl I for S{fn a(self:&S):i32{return 1;}}']
        for source in cases:
            with self.subTest(source=source):
                path=self.root/'bad.cx'; path.write_bytes(source)
                report=json.loads(self.invoke(path,'--format','json',expected=2).stdout)
                self.assertEqual(path.read_bytes(),source)
                self.assertEqual(report['diagnostics'][0]['code'],'FMT0003')
                self.assertEqual(report['files'],[])
                self.assertFalse(self.invoke('--stdin','--stdin-filepath',path,data=source,expected=2).stdout)

    def test_batch_validation_precedes_all_writes(self):
        good=self.root/'good.cx'; good.write_bytes(b'module test;fn f(){}')
        bad=self.root/'bad.cx'; bad.write_bytes(b'module test;fn f(')
        original=good.read_bytes()
        report=json.loads(self.invoke(good,bad,'--format','json',expected=2).stdout)
        self.assertEqual(good.read_bytes(),original)
        self.assertFalse(report['files'][0]['written'])
        self.invoke(good,good,'--format','json',expected=2)
        self.assertEqual(good.read_bytes(),original)
        nested=self.root/'nested';nested.mkdir()
        (nested/'crux-fmt.toml').write_text('unknown=true')
        second=nested/'second.cx';second.write_bytes(original)
        report=json.loads(self.invoke(good,second,'--format','json',expected=2).stdout)
        self.assertEqual(good.read_bytes(),original)
        self.assertFalse(report['files'][0]['written'])

    def test_invalid_configuration_and_arguments(self):
        source=self.root/'main.cx'; source.write_bytes(b'module test;fn f(){}')
        cases=['indent_width=0','indent_width=17','indent_width=2.0','use_tabs=1','line_width=39',
               'line_width=241','brace_style="guess"','wrap="binary"','trailing_commas="never"',
               'unknown=true','[format]\nindent_width=4','indent_width=','newline="cr"','newline=true',
               'newline="CRLF"']
        original=source.read_bytes()
        config=self.root/'options.toml'
        for text in cases:
            with self.subTest(config=text):
                config.write_text(text)
                report=json.loads(self.invoke(source,'--config',config,'--format','json',expected=2).stdout)
                self.assertEqual(report['diagnostics'][0]['code'],'FMT0001')
                self.assertEqual(source.read_bytes(),original)
        for arguments in ([],['--stdin'],['--stdin-filepath',source],[source,'--stdin','--stdin-filepath',source],
                          [source,'--config'],[source,'--config',self.root/'missing.toml'],['--unknown']):
            self.invoke(*arguments,expected=2)

    def test_no_compiler_type_check_dependency_acquisition_or_build(self):
        copied=self.root/TOOL.name; shutil.copyfile(TOOL,copied); copied.chmod(copied.stat().st_mode|0o111)
        source='module test;import unavailable::Thing;fn inspect(value:&Unknown){let invalid:bool=123;missing(value);}'
        env=dict(os.environ); env['PATH']=''; env.pop('INCLUDE',None); env.pop('LIB',None)
        before=set(self.root.iterdir())
        result=self.format(source,tool=copied,env=env)
        self.assertIn(b'import unavailable::Thing;',result)
        self.assertIn(b'let invalid: bool = 123;',result)
        self.assertEqual(set(self.root.iterdir()),before)
        self.assertFalse((self.root/'.crux').exists())

    def test_examples_and_adversarial_whitespace(self):
        for path in sorted((ROOT/'examples').rglob('*.cx')):
            if path.is_file():
                with self.subTest(path=path.relative_to(ROOT)):
                    self.stable(path.read_bytes())
        rng=random.Random(42)
        tokens=['module','test',';','fn','f','(','x',':','i32',')',':','i32','{','return','x','+','1',';','}']
        for unused in range(24):
            source=''.join(token+rng.choice([' ','\n','\t',' /* keep */ ']) for token in tokens)
            self.stable(source)

    def test_nesting_refusal_is_structured(self):
        # The parser's depth guard is stack-derived (the old fixed cap was 256): 400 levels format,
        # absurd nesting gets a structured E0002 instead of overflowing the stack.
        deep=lambda n:b'module test;fn f():i32{return '+b'('*n+b'1'+b')'*n+b';}'
        self.invoke('--stdin','--stdin-filepath',self.root/'main.cx','--format','json',data=deep(400),expected=0)
        report=json.loads(self.invoke('--stdin','--stdin-filepath',self.root/'main.cx','--format','json',data=deep(100000),expected=2).stdout)
        self.assertTrue(any(item['code']=='E0002' for item in report['diagnostics']))

    def limited(self,limit):
        """Environment with the test-only CRUX_INTERNAL_SOURCE_LIMIT lowering the per-file bound
        (the real bound, INT32_MAX - 1 bytes, would need 2 GiB fixtures)."""
        env=dict(os.environ);env['CRUX_INTERNAL_SOURCE_LIMIT']=str(limit)
        return env

    def test_expanded_output_is_bounded_before_editing(self):
        # 120 KB that formats to ~4.4 MB (indentation), against a 4 MiB bound.
        limit=4*1024*1024
        source=b'module test;fn f(){'+b'{'*100+b'discard 1;'*12000+b'}'*100+b'}'
        path=self.root/'large.cx';path.write_bytes(source)
        report=json.loads(self.invoke(path,'--format','json',expected=2,env=self.limited(limit)).stdout)
        self.assertEqual(report['diagnostics'][0]['code'],'FMT0001')
        self.assertIn('per-file source limit of %d bytes'%limit,report['diagnostics'][0]['message'])
        self.assertEqual(path.read_bytes(),source)

    def test_file_count_is_not_capped(self):
        # The prototype refused more than 128 file arguments. Names relative to cwd keep the
        # command line under the Windows 32767-character limit however deep the work directory is.
        names=[]
        for index in range(300):
            path=self.root/('m%d.cx'%index);path.write_bytes(b'module m%d;\n'%index);names.append(path.name)
        self.invoke('--check',*names)

    def checked(self,*arguments,cwd=None,expected=0,env=None):
        run=subprocess.run([str(TOOL),'fmt','--check','--format','json',*map(str,arguments)],
                           cwd=cwd or self.root,capture_output=True,timeout=60,
                           env=dict(os.environ,**env) if env else None)
        self.assertEqual(run.returncode,expected,run.stdout.decode(errors='replace')+run.stderr.decode(errors='replace'))
        return json.loads(run.stdout)

    def test_package_directory_and_list_inputs(self):
        # Project-scale input without one argument per file (a Windows command line holds about
        # 270 deep paths): no operand = the package's sources, DIR = its .cx files, @LIST = paths.
        package=self.root/'pkg'
        files={'crux.toml':"[package]\nentry = 'src/main.cx'\nname = 'pkg'\nversion = '0.1.0'\n",
               'src/main.cx':'module main;\n','src/sub/deep.cx':'module sub;\n',
               'tests/t.cx':'module t;\n','examples/e.cx':'module e;\n',
               'src/.hidden/h.cx':'module h;\n','src/vendor/v.cx':'module v;\n',
               'src/nested/crux.toml':"[package]\nentry = 'src/n.cx'\nname = 'nested'\nversion = '0.1.0'\n",
               'src/nested/src/n.cx':'module n;\n','other/o.cx':'module o;\n','src/notes.txt':'x'}
        for name,text in files.items():
            path=package/name;path.parent.mkdir(parents=True,exist_ok=True);path.write_bytes(text.encode())
        paths=lambda report:sorted(Path(item['path']).relative_to(package.resolve()).as_posix() for item in report['files'])
        expected=['examples/e.cx','src/main.cx','src/sub/deep.cx','tests/t.cx']
        self.assertEqual(paths(self.checked(cwd=package)),expected)
        self.assertEqual(paths(self.checked(cwd=package/'src/sub')),expected)  # found upwards
        self.assertEqual(paths(self.checked('other','src/sub',cwd=package)),['other/o.cx','src/sub/deep.cx'])
        # A file also reached through a directory is formatted once; naming it twice is an error.
        self.assertEqual(paths(self.checked('src','src/main.cx',cwd=package)),['src/main.cx','src/nested/src/n.cx','src/sub/deep.cx'])
        twice=self.checked('src/main.cx','src/main.cx',cwd=package,expected=2)
        self.assertIn('duplicate formatter target',twice['diagnostics'][0]['message'])
        outside=self.checked(cwd=self.root,expected=2)
        self.assertEqual(outside['diagnostics'][0]['code'],'FMT0001')
        # 3000 absolute paths (far past any command line) through a BOM + CRLF list.
        many=self.root/'many';many.mkdir()
        names=[]
        for index in range(3000):
            path=many/('module_with_a_long_descriptive_name_%04d.cx'%index)
            path.write_bytes(b'module m%d;\n'%index);names.append(str(path.resolve()))
        listing=self.root/'list.txt';listing.write_bytes(b'\xef\xbb\xbf'+'\r\n'.join(names).encode()+b'\r\n\r\n')
        self.assertEqual(len(self.checked('@'+str(listing))['files']),3000)
        missing=self.checked('@'+str(self.root/'absent.txt'),expected=2)
        self.assertEqual(missing['diagnostics'][0]['code'],'FMT0002')
        # The list is untrusted metadata: exactly the metadata limit is read, one byte more refused.
        limit={'CRUX_INTERNAL_METADATA_LIMIT':'65536'}
        bounded=self.root/'bounded.txt'
        head=(str((many/'module_with_a_long_descriptive_name_0000.cx').resolve())+'\n').encode()
        bounded.write_bytes(head+b'\n'*(65536-len(head)))
        self.assertEqual(len(self.checked('@'+str(bounded),env=limit)['files']),1)
        bounded.write_bytes(head+b'\n'*(65537-len(head)))
        refused=self.checked('@'+str(bounded),env=limit,expected=2)
        self.assertEqual(refused['diagnostics'][0]['code'],'FMT0001')
        self.assertIn('path list exceeds',refused['diagnostics'][0]['message'])
        # Review finding: listed paths are relative to the current directory (not the list's).
        lists=self.root/'lists';lists.mkdir()
        relative=lists/'relative.txt';relative.write_bytes(b'many/module_with_a_long_descriptive_name_0001.cx\n')
        self.assertEqual(len(self.checked('@'+str(relative),cwd=self.root)['files']),1)
        self.assertEqual(self.checked('@'+str(relative),cwd=lists,expected=2)['diagnostics'][0]['code'],'FMT0002')
        # A NUL cut the path at the OS boundary silently, and invalid UTF-8 surfaced a bare OS
        # error: both are refused as FMT0001 naming the list and line, before anything is read.
        for name,line in (('nul',head.rstrip(b'\n')+b'\0.bak'),('utf8',b'bad\xff.cx')):
            with self.subTest(name=name):
                listing=lists/(name+'.txt');listing.write_bytes(b'\n'+head.rstrip(b'\n')+b'\r\n'+line+b'\n')
                report=self.checked('@'+str(listing),expected=2)
                self.assertEqual(report['diagnostics'][0]['code'],'FMT0001',report)
                self.assertIn('@'+str(listing)+':3: ',report['diagnostics'][0]['message'])
                self.assertIn('NUL byte' if name=='nul' else 'not valid UTF-8',report['diagnostics'][0]['message'])

    def test_help_names_every_operand_kind(self):
        # Review finding: `crux --help` still advertised `crux fmt FILE...` only.
        top=subprocess.run([str(TOOL),'--help'],capture_output=True,text=True,timeout=60)
        self.assertIn('crux fmt [FILE|DIR|@LIST]...',top.stdout+top.stderr)
        own=subprocess.run([str(TOOL),'fmt','--help'],capture_output=True,text=True,timeout=60)
        self.assertIn('relative to the current directory',own.stdout)

    def test_directory_walk_skips_links(self):
        # Review finding: a symlinked file or directory below a DIR operand or the package is
        # neither followed nor formatted (a rename would replace the link with a file).
        package=self.root/'linked';(package/'src').mkdir(parents=True)
        (package/'crux.toml').write_bytes(b"[package]\nentry = 'src/main.cx'\nname = 'linked'\nversion = '0.1.0'\n")
        (package/'src/main.cx').write_bytes(b'module main;\n')
        outside=self.root/'outside';outside.mkdir()
        (outside/'o.cx').write_bytes(b'module o;\n')
        try:
            os.symlink(outside/'o.cx',package/'src/file_link.cx')
            os.symlink(outside,package/'src/dir_link',target_is_directory=True)
        except OSError as error:
            self.skipTest(f'cannot create symlinks here: {error}')
        names=lambda report:sorted(Path(item['path']).name for item in report['files'])
        self.assertEqual(names(self.checked('src',cwd=package)),['main.cx'])
        self.assertEqual(names(self.checked(cwd=package)),['main.cx'])

    def refused(self,path,text,*arguments,env=None):
        report=json.loads(self.invoke(path,*arguments,'--format','json',expected=2,env=env).stdout)
        self.assertEqual(report['diagnostics'][0]['code'],'FMT0001',report)
        self.assertIn(text,report['diagnostics'][0]['message'])

    def test_source_and_configuration_over_limit_are_refused(self):
        source=self.root/'main.cx';source.write_text('module test;\n')
        config=self.root/'large.toml';config.write_bytes(b'#'*65536+b'\n')
        self.refused(source,'64 KiB','--config',config)
        limit=64*1024
        large=self.root/'large.cx';large.write_bytes(b' '*(limit+1))
        self.refused(large,'per-file source limit of %d bytes'%limit,env=self.limited(limit))
        large.write_bytes(b'module test;\n'.ljust(limit-1,b' ')+b'\n')
        self.invoke(large,env=self.limited(limit))
        self.assertEqual(large.read_bytes(),b'module test;\n')
        # Standard input has the same bound.
        report=json.loads(self.invoke('--stdin','--stdin-filepath',self.root/'main.cx','--format','json',
                                      data=b' '*(limit+1),expected=2,env=self.limited(limit)).stdout)
        self.assertIn('per-file source limit of %d bytes'%limit,report['diagnostics'][0]['message'])

    @unittest.skipUnless(sys.platform.startswith('linux'),'needs /proc files that report size 0')
    def test_limits_count_bytes_read_not_stat_size(self):
        # /proc files report st_size 0 whatever they hold, so a stat-based check passes them and
        # the whole file used to be read before any limit applied. (No readable /proc file is
        # reliably over the ~2 GiB per-file source limit, so only the configuration limit is covered here.)
        with open('/proc/kallsyms','rb') as kallsyms:
            if len(kallsyms.read(65537))<=65536:
                self.skipTest('/proc/kallsyms is under 64 KiB here')
        nested=self.root/'proc';nested.mkdir()
        source=nested/'main.cx';source.write_text('module test;\n')
        os.symlink('/proc/kallsyms',nested/'crux-fmt.toml')
        self.refused(source,'64 KiB')

    def test_import_order_and_numeric_spelling_are_preserved(self):
        source='module test;import z::Value;import a::Value as Other;fn f(){let x=1_000u32;let y=1.00e+02f64;discard x;discard y;}'
        formatted=self.stable(source)
        self.assertLess(formatted.index(b'import z::Value;'),formatted.index(b'import a::Value as Other;'))
        self.assertIn(b'1_000u32',formatted)
        self.assertIn(b'1.00e+02f64',formatted)

    def test_tuples_and_destructuring_patterns(self):
        source=(
            'module test;\n'
            'struct Point{x:i32;y:i32;}\n'
            'fn pair():(i32,(i32,Point)){return(1,(2,Point{x:3,y:4}));}\n'
            'fn f(xs:Slice<i32>){\n'
            '    let(a,(var b,p))=pair();\n'
            '    let{x,y:py}=p;\n'
            '    let v=pair().1.0+pair().1.1.x+pair().1.1.y;\n'
            '    var t=((1,2),(3,4));\n'
            '    t.0.1=5;\n'
            '    for((i,elem)in xs.enumerate()){discard i;discard elem;}\n'
            '    match (a,b) {\n'
            '        (-1,{x:-2})=>{}\n'
            '        (0,1..=3)=>{}\n'
            '        _=>{discard x;discard py;discard v;}\n'
            '    }\n'
            '}\n'
        )
        formatted=self.stable(source)
        self.assertIn(b'fn pair(): (i32, (i32, Point)) {',formatted)
        self.assertIn(b'return (1, (2, Point { x: 3, y: 4 }));',formatted)
        self.assertIn(b'let (a, (var b, p)) = pair();',formatted)
        self.assertIn(b'let { x, y: py } = p;',formatted)
        self.assertIn(b'pair().1.0 + pair().1.1.x + pair().1.1.y;',formatted)
        self.assertIn(b't.0.1 = 5;',formatted)
        self.assertIn(b'for ((i, elem) in xs.enumerate()) {',formatted)
        self.assertIn(b'(-1, { x: -2 }) => {}',formatted)

    def test_user_annotations_and_const_for(self):
        source=(
            'module tags;\n'
            '@meta::annotation("field","struct")\n'
            '@meta::fields("all")\n'
            'pub struct Tag{pub name:StringView="a";pub count:u32=1;}\n'
            '@tags::Tag{name:"p",count:2}@layout::align(8) pub struct Player{'
            '@tags::Tag{name:"hp",count:1}@json::Skip pub hp:u32;'
            'score:i32;}\n'
            '@tags::Tag enum Msg{@tags::Tag Ping{@tags::Tag{name:"v",count:3} pub v:u32},Pong}\n'
            '@tags::Tag fn walk<T>(v:&T){'
            'const for(f in meta::fields<T>()){discard f.name();}'
            'const for<F:Encode>(f in meta::fields<T>()){discard f.name();}'
            '}\n'
        )
        formatted=self.stable(source)
        self.assertIn(b'@meta::annotation("field", "struct")\n@meta::fields("all")\npub struct Tag {',formatted)
        self.assertIn(b'@tags::Tag { name: "p", count: 2 }\n@layout::align(8)\npub struct Player {',formatted)
        self.assertIn(b'    @tags::Tag { name: "hp", count: 1 }\n    @json::Skip\n    pub hp: u32;\n',formatted)
        self.assertIn(b'@tags::Tag\nenum Msg {',formatted)
        self.assertIn(b'    @tags::Tag\n    Ping {\n        @tags::Tag { name: "v", count: 3 }\n        pub v: u32\n    },',formatted)
        self.assertIn(b'@tags::Tag\nfn walk<T>(v: &T) {',formatted)
        self.assertIn(b'    const for (f in meta::fields<T>()) {\n',formatted)
        self.assertIn(b'    const for <F: Encode>(f in meta::fields<T>()) {\n',formatted)
        wrapped=self.stable(source,'wrap="always"\ntrailing_commas="multiline"\n')
        self.assertIn(b'@tags::Tag {\n    name: "p",\n    count: 2,\n}\n@layout::align(8)\npub struct Player {',wrapped)

    def test_package_sources_with_git_selectors_never_fetch(self):
        # Finding 5: `crux fmt` with no operands succeeds on packages declaring tag/branch/version/
        # short-rev git dependencies even before `crux fetch` or without network access.
        pkg=self.root/'git_fmt_pkg'
        (pkg/'src').mkdir(parents=True)
        (pkg/'src/main.cx').write_text('module main;\nfn main(): i32 {\n    return 0;\n}\n')
        for selector in ('tag = "v1.0.0"',
                         'branch = "main"',
                         'version = "^1.0"',
                         'rev = "0123456"'):
            with self.subTest(selector=selector):
                (pkg/'crux.toml').write_text(
                    '[package]\nname = "git_fmt_pkg"\nversion = "0.1.0"\n\n'
                    f'[dependencies]\ncommon = {{ git = "https://example.invalid/repo.git", {selector} }}\n')
                report=self.checked(cwd=pkg)
                self.assertEqual(len(report['files']),1)

if __name__=='__main__':
    unittest.main(verbosity=2,failfast=True)
