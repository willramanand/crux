"""`crux lsp` acceptance over real stdio pipes: framing, bounds, overlays, positions, features.

Analysis never generates code; every test checks the server stays alive after bounded input.
"""
import json
import math
import os
from pathlib import Path
import queue
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from urllib.parse import quote, unquote, urlparse

from ctest_shard import load_tests  # noqa: F401  (CRUX_TEST_SHARD=i/n, gate-speed-t1.md ### 8)
from host_timing import SCALE, Stopwatch
from work_dir import work_dir

TOOL=Path(sys.argv[1]).resolve()
WORK=work_dir(sys.argv[2])
sys.argv[1:]=sys.argv[3:]
TIMEOUT=30*SCALE # hang guard; shared-host load scales it (host_timing.py)

def bound(name):
    """A `constexpr size_t name = N;` from src/lsp/bounds.hpp, so tests track the real cap."""
    text=(Path(__file__).resolve().parent.parent/'src'/'lsp'/'bounds.hpp').read_text(encoding='utf-8')
    found=re.search(r'constexpr\s+size_t\s+'+name+r"\s*=\s*([0-9']+)\s*;",text)
    assert found,f'{name} not in bounds.hpp'
    return int(found.group(1).replace("'",''))

def uri(path):
    text=Path(path).resolve().as_posix()
    return 'file://'+('' if text.startswith('/') else '/')+quote(text,safe='/:')

def uri_key(value):
    path=unquote(urlparse(value).path)
    if os.name=='nt' and len(path)>2 and path[0]=='/' and path[2]==':': path=path[1:]
    return os.path.normcase(os.path.normpath(path))

def merged(base,extra):
    """Deep-merge dict `extra` into a copy of `base` (extra wins on non-dict leaves)."""
    out=dict(base)
    for key,value in extra.items():
        out[key]=merged(out[key],value) if isinstance(value,dict) and isinstance(out.get(key),dict) else value
    return out

def frame(message):
    body=json.dumps(message).encode() if not isinstance(message,bytes) else message
    return b'Content-Length: %d\r\n\r\n'%len(body)+body

class Client:
    def __init__(self,cwd,env=None):
        self.log=open(Path(cwd)/'server-stderr.txt','ab')
        self.process=subprocess.Popen([str(TOOL),'lsp','--stdio'],stdin=subprocess.PIPE,
                                      stdout=subprocess.PIPE,stderr=self.log,cwd=cwd,
                                      env=None if env is None else {**os.environ,**env})
        self.inbox=queue.Queue()
        self.seen=[]
        self.next_id=0
        threading.Thread(target=self.read,daemon=True).start()

    def read(self):
        stream=self.process.stdout
        try:
            while True:
                length=None
                while True:
                    line=stream.readline()
                    if not line: self.inbox.put(None); return
                    if line==b'\r\n': break
                    name,_,value=line.decode().partition(':')
                    if name.lower()=='content-length': length=int(value)
                body=stream.read(length)
                self.inbox.put(json.loads(body))
        except Exception:
            self.inbox.put(None)

    def write(self,data):
        self.process.stdin.write(data)
        self.process.stdin.flush()

    def send(self,*messages):
        self.write(b''.join(frame(m) for m in messages))

    def notify(self,method,params):
        self.send({'jsonrpc':'2.0','method':method,'params':params})

    def request_message(self,method,params):
        self.next_id+=1
        return self.next_id,{'jsonrpc':'2.0','id':self.next_id,'method':method,'params':params}

    def wait(self,predicate,timeout=TIMEOUT):
        for message in self.seen:
            if predicate(message):
                self.seen.remove(message)
                return message
        while True:
            try: message=self.inbox.get(timeout=timeout)
            except queue.Empty: raise AssertionError('timed out waiting for server message')
            if message is None: raise AssertionError('server closed its output')
            if predicate(message): return message
            self.seen.append(message)

    def response(self,id):
        return self.wait(lambda m: m.get('id')==id and 'method' not in m)

    def request(self,method,params):
        id,message=self.request_message(method,params)
        self.send(message)
        return self.response(id)

    def result(self,method,params):
        response=self.request(method,params)
        assert 'error' not in response,response
        return response['result']

    def diagnostics(self,path,version=None):
        key=uri_key(uri(path))
        def match(m):
            if m.get('method')!='textDocument/publishDiagnostics': return False
            p=m['params']
            return uri_key(p['uri'])==key and (version is None or p.get('version')==version)
        return self.wait(match)['params']

    def published(self):
        return [m for m in self.seen if m.get('method')=='textDocument/publishDiagnostics']

    def initialize(self,encodings=None,options=None,folders=None,extra=None,document_changes=True):
        capabilities={'general':{'positionEncodings':encodings}} if encodings is not None else {}
        # VS Code and Zed both announce versioned edits; False = the rename `changes` fallback.
        if document_changes: capabilities['workspace']={'workspaceEdit':{'documentChanges':True}}
        extra=dict(extra or {})
        # Merge extra capabilities into the defaults: replacing the dict would drop documentChanges.
        params={'processId':None,'rootUri':None,
                'capabilities':merged(capabilities,extra.pop('capabilities',{})),**extra}
        if folders is not None:
            params['workspaceFolders']=[{'uri':uri(f),'name':Path(f).name} for f in folders]
        if options is not None: params['initializationOptions']=options
        result=self.result('initialize',params)
        self.capabilities=result['capabilities']
        self.notify('initialized',{})
        return result

    def open(self,path,text,version=1):
        self.notify('textDocument/didOpen',{'textDocument':{'uri':uri(path),'languageId':'crux',
                                                            'version':version,'text':text}})

    def alive(self):
        id,message=self.request_message('crux/ping',{})
        self.send(message)
        response=self.response(id)
        assert response['error']['code']==-32601,response

    def exit_code(self,timeout=TIMEOUT):
        try: return self.process.wait(timeout=timeout)
        finally: self.close()

    def stop(self):
        if self.process.poll() is None:
            try:
                self.request('shutdown',None)
                self.notify('exit',None)
            except (OSError,AssertionError):
                pass
        code=self.exit_code()
        return code

    def close(self):
        if self.process.poll() is None: self.process.kill(); self.process.wait()
        for stream in (self.process.stdin,self.process.stdout):
            try: stream.close()
            except OSError: pass
        self.log.close()

def errors(params):
    return [d for d in params['diagnostics'] if d.get('severity')==1]

# StringView slice 3: the type's hover is the std leaf's declaration (D780 lang item).
STRING_VIEW_HOVER='```crux\nmodule std::string::view\npub ref struct StringView\n```'

def position(text,offset,utf8):
    """LSP position of a character offset in a Python string."""
    before=text[:offset]
    line=before.count('\n')
    start=before.rfind('\n')+1
    prefix=before[start:]
    units=len(prefix.encode('utf-8')) if utf8 else len(prefix.encode('utf-16-le'))//2
    return {'line':line,'character':units}

class LspTests(unittest.TestCase):
    def setUp(self):
        self.root=Path(tempfile.mkdtemp(prefix='lsp work-',dir=WORK)).resolve()
        self.clients=[]

    def tearDown(self):
        for client in self.clients:
            if client.process.poll() is None: client.close()
        # The server leaves through _Exit, so a sanitizer report never changes its exit code:
        # the TSan / ASan builds (G10) fail on the report in its stderr instead.
        log=self.root/'server-stderr.txt'
        text=log.read_text(errors='replace') if log.exists() else ''
        for marker in ('WARNING: ThreadSanitizer','ERROR: AddressSanitizer','runtime error:'):
            self.assertNotIn(marker,text,f'sanitizer report in {log}')

    def client(self,env=None,**initialize):
        client=Client(self.root,env)
        self.clients.append(client)
        if initialize is not None: client.initialize(**initialize)
        return client

    def raw_client(self,env=None):
        client=Client(self.root,env)
        self.clients.append(client)
        return client

    def write(self,name,text):
        path=self.root/name
        path.parent.mkdir(parents=True,exist_ok=True)
        path.write_bytes(text.encode())
        return path

    def snapshot(self):
        return {str(p.relative_to(self.root)):p.read_bytes() for p in self.root.rglob('*')
                if p.is_file() and p.name!='server-stderr.txt'}

    # ----- lifecycle and framing -----
    def test_lifecycle_and_encoding_negotiation(self):
        client=self.raw_client()
        early=client.request('textDocument/hover',{})
        self.assertEqual(early['error']['code'],-32002)
        capabilities=client.initialize()['capabilities']
        self.assertEqual(capabilities['positionEncoding'],'utf-16')
        self.assertEqual(capabilities['textDocumentSync']['change'],2)
        for name in ('hoverProvider','definitionProvider','documentSymbolProvider','completionProvider',
                     'documentFormattingProvider','documentRangeFormattingProvider','signatureHelpProvider',
                     'foldingRangeProvider','selectionRangeProvider','referencesProvider',
                     'documentHighlightProvider','workspaceSymbolProvider','renameProvider'):
            self.assertTrue(capabilities[name],name)
        self.assertEqual(capabilities['signatureHelpProvider'],
                         {'triggerCharacters':['(',','],'retriggerCharacters':[',']})
        self.assertEqual(capabilities['renameProvider'],{'prepareProvider':True})
        self.assertEqual(capabilities['workspace'],
                         {'workspaceFolders':{'supported':True,'changeNotifications':True}})
        self.assertEqual(client.request('initialize',{'capabilities':{}})['error']['code'],-32600)
        self.assertEqual(client.request('textDocument/codeLens',{})['error']['code'],-32601)
        client.notify('crux/unknownNotification',{})
        client.notify('$/setTrace',{'value':'off'})
        self.assertIsNone(client.result('shutdown',None))
        self.assertEqual(client.request('textDocument/hover',{})['error']['code'],-32600)
        client.notify('exit',None)
        self.assertEqual(client.exit_code(),0)
        utf8=self.client(encodings=['utf-16','utf-8'])
        utf8.alive()
        utf8.notify('exit',None)
        self.assertEqual(utf8.exit_code(),1,'exit without shutdown reports failure')
        other=self.client(encodings=['utf-32'])
        other.stop()

    def test_capabilities_and_options(self):
        report=json.loads(subprocess.run([str(TOOL),'capabilities','--format','json'],check=True,
                                         capture_output=True,timeout=TIMEOUT).stdout)
        self.assertIn('lsp',report['commands'])
        self.assertEqual(report['language_server']['transport'],'stdio')
        self.assertFalse(report['language_server']['code_generation'])
        rejected=subprocess.run([str(TOOL),'lsp','--tcp'],capture_output=True,timeout=TIMEOUT,
                                stdin=subprocess.DEVNULL)
        self.assertEqual(rejected.returncode,1)
        self.assertIn(b'unsupported option',rejected.stderr)

    def test_end_of_input_exits(self):
        client=self.client()
        client.process.stdin.close()
        self.assertEqual(client.exit_code(),1)

    def test_framing_bounds_are_fatal_without_hang(self):
        cases={
            'oversized length':b'Content-Length: 16777217\r\n\r\n',
            'missing length':b'Content-Type: application/vscode-jsonrpc\r\n\r\n{}',
            'malformed header':b'Content-Length 2\r\n\r\n{}',
            'invalid length':b'Content-Length: -4\r\n\r\n',
            'duplicate length':b'Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}',
            'oversized header':b'X-Padding: '+b'a'*9000,
        }
        for name,data in cases.items():
            with self.subTest(name):
                client=self.raw_client()
                client.write(data)
                self.assertEqual(client.exit_code(),2,name)

    def test_json_bounds_reject_and_stay_alive(self):
        client=self.client()
        cases={
            'invalid':b'{"jsonrpc":',
            'depth':b'['*65+b']'*65,
            'array':b'['+b','.join([b'0']*100001)+b']',
            'members':b'{'+b','.join(b'"k%d":0'%i for i in range(4097))+b'}',
            'string':json.dumps({'jsonrpc':'2.0','method':'x','params':{'s':'a'*(8*1024*1024+1)}}).encode(),
            'utf8':b'{"jsonrpc":"2.0","method":"\xff"}',
            'surrogate':b'{"s":"\\ud800"}',
            'values':b'['+b','.join([b'['+b','.join([b'0']*99999)+b']']*11)+b']',
            'number':b'{"n":1'+b'0'*64+b'}',
        }
        for name,body in cases.items():
            with self.subTest(name):
                client.write(frame(body))
                response=client.wait(lambda m: 'error' in m and m.get('id') is None)
                self.assertEqual(response['error']['code'],-32700,name)
                client.alive()
        ok_depth=b'{"jsonrpc":"2.0","method":"crux/nested","params":{"a":'+b'['*60+b']'*60+b'}}'
        client.write(frame(ok_depth))
        client.alive()
        client.send({'jsonrpc':'2.0','id':{'bad':1},'method':'x'})
        self.assertEqual(client.wait(lambda m: m.get('id') is None and 'error' in m)['error']['code'],-32600)
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_document_bounds(self):
        client=self.client()
        big=self.root/'big.cx'
        client.open(big,'module big;\n'+'// '+'x'*(4*1024*1024)+'\n')
        message=client.wait(lambda m: m.get('method')=='window/showMessage')
        self.assertIn('4 MiB',message['params']['message'])
        refused=client.diagnostics(big)
        self.assertEqual(refused['diagnostics'][0]['code'],'E0002')
        self.assertIsNone(client.result('textDocument/hover',{'textDocument':{'uri':uri(big)},
                                                              'position':{'line':0,'character':0}}))
        # A full-text replacement under the limit restores analysis.
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(big),'version':2},
                                                'contentChanges':[{'text':'module big;\n'}]})
        self.assertEqual(errors(client.diagnostics(big,2)),[])
        # More than 1024 edits in one change refuses the document.
        edits=[{'range':{'start':{'line':0,'character':0},'end':{'line':0,'character':0}},'text':''}]*1025
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(big),'version':3},
                                                'contentChanges':edits})
        self.assertIn('1024',client.diagnostics(big,3)['diagnostics'][0]['message'])
        client.alive()
        # Growing past the limit incrementally is refused too.
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(big),'version':4},
                                                'contentChanges':[{'text':'module big;\n'}]})
        client.diagnostics(big,4)
        grow={'range':{'start':{'line':1,'character':0},'end':{'line':1,'character':0}},
              'text':'// '+'y'*(4*1024*1024)}
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(big),'version':5},
                                                'contentChanges':[grow]})
        self.assertEqual(client.diagnostics(big,5)['diagnostics'][0]['code'],'E0002')
        self.assertEqual(client.stop(),0)

    def test_total_open_text_limit(self):
        client=self.client()
        size=4*1024*1024-64
        for i in range(16):
            client.open(self.root/f'big{i}.cx',f'module big{i};\n//'+'x'*(size-20)+'\n')
        last=self.root/'last.cx'
        client.open(last,'module last;\n//'+'x'*(size-20)+'\n')
        message=client.wait(lambda m: m.get('method')=='window/showMessage')
        self.assertIn('64 MiB',message['params']['message'])
        self.assertEqual(client.diagnostics(last)['diagnostics'][0]['code'],'E0002')
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_open_document_limit(self):
        client=self.client()
        for i in range(256):
            client.open(self.root/f'm{i}.cx',f'module m{i};\n')
        extra=self.root/'extra.cx'
        client.open(extra,'module extra;\n')
        message=client.wait(lambda m: m.get('method')=='window/showMessage' and
                            'open-document limit' in m['params']['message'])
        self.assertIn('256',message['params']['message'])
        response=client.request('textDocument/hover',{'textDocument':{'uri':uri(extra)},
                                                      'position':{'line':0,'character':0}})
        self.assertEqual(response['error']['code'],-32602)
        client.notify('textDocument/didClose',{'textDocument':{'uri':uri(self.root/'m0.cx')}})
        client.open(extra,'module extra;\n')
        self.assertEqual(errors(client.diagnostics(extra)),[])
        self.assertEqual(client.stop(),0)

    def test_document_diagnostics_are_capped(self):
        # R3b.8 security review: per-declaration recovery (D222) reports one error per broken
        # declaration, so a hostile text could otherwise publish one diagnostic per function.
        # The server caps a document at 1000 errors plus one E0002 note.
        client=self.client()
        path=self.root/'many.cx'
        text='module many;\n'+''.join(f'fn item{i}() {{ let v: bool = {i}; }}\n' for i in range(1200))
        client.open(path,text)
        problems=errors(client.diagnostics(path))
        self.assertEqual(len(problems),1001)
        self.assertEqual(problems[-1]['code'],'E0002')
        self.assertTrue(all(p['code']=='E0102' for p in problems[:-1]),problems[0])
        client.alive()
        self.assertEqual(client.stop(),0)

    # ----- analysis -----
    def test_overlay_shadows_disk_and_close_restores_it(self):
        self.write('util.cx','module util;\npub fn value(): i32 { return 1; }\n')
        main=self.write('main.cx','module main;\nimport util;\nfn main(): i32 { return util::value(); }\n')
        before=self.snapshot()
        client=self.client()
        text='module main;\nimport util;\nfn main(): i32 { return util::extra(); }\n'
        client.open(main,text)
        self.assertTrue(errors(client.diagnostics(main)),'disk util has no extra()')
        util=self.root/'util.cx'
        client.open(util,'module util;\npub fn value(): i32 { return 1; }\npub fn extra(): i32 { return 2; }\n')
        self.assertEqual(errors(client.diagnostics(util)),[])
        self.assertEqual(errors(client.diagnostics(main)),[],'unsaved util overlay is used')
        definition=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
            'position':position(text,text.index('extra'),False)})
        self.assertEqual(uri_key(definition['uri']),uri_key(uri(util)))
        self.assertEqual(definition['range']['start'],{'line':2,'character':7})
        client.notify('textDocument/didClose',{'textDocument':{'uri':uri(util)}})
        self.assertEqual(client.diagnostics(util)['diagnostics'],[])
        self.assertTrue(errors(client.diagnostics(main)),'closing restores the disk text')
        self.assertEqual(client.stop(),0)
        self.assertEqual(self.snapshot(),before,'analysis writes no files')
        for pattern in ('*.o','*.obj','*.ll','*.exe','*.lock','.crux'):
            self.assertEqual(list(self.root.rglob(pattern)),[],pattern)

    def test_refused_import_is_not_read_from_disk(self):
        self.write('util.cx','module util;\npub fn value(): i32 { return 1; }\n')
        main=self.root/'main.cx'
        client=self.client()
        client.open(self.root/'util.cx','module util;\n// '+'x'*(4*1024*1024)+'\n')
        client.open(main,'module main;\nimport util;\nfn main(): i32 { return util::value(); }\n')
        diagnostics=errors(client.diagnostics(main))
        self.assertTrue(diagnostics)
        self.assertIn('editor analysis disabled',diagnostics[0]['message'])
        self.assertEqual(client.stop(),0)

    def test_coalesced_changes_never_publish_superseded_versions(self):
        path=self.root/'main.cx'
        client=self.client()
        client.open(path,'module main;\nfn main(): i32 { return 0; }\n')
        self.assertEqual(client.diagnostics(path,1)['version'],1)
        change=lambda v,text: {'jsonrpc':'2.0','method':'textDocument/didChange','params':{
            'textDocument':{'uri':uri(path),'version':v},'contentChanges':[{'text':text}]}}
        client.send(change(2,'module main;\nfn main(): i32 { return 2 }\n'),
                    change(3,'module main;\nfn main(): i32 { return 3; }\n'),
                    change(3,'module main;\nfn broken( {\n'),
                    change(1,'module main;\nfn broken( {\n'))
        final=client.diagnostics(path,3)
        self.assertEqual(errors(final),[],'stale or repeated versions are ignored')
        client.alive()
        self.assertNotIn(2,[m['params'].get('version') for m in client.published()])
        self.assertEqual(client.stop(),0)

    def test_repeated_analysis_with_persistent_pools(self):
        # Perf P1a M3: repeated analysis of the same multi-unit workspace across versions must not
        # leak cached Crux tables or stale thread_local state across persistent pool waves.
        for idx in range(1, 5):
            self.write(f'dep{idx}.cx', f'module dep{idx};\npub fn v{idx}(): i32 {{ return {idx}; }}\n')
        path=self.root/'main.cx'
        client=self.client()
        clean_src=(
            'module main;\nimport dep1;\nimport dep2;\nimport dep3;\nimport dep4;\n'
            'fn main(): i32 { return dep1::v1() + dep2::v2() + dep3::v3() + dep4::v4(); }\n'
        )
        bad_src=(
            'module main;\nimport dep1;\nimport dep2;\nimport dep3;\nimport dep4;\n'
            'fn main(): i32 { let bad: bool = dep1::v1(); return 0; }\n'
        )
        change = lambda v, text: client.notify('textDocument/didChange', {
            'textDocument': {'uri': uri(path), 'version': v},
            'contentChanges': [{'text': text}],
        })
        client.open(path, clean_src)
        self.assertEqual(errors(client.diagnostics(path, 1)), [])
        change(2, bad_src)
        self.assertTrue(errors(client.diagnostics(path, 2)))
        change(3, clean_src)
        self.assertEqual(errors(client.diagnostics(path, 3)), [])
        change(4, bad_src)
        self.assertTrue(errors(client.diagnostics(path, 4)))
        change(5, clean_src)
        self.assertEqual(errors(client.diagnostics(path, 5)), [])
        self.assertEqual(client.stop(), 0)

    def test_cancellation(self):
        path=self.root/'main.cx'
        client=self.client()
        client.open(path,'module main;\nfn main(): i32 { return 0; }\n')
        client.diagnostics(path)
        id,message=client.request_message('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                                'position':{'line':1,'character':4}})
        client.send(message,{'jsonrpc':'2.0','method':'$/cancelRequest','params':{'id':id}})
        self.assertEqual(client.response(id)['error']['code'],-32800)
        client.send({'jsonrpc':'2.0','method':'$/cancelRequest','params':{'id':999}})
        self.assertIn('contents',client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                                     'position':{'line':1,'character':4}}))
        self.assertEqual(client.stop(),0)

    def test_cancellation_ignores_ids_no_request_can_carry(self):
        path=self.root/'main.cx'
        client=self.client()
        client.open(path,'module main;\nfn main(): i32 { return 0; }\n')
        client.diagnostics(path)
        cancel=lambda id: {'jsonrpc':'2.0','method':'$/cancelRequest','params':{'id':id}}
        hover=lambda id: {'jsonrpc':'2.0','id':id,'method':'textDocument/hover','params':{
            'textDocument':{'uri':uri(path)},'position':{'line':1,'character':4}}}
        # Object ids and over-long strings are never remembered: 4096 of them would otherwise take
        # every slot and evict the real cancellation sent first.
        junk={'object':[{'k':i} for i in range(4096)],'long string':['x'*300+str(i) for i in range(4096)]}
        for id,(kind,ids) in zip((7001,7002),junk.items()):
            with self.subTest(kind):
                client.send(cancel(id),*[cancel(j) for j in ids])
                client.send(hover(id))
                self.assertEqual(client.response(id).get('error',{}).get('code'),-32800)
        client.send(cancel('y'*(8*1024*1024)),cancel([1,2]),cancel(None),cancel(1.5))
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_flood_is_bounded_by_backpressure(self):
        # Each change is ~1 MiB of source that every following hover re-analyzes, so the server
        # dispatches far slower than it can read. Queued bytes must stay near the 64 MiB inbox
        # bound instead of the server draining every frame into an unbounded queue.
        path=self.root/'main.cx'
        body=''.join(f'fn f{i}(a: i32): i32 {{\n    return a + {i};\n}}\n' for i in range(24000))
        text='module main;\n'+body+'fn main(): i32 { return 0; }\n'
        self.assertGreater(len(text),1024*1024)
        client=self.client()
        client.open(path,text)
        client.diagnostics(path,1)
        pairs,first=128,100000
        frames=[]
        for n in range(pairs):
            change={'jsonrpc':'2.0','method':'textDocument/didChange','params':{
                'textDocument':{'uri':uri(path),'version':n+2},'contentChanges':[{'text':text+'\n'*(n%2)}]}}
            frames.append(frame(change)+frame({'jsonrpc':'2.0','id':first+n,'method':'textDocument/hover',
                'params':{'textDocument':{'uri':uri(path)},'position':{'line':1,'character':4}}}))
        written=[0]
        def flood():
            try:
                for data in frames:
                    client.write(data)
                    written[0]+=1
            except (OSError,ValueError):
                pass
        writer=threading.Thread(target=flood,daemon=True)
        answered,peak=0,0
        deadline=time.monotonic()+12
        writer.start()
        while writer.is_alive() and time.monotonic()<deadline:
            try: message=client.inbox.get(timeout=0.02)
            except queue.Empty: message=False
            if message is None: self.fail('server closed its output during the flood')
            if message and first<=message.get('id',-1)<first+pairs and 'method' not in message:
                answered+=1
            peak=max(peak,written[0]-answered)
        client.close()
        writer.join(timeout=TIMEOUT)
        self.assertGreater(peak,8,'the flood reached the server faster than it dispatched')
        self.assertLessEqual(peak,76,'unanswered (~1 MiB) pairs past the 64 MiB inbox bound')

    def test_positions_utf16_utf8_non_bmp_crlf(self):
        original=('module main;\r\nfn main(): i32 {\r\n    /* \U0001F600é */ let value = 1;\r\n'
                  '    return valu;\r\n}\r\n')
        for encoding,utf8 in (('utf-16',False),('utf-8',True)):
            with self.subTest(encoding):
                path=self.root/f'{encoding}.cx'
                client=self.client(encodings=[encoding])
                text=original.replace('module main','module m'+encoding.replace('-',''))
                client.open(path,text)
                broken=errors(client.diagnostics(path,1))
                self.assertTrue(broken)
                # The diagnostic range is on line 3 and excludes the CR.
                self.assertEqual(broken[0]['range']['start']['line'],3)
                # Incremental edit after a non-BMP scalar on the same line: replace `1` with `2`.
                at=text.index('1;\r\n    return')
                client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':2},
                    'contentChanges':[{'range':{'start':position(text,at,utf8),
                                                'end':position(text,at+1,utf8)},'text':'2'}]})
                text=text[:at]+'2'+text[at+1:]
                # Fix the typo: insert `e` at the end of `valu` (line ending is CRLF).
                end=text.index('valu;')+4
                client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':3},
                    'contentChanges':[{'range':{'start':position(text,end,utf8),
                                                'end':position(text,end,utf8)},'text':'e'}]})
                text=text[:end]+'e'+text[end:]
                self.assertEqual(errors(client.diagnostics(path,3)),[],text)
                use=text.index('value;')
                hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                          'position':position(text,use+2,utf8)})
                self.assertIn('let value: i32',hover['contents']['value'])
                self.assertEqual(hover['range']['start'],position(text,use,utf8))
                declared=text.index('value = 2')
                definition=client.result('textDocument/definition',{'textDocument':{'uri':uri(path)},
                                                                    'position':position(text,use,utf8)})
                self.assertEqual(definition['range'],{'start':position(text,declared,utf8),
                                                      'end':position(text,declared+5,utf8)})
                # Past-the-end characters clamp to the line end, before the CR.
                clamp=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                          'position':{'line':2,'character':500}})
                self.assertIsNone(clamp)
                self.assertEqual(client.stop(),0)

    def test_incomplete_syntax_reports_without_crash(self):
        path=self.root/'main.cx'
        client=self.client()
        for version,text in enumerate(('module main;\nfn main(): i32 { return',
                                       'module main;\nstruct S { a: i32\nfn',
                                       'module',
                                       '\x00\x01',
                                       'module main; fn f() { '+'('*5000+' }',
                                       'module main; fn f(): i32 { return 0'+'+1'*200000+'; }',
                                       'module main; fn f(): i32 { return '+'-'*200000+'1; }'),start=1):
            if version==1: client.open(path,text)
            else:
                client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':version},
                                                        'contentChanges':[{'text':text}]})
            self.assertTrue(errors(client.diagnostics(path,version)),text[:40])
            for method in ('textDocument/hover','textDocument/definition'):
                client.request(method,{'textDocument':{'uri':uri(path)},'position':{'line':1,'character':3}})
            # Recovered syntax trees still list symbols; an unparseable text keeps the last outline.
            symbols=client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(path)}})
            self.assertIsInstance(symbols,list)
            self.assertEqual(client.result('textDocument/formatting',{'textDocument':{'uri':uri(path)},
                                           'options':{'tabSize':4,'insertSpaces':True}}),[])
        self.assertEqual(client.stop(),0)

    def test_cross_module_definition_through_alias_and_privacy(self):
        library=self.write('shapes/geometry.cx',
            'module shapes::geometry;\n\npub struct Holder {\n    pub width: i32;\n}\n\n'
            'pub fn area(b: &Holder): i32 {\n    return b.width;\n}\n\nfn hidden(): i32 {\n    return 1;\n}\n')
        text=('module main;\nimport shapes::geometry::Holder as Crate;\nimport shapes::geometry as geo;\n\n'
              'fn main(): i32 {\n    let item = Crate { width: 3 };\n    return geo::area(&item) + item.width;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        def at(needle,occurrence=0,shift=0):
            index=-1
            for _ in range(occurrence+1): index=text.index(needle,index+1)
            return {'textDocument':{'uri':uri(main)},'position':position(text,index+shift,False)}
        library_text=library.read_text()
        def declared(needle):
            index=library_text.index(needle)
            return {'start':position(library_text,index,False),'end':position(library_text,index+len(needle),False)}
        cases=(('Crate',1,'Holder','struct Holder'),('area',0,'area','fn area'),('width',0,'width','width: i32'),
               ('width',1,'width','width: i32'),('geo',1,None,'module shapes::geometry'))
        for needle,occurrence,target,detail in cases:
            with self.subTest(needle=needle,occurrence=occurrence):
                definition=client.result('textDocument/definition',at(needle,occurrence))
                self.assertEqual(uri_key(definition['uri']),uri_key(uri(library)))
                if target: self.assertEqual(definition['range'],declared(target))
                hover=client.result('textDocument/hover',at(needle,occurrence))
                self.assertIn(detail,hover['contents']['value'])
        # The alias in the import itself names the imported struct.
        imported=client.result('textDocument/hover',at('Holder'))
        self.assertIn('struct Holder',imported['contents']['value'])
        # Privacy: a private function is not visible through the module.
        changed=text.replace('geo::area(&item)','geo::hidden()')
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(main),'version':2},
                                                'contentChanges':[{'text':changed}]})
        problems=errors(client.diagnostics(main,2))
        self.assertTrue(problems)
        self.assertIn('hidden',problems[0]['message'])
        symbols=client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(main)}})
        self.assertEqual(symbols[0]['name'],'main')
        self.assertEqual([s['name'] for s in symbols[0]['children']],['main'])
        self.assertEqual(client.stop(),0)

    FEATURE_LIBRARY=('module shapes::geometry;\n\npub const limit: i32 = 7;\n\n'
                     'pub struct Holder {\n    pub width: i32;\n}\n')
    FEATURE_MAIN=('module main;\nimport shapes::geometry::Holder as Crate;\nimport shapes::geometry as geo;\n\n'
                  'const local_limit: i32 = 3;\n\nstruct Point {\n    x: i32;\n}\n\n'
                  'fn Point.sum(self: &Point): i32 {\n    return self.x;\n}\n\n'
                  'enum Kind {\n    small,\n    large { size: i32 },\n}\n\n'
                  'fn measure(item: &Crate, count: i32): i32 {\n'
                  '    return item.width + count + local_limit + geo::limit;\n}\n\n'
                  'fn pick(kind: Kind): i32 {\n    return match kind {\n        .small => 0,\n'
                  '        .large { size } => size,\n    };\n}\n\n'
                  'fn main(): i32 {\n    let pt = Point { x: 1 };\n    let k = Kind.large { size: 2 };\n'
                  '    let c = Crate { width: 1 };\n    return pt.sum() + measure(&c, 2) + pick(k);\n}\n')

    def test_hover_and_definition_cover_each_symbol_kind(self):
        library_text=self.FEATURE_LIBRARY
        library=self.write('shapes/geometry.cx',library_text)
        text=self.FEATURE_MAIN
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        def find(source,needle,occurrence):
            index=-1
            for _ in range(occurrence+1): index=source.index(needle,index+1)
            return index
        def span(source,needle,occurrence):
            index=find(source,needle,occurrence)
            return {'start':position(source,index,False),'end':position(source,index+len(needle),False)}
        # (use needle, occurrence, defining file, declaration needle, occurrence, hover text)
        cases=(
            ('count',1,main,'count',0,'let count: i32'),                 # parameter use
            ('item',1,main,'item',0,'let item: &shapes::geometry::Holder'),                   # parameter of aliased type
            ('sum',1,main,'sum',0,'fn Point.sum'),                       # method call
            ('large',2,main,'large',0,'large'),                          # variant construction
            ('large',1,main,'large',0,'large'),                          # variant in a match arm
            ('local_limit',1,main,'local_limit',0,'const local_limit: i32'),
            ('limit',2,library,'limit',0,'pub const limit: i32'),       # geo::limit
            ('Crate',1,library,'Holder',0,'struct Holder'),                    # aliased type in a signature
            ('Point',2,main,'Point',0,'struct Point'),                   # type in a parameter
            ('self',1,main,'self',0,'let self: &main::Point'),               # receiver in a member path
            ('pt',1,main,'pt',0,'let pt: main::Point'),                        # local in a method call
            ('Kind',1,main,'Kind',0,'enum Kind'),                        # local type in a signature
            ('Crate',0,library,'Holder',0,'struct Holder'),                    # alias on the import line
        )
        for needle,occurrence,target,declaration,declared,detail in cases:
            with self.subTest(needle=needle,occurrence=occurrence):
                request={'textDocument':{'uri':uri(main)},
                         'position':position(text,find(text,needle,occurrence)+1,False)}
                hover=client.result('textDocument/hover',request)
                self.assertIsNotNone(hover)
                self.assertIn(detail,hover['contents']['value'])
                self.assertEqual(hover['range'],span(text,needle,occurrence))
                definition=client.result('textDocument/definition',request)
                self.assertEqual(uri_key(definition['uri']),uri_key(uri(target)))
                source=library_text if target==library else text
                self.assertEqual(definition['range'],span(source,declaration,declared))
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_type_alias_hover_and_definition(self):
        # R3b.4: an alias is its own symbol kind. A use hovers with both spellings (as written,
        # then resolved) and goes to the `type` item, not through it to the target struct.
        library_text='module shapes::geometry;\n\npub struct Holder {\n    pub width: i32;\n}\n\npub type Crate = Holder;\n'
        library=self.write('shapes/geometry.cx',library_text)
        text=('module main;\nimport shapes::geometry::Crate;\nimport shapes::geometry as geo;\n\n'
              'struct Point {\n    x: i32;\n}\n\nenum Kind {\n    small,\n    large,\n}\n\n'
              'type Spot = Point;\ntype Bytes = u8[4];\ntype Wide = Bytes;\ntype Sort = Kind;\n\n'
              'fn read(s: &Spot, w: Wide, c: &Crate): i32 {\n    let q = Spot { x: 1 };\n'
              '    return s.x + w[0] as i32 + c.width + q.x;\n}\n\n'
              'fn main(): i32 {\n    let data: Wide = [1; 4];\n    let p = Point { x: 2 };\n'
              '    let k = Crate { width: 3 };\n    let g = geo::Crate { width: 4 };\n'
              '    let order = Sort.small;\n    return read(&p, data, &k) + g.width;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        def find(source,needle,occurrence):
            index=-1
            for _ in range(occurrence+1): index=source.index(needle,index+1)
            return index
        def span(source,needle,occurrence):
            index=find(source,needle,occurrence)
            return {'start':position(source,index,False),'end':position(source,index+len(needle),False)}
        # (use needle, occurrence, defining file, declaration needle, occurrence, hover lines)
        cases=(
            ('Spot',1,main,'Spot',0,('type Spot = Point','// resolves to main::Point')),    # parameter type
            ('Spot',2,main,'Spot',0,('type Spot = Point','// resolves to main::Point')),    # initializer
            ('Spot',0,main,'Spot',0,('type Spot = Point','// resolves to main::Point')),    # the declaration
            ('Wide',1,main,'Wide',0,('type Wide = Bytes','// resolves to u8[4]')),         # alias of an alias
            ('Wide',2,main,'Wide',0,('type Wide = Bytes','// resolves to u8[4]')),         # let annotation
            ('Bytes',1,main,'Bytes',0,('type Bytes = u8[4]',)),                             # same spelling: one line
            ('Crate',1,library,'Crate',0,('pub type Crate = Holder','// resolves to shapes::geometry::Holder')),
            ('Crate',2,library,'Crate',0,('pub type Crate = Holder',)),                        # initializer
            ('Crate',0,library,'Crate',0,('pub type Crate = Holder',)),                        # the import line
            ('Point',2,main,'Point',0,('struct Point',)),                                   # a struct stays a struct
            ('Crate',3,library,'Crate',0,('pub type Crate = Holder',)),                        # module-qualified geo::Crate
            ('Sort',1,main,'Sort',0,('type Sort = Kind','// resolves to main::Kind')),      # `Sort.` variant qualifier
        )
        for needle,occurrence,target,declaration,declared,lines in cases:
            with self.subTest(needle=needle,occurrence=occurrence):
                request={'textDocument':{'uri':uri(main)},
                         'position':position(text,find(text,needle,occurrence)+1,False)}
                hover=client.result('textDocument/hover',request)
                self.assertIsNotNone(hover)
                for line in lines: self.assertIn(line,hover['contents']['value'])
                if needle=='Bytes':
                    self.assertNotIn('resolves to',hover['contents']['value'])
                self.assertEqual(hover['range'],span(text,needle,occurrence))
                definition=client.result('textDocument/definition',request)
                self.assertEqual(uri_key(definition['uri']),uri_key(uri(target)))
                source=library_text if target==library else text
                self.assertEqual(definition['range'],span(source,declaration,declared))
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_parametric_receiver_hover_and_definition(self):
        text = ('module main;\nstruct Box2<V> { v: V; }\n'
                'fn Box2.put(self: &mut Self, val: V) { self.v = move val; }\n'
                'fn Box2<V: Copy>.get(self: &Self): V { return self.v; }\n'
                'fn main(): i32 { var b = Box2<i32> { v: 1 }; b.put(2); return b.get(); }\n')
        main = self.write('main.cx', text)
        client = self.client()
        client.open(main, text)
        self.assertEqual(errors(client.diagnostics(main)), [])
        for start in (text.index('self.v'), text.rindex('self.v')):
            request = {'textDocument': {'uri': uri(main)}, 'position': position(text, start, False)}
            hover = client.result('textDocument/hover', request)['contents']['value']
            self.assertIn('Box2<V>', hover)
            self.assertNotIn('@{', hover)
            request['position'] = position(text, start + 5, False)
            target = client.result('textDocument/definition', request)
            self.assertEqual(target['range']['start'], position(text, text.index('v: V'), False))
        self.assertEqual(client.stop(), 0)

    def test_hover_after_a_semantic_error(self):
        self.write('shapes/geometry.cx',self.FEATURE_LIBRARY)
        text=self.FEATURE_MAIN.replace('pick(k);','pick(k) + missing;')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        problems=errors(client.diagnostics(main))
        self.assertEqual(len(problems),1)
        self.assertIn('missing',problems[0]['message'])
        def hover(needle,occurrence=0):
            index=-1
            for _ in range(occurrence+1): index=text.index(needle,index+1)
            return client.result('textDocument/hover',{'textDocument':{'uri':uri(main)},
                                                       'position':position(text,index+1,False)})
        self.assertIn('let count: i32',hover('count',1)['contents']['value'],'checked before the error')
        self.assertIn('struct Point',hover('Point',0)['contents']['value'],'declarations stay indexed')
        # No symbol under the unresolved name; since D264 the error range explains its code.
        self.assertTrue(hover('missing')['contents']['value'].startswith('**E0100**'))
        for needle,occurrence in (('pt.sum',0),('measure',1),('pick',1),('k)',0)):
            client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
                'position':position(text,text.index(needle)+1,False)})
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_hover_shows_unsafe_and_never(self):
        # H2.1d rewrites a `never` result to void and D556 marks `unsafe fn`: hover shows the spelling.
        text=('module main;\n\nunsafe fn poke(p: u8*, v: u8) {\n    unsafe { *p = v; }\n}\n\n'
              'fn stop(): never {\n    while (true) {\n    }\n}\n\n'
              'fn main() {\n    var b: u8 = 0;\n    unsafe { poke(&raw mut b, 1); }\n    stop();\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        def hover(needle):
            at=text.rindex(needle)+1
            return client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                      'position':position(text,at,False)})['contents']['value']
        self.assertIn('unsafe fn poke(p: u8*, v: u8)',hover('poke('))
        self.assertIn('fn stop(): never',hover('stop('))
        self.assertNotIn('void',hover('stop('))
        self.assertEqual(client.stop(),0)

    def test_hover_shows_interface_references(self):
        # R4d d1: an `&I` parameter / local and a dynamic call hover with the interface's name
        # (old: E0901 "used as a type (dynamic dispatch)").
        text=('module main;\n\ninterface Shape {\n    fn area(self: &Self): i32;\n}\n\n'
              'struct Sq impl Shape {\n    s: i32;\n}\n\nfn Sq.area(self: &Sq): i32 {\n    return self.s;\n}\n\n'
              'fn measure(s: &Shape): i32 {\n    return s.area();\n}\n\n'
              'fn main(): i32 {\n    let q = Sq { s: 2 };\n    let r: &Shape = &q;\n    return measure(r);\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        def hover(needle):
            at=text.rindex(needle)+1
            return client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                      'position':position(text,at,False)})['contents']['value']
        # Spelled like a struct reference (`&main::Sq` for `Sq.area`'s receiver).
        self.assertIn('fn Sq.area(self: &main::Sq): i32',hover('area(self'))
        self.assertIn('fn measure(s: &main::Shape): i32',hover('measure('))
        self.assertIn('&main::Shape',hover('r)'))
        self.assertIn('fn area(self: &Self): i32',hover('area()'))  # the requirement
        self.assertEqual(client.stop(),0)

    def test_hover_shows_unsafe_interface(self):
        # R5.7b (D840): the conformance's interface path hovers `unsafe interface Raw`.
        text=('module main;\n\nunsafe interface Raw {\n    fn get(self: &Self): i32;\n}\n\n'
              'interface Safe {\n    fn put(self: &Self): i32;\n}\n\n'
              'struct A impl unsafe Raw, Safe {}\n\nfn A.get(self: &Self): i32 {\n    return 1;\n}\n\n'
              'fn A.put(self: &Self): i32 {\n    return 2;\n}\n\nfn main() {}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        def hover(needle):
            at=text.index(needle)+1
            got=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                    'position':position(text,at,False)})
            return (got or {}).get('contents',{}).get('value','')
        self.assertIn('unsafe interface Raw',hover('Raw, Safe'))
        self.assertIn('interface Safe',hover('Safe {}'))
        self.assertNotIn('unsafe',hover('Safe {}'))
        self.assertEqual(client.stop(),0)

    def test_hover_shows_function_pointers_and_closures(self):
        # R4d d2: a `fn(A): R` local bound to a closure literal / a named fn hovers with the
        # pointer type; a closure parameter hovers like any parameter.
        text=('module main;\n\nfn inc(x: i32): i32 {\n    return x + 1;\n}\n\n'
              'fn main(): i32 {\n    let twice = fn(v: i32): i32 => v * 2;\n'
              '    let next: fn(i32): i32 = inc;\n    return twice(next(1));\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        def hover(needle):
            at=text.rindex(needle)+1
            result=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                       'position':position(text,at,False)})
            return result['contents']['value'] if result else ''
        self.assertIn('fn(i32): i32',hover('twice('))
        self.assertIn('fn(i32): i32',hover('next('))
        self.assertIn('i32',hover('v * 2'))
        self.assertEqual(client.stop(),0)

    def test_sealed_method_completion_and_hover(self):
        # R5c.1 slice 3: `view.` / `array.` list the sealed std methods (plain + bounded members of
        # Slice / SliceMut); a sealed call hovers with its signature.
        text=('module main;\nimport std::slice;\nimport std::string::ascii;\n\n'
              'fn main(): i32 {\n    let xs: i32[3] = [1, 2, 3];\n    let v: Slice<i32> = &xs;\n'
              '    let f = v.is_empty();\n    let c: u8 = 65;\n    let g = c.is_ascii_digit();\n'
              '    let n = 1;\n    return n;\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        got=(self.hover_at(client,path,text,'v.is_empty',inside=4) or {}).get('contents',{}).get('value','')
        self.assertIn('Slice.is_empty',got)
        # A scalar receiver lists its sealed std methods (std::string::ascii on u8).
        expected={'v.':{'len','is_empty','first','last','contains','starts_with','find'},
                  'c.':{'is_ascii_digit','is_ascii_alphabetic','is_ascii_hexdigit'}}
        expected['xs.']=expected['v.']
        for receiver in ('v.','xs.','c.'):
            with self.subTest(receiver=receiver):
                edited=text.replace('    return n;','    let r = %s;\n    return n;'%receiver)
                client.version=getattr(client,'version',1)+1
                client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                        'contentChanges':[{'text':edited}]})
                at=edited.index('let r = %s'%receiver)+8+len(receiver)
                items=client.result('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                               'position':position(edited,at,False)})['items']
                labels={i['label'] for i in items}
                self.assertTrue(expected[receiver]<=labels,labels)
        self.assertEqual(client.stop(),0)

    def test_std_collection_and_string_hover_and_completion(self):
        # R5.4c / R5.5c: `ArrayList<T>` and `String` (generic + plain owners in std) hover as types,
        # methods and locals, and `list.` / `text.` complete their methods with signatures.
        text=('module main;\nimport std::collection::array_list::ArrayList;\nimport std::string::String;\n\n'
              'fn main(): i32 {\n    var xs = ArrayList<i32>.new();\n    xs.push(1);\n    var s = String.new();\n'
              '    s.push(\'a\');\n    let n = (xs.len() as i32) + (s.len() as i32);\n    return n;\n}\n')
        path=self.write('main.cx',text)
        client=self.client(options={'crux':{'testing':True}})
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        value=lambda needle,inside=2:(self.hover_at(client,path,text,needle,inside=inside) or {}).get('contents',{}).get('value','')
        got=value('ArrayList<i32>')
        self.assertIn('pub struct ArrayList<i32>',got)
        self.assertIn('Instance `ArrayList<i32>`: size 40',got)
        self.assertIn('contiguous growable list',got)
        got=value('xs.push',inside=4)
        self.assertIn('pub fn ArrayList.push(self: &mut std::collection::array_list::ArrayList<T>, value: T)',got)
        self.assertIn('stops the program when the allocator fails',got)
        self.assertIn('var xs: std::collection::array_list::ArrayList<i32>',value('xs ='))
        got=value('String.new')
        self.assertIn('pub struct String',got)
        self.assertIn('always well-formed UTF-8 text',got)
        self.assertIn('pub fn String.push(self: &mut std::string::String, c: char)',value('\n    s.push',inside=8))
        def complete(fragment):
            edited=text.replace('    return n;','    let r = %s;\n    return n;'%fragment)
            client.version=getattr(client,'version',1)+1
            client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                    'contentChanges':[{'text':edited}]})
            at=edited.index('let r = %s'%fragment)+8+len(fragment)
            items=client.result('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                           'position':position(edited,at,False)})['items']
            return {i['label']:i.get('detail') for i in items}
        listed=complete('xs.')
        self.assertTrue({'len','capacity','push','try_push','push_within_capacity','pop','insert','remove',
                         'swap_remove','truncate','clear','shrink_to_fit','reserve','try_reserve'}<=set(listed),listed)
        self.assertNotIn('bytes',listed)
        self.assertIn('pub fn ArrayList.pop(self: &mut std::collection::array_list::ArrayList<T>): T?',listed['pop'])
        listed=complete('s.')
        self.assertTrue({'len','push','try_push','push_str','try_push_str','push_utf8_lossy','view','clear',
                         'reserve'}<=set(listed),listed)
        self.assertNotIn('bytes',listed)
        self.assertIn('pub fn String.view(self: &std::string::String): StringView',listed['view'])
        self.assertEqual(client.stop(),0)

    def test_navigation_reaches_a_type_with_a_field_error(self):
        # A poisoned type (D201) gates checking only: hover and go-to-definition still reach it.
        text='module main;\n\nstruct Bad {\n    v: Missing;\n}\n\nfn use(b: &Bad) {\n}\n\nfn main() {\n}\n'
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        problems=errors(client.diagnostics(path))
        self.assertEqual(len(problems),1)
        self.assertIn('Missing',problems[0]['message'])
        use=text.index('&Bad')+2
        request={'textDocument':{'uri':uri(path)},'position':position(text,use,False)}
        hover=client.result('textDocument/hover',request)
        self.assertIsNotNone(hover)
        self.assertIn('struct Bad',hover['contents']['value'])
        definition=client.result('textDocument/definition',request)
        self.assertIsNotNone(definition)
        self.assertEqual(uri_key(definition['uri']),uri_key(uri(path)))
        declared=text.index('Bad')
        self.assertEqual(definition['range'],{'start':position(text,declared,False),
                                              'end':position(text,declared+3,False)})
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_navigation_never_resolves_an_alias_checking_left_unresolved(self):
        # A fatal E0002 (D222) in BIG stops checking before the aliases resolve. Navigation is a
        # read of checker state: it must not run alias resolution itself (no diagnostics, no
        # poison or chain-level side effects), so the type path through P stays blank.
        text=('module main;\n\nstruct Point {\n    x: i32;\n}\n\n'
              'const BIG: u8[9223372036854775808] = 0;\n\ntype P = Point;\n\n'
              'fn use(p: &P) {\n}\n\nfn main() {\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        problems=errors(client.diagnostics(path))
        self.assertEqual([p.get('code') for p in problems],['E0002'])
        request={'textDocument':{'uri':uri(path)},'position':position(text,text.index('&P')+1,False)}
        for method in ('textDocument/hover','textDocument/definition','textDocument/hover'):
            self.assertIsNone(client.result(method,request),method)
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
            'position':position(text,text.index('Point',text.index('type P'))+1,False)})
        self.assertIsNotNone(hover,'a declared struct still resolves')
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_syntax_error_keeps_semantic_analysis(self):
        # R3b.2 (D227): a syntax error in one function no longer switches off checking, hover
        # or definition in the others.
        text=('module main;\n\nstruct Point {\n    x: i32;\n}\n\n'
              'fn a(): i32 {\n    let broken = ;\n    return 1;\n}\n\n'
              'fn b(p: Point): i32 {\n    let total: i32 = a() + p.x;\n    let flag: bool = total;\n    return total;\n}\n\n'
              'fn main() {\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        problems=errors(client.diagnostics(path))
        self.assertEqual([p['code'] for p in problems],['E0003','E0102'],problems)
        self.assertEqual(problems[0]['range']['start']['line'],7)
        self.assertEqual(problems[1]['range']['start']['line'],13)
        def request(needle,occurrence=0):
            index=-1
            for _ in range(occurrence+1): index=text.index(needle,index+1)
            return {'textDocument':{'uri':uri(path)},'position':position(text,index+1,False)}
        hover=client.result('textDocument/hover',request('total',1))
        self.assertIsNotNone(hover)
        self.assertIn('let total: i32',hover['contents']['value'])
        self.assertIn('struct Point',client.result('textDocument/hover',request('Point',1))['contents']['value'])
        definition=client.result('textDocument/definition',request(' a() +'))
        self.assertIsNotNone(definition)
        self.assertEqual(definition['range']['start'],position(text,text.index('fn a')+3,False))
        # A broken signature or declaration leaves a silent placeholder: no E0100 cascade.
        broken=text.replace('fn a(): i32','fn a(: i32').replace('    x: i32;','    x: ;')
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':2},
                                                'contentChanges':[{'text':broken}]})
        problems=errors(client.diagnostics(path,2))
        self.assertEqual([p['code'] for p in problems],['E0003','E0003'],problems)
        # A text with no syntax tree keeps the last outline instead of an empty one.
        outline=client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(path)}})
        names=[s['name'] for s in outline[0]['children']]
        self.assertEqual(sorted(names),['Point','a','b','main'])
        fatal='module main;\n\nfn a() { '+'('*5000+' }\n'
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':3},
                                                'contentChanges':[{'text':fatal}]})
        self.assertTrue(errors(client.diagnostics(path,3)))
        self.assertEqual(client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(path)}}),outline)
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_repeated_type_hovers_keep_the_result_budget(self):
        # S15 holds 2^16 result positions (the 1 MiB layout cap stops the chain at S16). Editor
        # lookups must not spend the program's 4 Mi result budget, or the 65th hover goes blank.
        parts=['module main;\n\nstruct S0 {\n    a: Result<u8, u8>;\n    b: Result<u8, u8>;\n}\n']
        parts+=[f'\nstruct S{k} {{\n    a: S{k-1};\n    b: S{k-1};\n}}\n' for k in range(1,17)]
        parts.append('\nfn main(): i32 {\n    return 0;\n}\n')
        text=''.join(parts)
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        request={'textDocument':{'uri':uri(path)},'position':position(text,text.rindex('S15')+1,False)}
        for attempt in range(80):
            hover=client.result('textDocument/hover',request)
            self.assertIsNotNone(hover,f'hover {attempt} went blank')
            self.assertIn('struct S15',hover['contents']['value'])
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_document_symbols(self):
        text=('module app::shapes;\n\nconst limit: i32 = 4;\n\nstruct Point {\n    x: i32;\n    y: i32;\n}\n\n'
              'fn Point.sum(self: &Point): i32 {\n    return self.x + self.y;\n}\n\n'
              'enum Kind {\n    small,\n    large { size: i32 },\n}\n\nfn main(): i32 {\n    return limit;\n}\n')
        path=self.write('shapes.cx',text)
        client=self.client()
        client.open(path,text)
        client.diagnostics(path)
        symbols=client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(path)}})
        self.assertEqual(len(symbols),1)
        root=symbols[0]
        self.assertEqual((root['name'],root['kind']),('app::shapes',2))
        children={s['name']:s for s in root['children']}
        self.assertEqual(children['Point']['kind'],23)
        self.assertEqual([c['name'] for c in children['Point']['children']],['x','y','sum'])
        self.assertEqual(children['Point']['children'][2]['kind'],6)
        self.assertEqual(children['Kind']['kind'],10)
        self.assertEqual([c['name'] for c in children['Kind']['children']],['small','large'])
        self.assertEqual(children['main']['kind'],12)
        self.assertEqual(children['limit']['kind'],14)
        self.assertEqual(children['Point']['selectionRange']['start'],{'line':4,'character':7})
        self.assertEqual(client.stop(),0)

    def test_static_document_symbols(self):
        # R8.5 carry: `static` / `thread_local static` items are document symbols (Variable, with
        # their type); old: only functions, types and constants were listed.
        text=('module main;\n\nimport std::cell::Cell;\n\nthread_local static COUNT: Cell<u32> = Cell.new(0);\n\n'
              'static LIMIT: u32 = 3;\n\nfn main(): i32 {\n    COUNT.set(LIMIT);\n    return COUNT.get() as i32;\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        symbols=client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(path)}})
        names={s['name'] for s in symbols[0]['children']}
        self.assertTrue({'COUNT','LIMIT','main'}<=names,names)
        count=next(s for s in symbols[0]['children'] if s['name']=='COUNT')
        self.assertEqual(count['kind'],13)
        self.assertIn('Cell',count.get('detail',''))  # display_type drops generic arguments
        self.assertEqual(count['selectionRange']['start'],{'line':4,'character':20})
        self.assertEqual(client.stop(),0)

    def test_formatting(self):
        self.write('crux-fmt.toml','')
        text='module main;\nfn main(): i32 {\n  return 0;\n}\n\nfn other(): i32 {\n    return 1;\n}\n'
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        options={'tabSize':4,'insertSpaces':True}
        edits=client.result('textDocument/formatting',{'textDocument':{'uri':uri(path)},'options':options})
        self.assertEqual(len(edits),1)
        self.assertIn('    return 0;',edits[0]['newText'])
        ranged=client.result('textDocument/rangeFormatting',{'textDocument':{'uri':uri(path)},'options':options,
            'range':{'start':{'line':1,'character':0},'end':{'line':3,'character':1}}})
        self.assertEqual(ranged,[{'range':{'start':{'line':2,'character':0},'end':{'line':3,'character':0}},
                                  'newText':'    return 0;\n'}])
        outside=client.result('textDocument/rangeFormatting',{'textDocument':{'uri':uri(path)},'options':options,
            'range':{'start':{'line':5,'character':0},'end':{'line':7,'character':1}}})
        self.assertEqual(outside,[])
        self.assertEqual(path.read_text(),text,'formatting never writes the file')
        self.assertEqual(client.stop(),0)

    def test_formatting_keeps_crlf_documents(self):
        """R3b.3: a CRLF document gets CRLF edits (`auto`); `newline` in crux-fmt.toml overrides."""
        self.write('crux-fmt.toml','')
        text='module main;\nfn main(): i32 {\n  return 0;\n}\n\nfn other(): i32 {\n    return 1;\n}\n'.replace('\n','\r\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        options={'tabSize':4,'insertSpaces':True}
        edits=client.result('textDocument/formatting',{'textDocument':{'uri':uri(path)},'options':options})
        self.assertEqual(len(edits),1)
        new=edits[0]['newText']
        self.assertIn('    return 0;\r\n',new)
        self.assertEqual(new.count('\n'),new.count('\r\n'),'no bare LF in a CRLF document edit')
        self.assertEqual(new.count('\r'),new.count('\r\n'))
        ranged=client.result('textDocument/rangeFormatting',{'textDocument':{'uri':uri(path)},'options':options,
            'range':{'start':{'line':1,'character':0},'end':{'line':3,'character':1}}})
        self.assertEqual(ranged,[{'range':{'start':{'line':2,'character':0},'end':{'line':3,'character':0}},
                                  'newText':'    return 0;\r\n'}])
        self.assertEqual(path.read_bytes(),text.encode(),'formatting never writes the file')
        self.assertEqual(client.stop(),0)
        self.write('crux-fmt.toml','newline="lf"\n')
        client=self.client()
        client.open(path,text)
        edits=client.result('textDocument/formatting',{'textDocument':{'uri':uri(path)},'options':options})
        self.assertEqual(len(edits),1)
        self.assertNotIn('\r',edits[0]['newText'])
        self.assertEqual(client.stop(),0)
        self.write('crux-fmt.toml','newline="crlf"\n')
        lf_text=text.replace('\r\n','\n')
        lf_path=self.write('lf.cx',lf_text)
        client=self.client()
        client.open(lf_path,lf_text)
        edits=client.result('textDocument/formatting',{'textDocument':{'uri':uri(lf_path)},'options':options})
        self.assertEqual(len(edits),1)
        self.assertEqual(edits[0]['newText'].count('\n'),edits[0]['newText'].count('\r\n'))
        self.assertIn('\r\n',edits[0]['newText'])
        self.assertEqual(client.stop(),0)

    def test_inactive_blocks_variants_arms(self):
        # H5.5: inactive-target hints cover block statements (H5.4), gated variants and arms
        # (H5.4b), not only items; the active configuration has no hint.
        text=('module main;\n'
              'enum Picked {\n    @target::os("linux") vk { version: i32 },\n    none,\n}\n'
              'fn main(): i32 {\n'
              '    @target::os("linux") {\n        let _v = 3;\n    }\n'
              '    let p: Picked = .none;\n'
              '    return match p {\n'
              '        @target::os("linux") .vk { version } => version,\n'
              '        .none => 0,\n    };\n}\n')
        path=self.write('main.cx',text)
        client=self.client(options={'crux':{'target':'windows-x64'}})
        client.open(path,text)
        windows=client.diagnostics(path)
        self.assertEqual(errors(windows),[])
        lines=sorted(d['range']['start']['line'] for d in windows['diagnostics']
                     if d.get('code')=='inactive-target')
        self.assertEqual(lines,[2,6,11])
        client.notify('workspace/didChangeConfiguration',{'settings':{'crux':{'target':'linux-x64'}}})
        self.assertEqual(client.diagnostics(path)['diagnostics'],[])
        self.assertEqual(client.stop(),0)

    def test_build_test_active_in_lsp(self):
        # V-016: LSP defaults `test_build = true` so `@build::test` imports and helpers resolve,
        # while `@target::not(build::test)` is marked inactive.
        text=('module main;\n'
              '@build::test import std::io;\n'
              '@build::test fn helper(): i32 { return 7; }\n'
              '@target::not(build::test) fn only_prod(): i32 { return 1; }\n'
              'fn main(): i32 { return 0; }\n'
              '@build::test test "t" {\n'
              '    let _out = io::stdout();\n'
              '    assert(helper() == 7);\n'
              '}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        diags=client.diagnostics(path)
        self.assertEqual(errors(diags),[],diags)
        inactive=[d['range']['start']['line'] for d in diags['diagnostics']
                  if d.get('code')=='inactive-target']
        self.assertEqual(inactive,[3],diags)
        hover=client.result('textDocument/hover',
                            {'textDocument':{'uri':uri(path)},
                             'position':position(text,text.index('helper() == 7'),False)})
        self.assertIn('fn helper',hover['contents']['value'])
        self.assertEqual(client.stop(),0)

    def test_target_configuration_changes_diagnostics(self):
        text=('module main;\n@target::os("linux") fn only_linux(): i32 { return 1; }\n'
              'fn main(): i32 { return only_linux(); }\n')
        path=self.write('main.cx',text)
        client=self.client(options={'crux':{'target':'windows-x64'}})
        client.open(path,text)
        windows=client.diagnostics(path)
        self.assertTrue(errors(windows),'only_linux is inactive on windows')
        inactive=[d for d in windows['diagnostics'] if d.get('code')=='inactive-target']
        self.assertEqual(len(inactive),1)
        self.assertEqual(inactive[0]['tags'],[1])
        self.assertEqual(inactive[0]['range']['start']['line'],1)
        client.notify('workspace/didChangeConfiguration',{'settings':{'crux':{'target':'linux-x64'}}})
        linux=client.diagnostics(path)
        self.assertEqual(linux['diagnostics'],[])
        client.notify('workspace/didChangeConfiguration',{'settings':{'crux':{'target':'plan9'}}})
        message=client.wait(lambda m: m.get('method')=='window/showMessage')
        self.assertIn('plan9',message['params']['message'])
        client.alive()
        # Unrelated settings keep the selected target (no republish, no reset to the host).
        client.notify('workspace/didChangeConfiguration',{'settings':{'editor':{'tabSize':4}}})
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                  'position':position(text,text.index('only_linux();'),False)})
        self.assertIn('fn only_linux',hover['contents']['value'])
        self.assertEqual(client.published(),[])
        client.notify('workspace/didChangeConfiguration',{'settings':{'crux.target':'macos-arm64'}})
        self.assertTrue(errors(client.diagnostics(path)))
        self.assertEqual(client.stop(),0)

    def test_std_alias_cannot_enter_editor_package_plan(self):
        self.write('common/crux.toml', '[package]\nname = "common"\nversion = "0.1.0"\n'
                                       'entry = "src/lib.cx"\n')
        self.write('common/src/lib.cx', 'module lib; pub fn from_package(): i32 { return 1; }')
        self.write('app/crux.toml', '[package]\nname = "app"\nversion = "0.1.0"\n'
                                    '[dependencies]\nstd = { path = "../common" }\n')
        text = 'module app; import std; fn main(): i32 { return std::from_package(); }'
        path = self.write('app/src/main.cx', text)
        # A permissive tool would prepare a lock and make the shadowing alias
        # available to the editor. Exercise that path before opening the file.
        fetched = subprocess.run([str(TOOL), 'fetch', '--manifest-path', str(self.root/'app/crux.toml'),
                                  '--offline'], capture_output=True, timeout=60*SCALE)
        client = self.client(folders=[self.root])
        client.open(path, text)
        diagnostics = client.diagnostics(path)['diagnostics']
        self.assertTrue(any(d['code'] == 'project-context' and 'PKG0004' in d['message']
                            for d in diagnostics), diagnostics)
        self.assertTrue(any(d['severity'] == 1 for d in diagnostics), diagnostics)
        self.assertEqual(fetched.returncode, 1, fetched.stderr)
        self.assertEqual(client.stop(), 0)

    def test_project_path_dependency_definition(self):
        app=self.root/'app'; library=self.root/'shared'
        for path,kind in ((app,[]),(library,['--lib'])):
            subprocess.run([str(TOOL),'new',str(path),*kind],check=True,capture_output=True,timeout=60*SCALE)
        subprocess.run([str(TOOL),'add','shared','--path',str(library),'--manifest-path',str(app/'crux.toml'),
                        '--offline'],check=True,capture_output=True,timeout=60*SCALE)
        lib_text='module lib;\n\npub fn answer(): i32 {\n    return 42;\n}\n'
        (library/'src/lib.cx').write_text(lib_text)
        helper_text='module helper;\n\npub fn twice(value: i32): i32 {\n    return value * 2;\n}\n'
        helper=app/'src/helper.cx'
        helper.write_text(helper_text)
        text='module main;\nimport shared;\nimport helper;\n\nfn main(): i32 {\n    return helper::twice(shared::answer());\n}\n'
        main=app/'src/main.cx'
        main.write_text(text)
        before=self.snapshot()
        client=self.client()
        client.open(main,text)
        self.assertEqual(client.diagnostics(main)['diagnostics'],[])
        index=text.index('answer')
        definition=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
                                                            'position':position(text,index,False)})
        self.assertEqual(uri_key(definition['uri']),uri_key(uri(library/'src/lib.cx')))
        self.assertEqual(definition['range']['start'],{'line':2,'character':7})
        # A non-entry module of the package is analyzed in the same project context.
        client.open(helper,helper_text)
        self.assertEqual(client.diagnostics(helper)['diagnostics'],[])
        # main loads helper, so opening it re-analyzes main; consume that publish first.
        self.assertEqual(client.diagnostics(main)['diagnostics'],[])
        # Without a lock the project needs preparation: single-file analysis with a note.
        (app/'crux.lock').unlink()
        client.notify('textDocument/didSave',{'textDocument':{'uri':uri(main)}})
        degraded=client.diagnostics(main)
        notes=[d for d in degraded['diagnostics'] if d.get('code')=='project-context']
        self.assertEqual(len(notes),1,degraded)
        self.assertIn('standalone',notes[0]['message'])
        self.assertEqual(client.stop(),0)
        after=self.snapshot()
        del before['app/crux.lock'.replace('/',os.sep)]
        self.assertEqual(after,before,'analysis writes no lock, cache or build output')

    def test_package_identities_never_reach_the_user(self):
        # D237: project builds prefix module and type names with `p_<hash>` package identities.
        # Hover, completion, signature help, symbols and diagnostics spell a dependency by its
        # package name and the document's own package not at all (as in a single-file build).
        examples=Path(__file__).resolve().parent.parent/'examples'/'packages'
        for name in ('vortex-common','vortex-packer'):
            shutil.copytree(examples/name,self.root/name,ignore=shutil.ignore_patterns('.crux'))
        lib_text=('module lib;\n\n/// The answer.\npub fn value(): i32 {\n    return 42;\n}\n\n'
                  'pub struct Point {\n    pub x: i32;\n}\n\n'
                  'pub fn origin(): Point {\n    return Point { x: 0 };\n}\n\n'
                  'pub fn take(at: Point, n: i32): i32 {\n    return at.x + n;\n}\n')
        (self.root/'vortex-common/src/lib.cx').write_text(lib_text)
        text=('module main;\nimport vortex_common;\n\nstruct Mine {\n    m: i32;\n}\n\n'
              'fn main(): i32 {\n    let at = vortex_common::origin();\n    let mine = Mine { m: 1 };\n'
              '    if (vortex_common::value() == 42) {\n        return vortex_common::take(at, mine.m);\n'
              '    }\n    //BODY\n    return 1;\n}\n')
        main=self.root/'vortex-packer/src/main.cx'
        main.write_text(text)
        client=self.client(options={'crux':{'testing':True}})
        client.open(main,text)
        self.assertEqual(client.diagnostics(main)['diagnostics'],[])
        def hover(source,offset):
            return client.result('textDocument/hover',{'textDocument':{'uri':uri(main)},
                                                       'position':position(source,offset,False)})
        def clean(result):
            self.assertNotRegex(json.dumps(result),'p_[0-9a-f]{32}') # paths may hold `p_`
            return result
        value=clean(hover(text,text.index('value')))
        self.assertIn('module vortex-common::lib\npub fn value(): i32',value['contents']['value'])
        self.assertIn('let at: vortex-common::lib::Point',
                      clean(hover(text,text.index('at =')))['contents']['value'])
        self.assertIn('module main\nstruct Mine',clean(hover(text,text.index('Mine')))['contents']['value'])
        # Every identifier of the document hovers without an identity.
        for offset in range(len(text)):
            if text[offset].isalpha() and not text[offset-1].isalnum():
                with self.subTest(hover=offset):
                    clean(hover(text,offset))
        clean(client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(main)}}))
        version=1
        def edit(fragment):
            nonlocal version
            version+=1
            edited=text.replace('//BODY',fragment.replace('|',''))
            client.notify('textDocument/didChange',{'textDocument':{'uri':uri(main),'version':version},
                                                    'contentChanges':[{'text':edited}]})
            return edited,text.index('//BODY')+fragment.index('|')
        for fragment in ('vortex_common::|','let r = |;','let r = at.|;','let r: |= 1;'):
            with self.subTest(completion=fragment):
                edited,offset=edit(fragment)
                result=clean(client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                                      'position':position(edited,offset,False)}))
                self.assertTrue(result['items'])
        edited,offset=edit('let r = vortex_common::take(at, |')
        signature=clean(client.result('textDocument/signatureHelp',{'textDocument':{'uri':uri(main)},
                                                                    'position':position(edited,offset,False)}))
        self.assertEqual(signature['signatures'][0]['label'],'pub fn take(at: vortex-common::lib::Point, n: i32): i32')
        # Diagnostics naming a dependency type and a type of the document's own package.
        for fragment,message in (('let bad: i32 = vortex_common::origin();|','expected i32, found vortex-common::lib::Point'),
                                 ('let bad: Mine = 1;|','expected main::Mine, found i32')):
            with self.subTest(diagnostic=fragment):
                edit(fragment)
                published=clean(client.diagnostics(main,version))
                self.assertEqual([d['message'] for d in published['diagnostics']],[message])
        self.assertEqual(client.stop(),0)

    def test_completion_before_any_analysis_spells_packages_by_name(self):
        # D237: completion right after didOpen (analysis deferred to idle) runs on a probe
        # analysis alone; its details must still be spelled by the document's own plan.
        examples=Path(__file__).resolve().parent.parent/'examples'/'packages'
        for name in ('vortex-common','vortex-packer'):
            shutil.copytree(examples/name,self.root/name,ignore=shutil.ignore_patterns('.crux'))
        lib_text=('module lib;\n\npub struct Point {\n    pub x: i32;\n}\n\n'
                  'pub fn origin(): Point {\n    return Point { x: 0 };\n}\n')
        (self.root/'vortex-common/src/lib.cx').write_text(lib_text)
        main=self.root/'vortex-packer/src/main.cx'
        for fragment,detail in (('let r = vortex_common::|;','vortex-common::lib::Point'),
                                ('let r = at.|;','x'),('let r = |;','vortex-common::lib::Point')):
            with self.subTest(completion=fragment):
                text=('module main;\nimport vortex_common;\n\nfn main(): i32 {\n'
                      '    let at = vortex_common::origin();\n    '+fragment.replace('|','')+'\n    return 1;\n}\n')
                main.write_text(text)
                client=self.client(options={'crux':{'testing':True}})
                client.open(main,text) # no diagnostics wait: the document has no analysis yet
                offset=text.index(fragment.replace('|',''),text.index('let at'))+fragment.index('|')
                result=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                                'position':position(text,offset,False)})
                self.assertTrue(result['items'])
                self.assertNotRegex(json.dumps(result),'p_[0-9a-f]{32}')
                self.assertIn(detail,json.dumps(result))
                self.assertEqual(client.stop(),0)

    def test_type_completion_without_module_header_is_empty_not_an_error(self):
        # No `module` line and no imports: the type-slot probe has no insertion point.
        text='fn main(): i32 {\n    let x: \n    return 1;\n}\n'
        path=self.write('main.cx',text)
        client=self.client(options={'crux':{'testing':True}})
        client.open(path,text)
        result=client.result('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                        'position':position(text,text.index(': ')+2,False)})
        self.assertIn('items',result)
        self.assertEqual(client.stop(),0)

    def test_package_spelling_follows_each_documents_plan(self):
        # D237: which package is the entry depends on the open document, so spellings are bound to
        # each analysis's own plan. Analyzing a dependency's own module (where the dependency is
        # the entry package) must not respell the app's cached hover or diagnostics, and the
        # dependency's module must not pick up its own package name.
        examples=Path(__file__).resolve().parent.parent/'examples'/'packages'
        for name in ('vortex-common','vortex-packer'):
            shutil.copytree(examples/name,self.root/name,ignore=shutil.ignore_patterns('.crux'))
        lib_text=('module lib;\n\npub fn value(): i32 {\n    return 42;\n}\n\n'
                  'pub struct Point {\n    pub x: i32;\n}\n\n'
                  'pub fn origin(): Point {\n    return Point { x: 0 };\n}\n\n'
                  'pub fn take(at: Point, n: i32): i32 {\n    return at.x + n;\n}\n')
        (self.root/'vortex-common/src/lib.cx').write_text(lib_text)
        # Not imported by the app, so opening it leaves the app's analysis fresh.
        extra_text='module extra;\nimport lib;\n\npub fn probe(): lib::Point {\n    return lib::origin();\n}\n//TAIL\n'
        extra=self.root/'vortex-common/src/extra.cx'
        extra.write_text(extra_text)
        text=('module main;\nimport vortex_common;\n\nfn main(): i32 {\n'
              '    let at = vortex_common::origin();\n    return vortex_common::take(at, 1);\n}\n')
        main=self.root/'vortex-packer/src/main.cx'
        main.write_text(text)
        client=self.client(options={'crux':{'testing':True}})
        def hover(path,source,needle):
            return client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                       'position':position(source,source.index(needle),False)}
                                 )['contents']['value']
        def app_keeps_dependency_prefix(label):
            with self.subTest(app=label):
                self.assertIn('module vortex-common::lib\npub fn origin(): vortex-common::lib::Point',
                              hover(main,text,'origin'))
                self.assertIn('let at: vortex-common::lib::Point',hover(main,text,'at ='))
        client.open(main,text)
        self.assertEqual(client.diagnostics(main)['diagnostics'],[])
        app_keeps_dependency_prefix('before the dependency module opens')
        client.open(extra,extra_text)
        self.assertEqual(client.diagnostics(extra)['diagnostics'],[])
        # The dependency's module was analyzed last, with its own package as the entry.
        with self.subTest('dependency module'):
            self.assertIn('module extra\npub fn probe(): lib::Point',hover(extra,extra_text,'probe'))
            shown=hover(extra,extra_text,'Point')
            self.assertIn('module lib\n',shown)
            self.assertNotIn('vortex-common',shown)
        app_keeps_dependency_prefix('after the dependency module analysis')
        broken=extra_text.replace('//TAIL','pub fn broken(): i32 {\n    let bad: i32 = lib::origin();\n    return 0;\n}\n')
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(extra),'version':2},
                                                'contentChanges':[{'text':broken}]})
        published=client.diagnostics(extra,2)
        self.assertEqual([d['message'] for d in published['diagnostics']],['expected i32, found lib::Point'])
        app_keeps_dependency_prefix('after the dependency module edit')
        self.assertEqual(client.stop(),0)

    def test_reserved_std_root_overlay(self):
        path = self.root / 'main.cx'
        client = self.client()
        client.open(path, 'module app; fn main() {}')
        self.assertEqual(errors(client.diagnostics(path)), [])
        for version, body in ((2, '{}'), (3, '{ let x = 1; }')):
            self.change(client, path, version, 'module std::memory::core; fn main() ' + body)
            published = errors(client.diagnostics(path, version))
            self.assertEqual([d['code'] for d in published], ['E0116'], published)
        self.change(client, path, 4, 'module app; fn main() {}')
        self.assertEqual(errors(client.diagnostics(path, 4)), [])
        self.assertEqual(client.stop(), 0)

    def test_shipped_std_source_as_root(self):
        # An editor open on stdlib/ analyzes a shipped std file as the root unit with its std
        # privileges: StringView.from_utf8_unchecked (D556) once failed E0110 there, leaving the
        # whole call without hover or definition.
        stdlib=Path(__file__).resolve().parents[1]/'stdlib'
        path=stdlib/'std'/'string'/'utf8.cx'
        text=path.read_text(encoding='utf-8')
        client=self.client(folders=[stdlib])
        client.open(path,text)
        published=errors(client.diagnostics(path))
        def at(needle):
            return {'textDocument':{'uri':uri(path)},
                    'position':position(text,text.index(needle),False)}
        self.assertIsNotNone(client.result('textDocument/hover',at('Step {')))
        # The primitive itself is a builtin (no declaration, like `ok`): its argument and the
        # rest of the function resolve once the call checks.
        for needle in ('first_error(bytes) {','bytes));'):
            for method in ('textDocument/hover','textDocument/definition'):
                with self.subTest(needle=needle,method=method):
                    self.assertTrue(client.result(method,at(needle)),method)
        self.assertEqual(published,[])
        self.assertEqual(client.stop(),0)

    def test_lang_item_rejects_wrong_struct_in_std(self):
        # sv-std3 (sv-std2d debt row): inside shipped std, `@runtime::lang_item("StringView")` on
        # any struct but the leaf's `ref struct StringView` is E0801 (an overlay, disk untouched).
        stdlib=Path(__file__).resolve().parents[1]/'stdlib'
        path=stdlib/'std'/'string'/'view.cx'
        text=(path.read_text(encoding='utf-8').replace('\r\n','\n')+
              '\n@runtime::lang_item("StringView")\npub ref struct Other {\n    data: Slice<u8>;\n}\n')
        client=self.client(folders=[stdlib])
        client.open(path,text)
        published=errors(client.diagnostics(path))
        self.assertEqual([d['code'] for d in published],['E0801'],published)
        self.assertIn("lang item 'StringView' is the `ref struct StringView`",published[0]['message'])
        self.assertEqual(client.stop(),0)

    def test_lang_item_requires_marker_in_shipped_home(self):
        stdlib = Path(__file__).resolve().parents[1] / 'stdlib'
        path = stdlib / 'std' / 'atomic.cx'
        text = path.read_text(encoding='utf-8')
        client = self.client(folders=[stdlib])
        client.open(path, text.replace('@runtime::lang_item("Atomic")', ''))
        diagnostics = errors(client.diagnostics(path))
        self.assertTrue(any(d['code'] == 'E0801' and 'missing @runtime::lang_item' in d['message']
                            for d in diagnostics), diagnostics)
        self.assertEqual(client.stop(), 0)

    def test_literal_leaf_without_declaration_has_no_fallback(self):
        stdlib = Path(__file__).resolve().parents[1] / 'stdlib'
        path = stdlib / 'std' / 'string' / 'view.cx'
        client = self.client(folders=[stdlib])
        client.open(path, 'module std::string::view; pub fn f() { let text = "abc"; }')
        diagnostics = errors(client.diagnostics(path))
        self.assertTrue(any(d['code'] == 'E0801' and "missing shipped lang item 'StringView'" in d['message']
                            for d in diagnostics), diagnostics)
        self.assertEqual(client.stop(), 0)

    def test_lang_item_declarations_require_shipped_markers(self):
        stdlib = Path(__file__).resolve().parents[1] / 'stdlib'
        for module, names in [('meta', ('Record', 'Enum', 'Field', 'Variant', 'Type', 'Method')),
                              ('reflect', ('LayoutId', 'TypeId')), ('ops', ('Range', 'RangeInclusive')),
                              ('flags', ('Flags',)), ('test', ('Bencher',)),
                              ('math/linalg', ('Vec3A', 'Mat3'))]:
            with self.subTest(module=module):
                path = stdlib / 'std' / (module + '.cx')
                source = path.read_text(encoding='utf-8')
                edited = source
                for name in names:
                    edited = edited.replace(f'@runtime::lang_item("{name}")', '')
                client = self.client(folders=[stdlib])
                client.open(path, edited)
                diagnostics = errors(client.diagnostics(path, 1))
                self.assertFalse(any(d['code'] == 'E9000' for d in diagnostics), diagnostics)
                for name in names:
                    self.assertTrue(any(d['code'] == 'E0801' and
                                        d['message'] == f'missing @runtime::lang_item on {name}'
                                        for d in diagnostics), diagnostics)
                self.change(client, path, 2, source)
                self.assertEqual(errors(client.diagnostics(path, 2)), [])
                self.assertEqual(client.stop(), 0)

    def test_simd_shadowing_follows_editor_changes(self):
        main = self.write('main.cx', 'module main; fn main() {}')
        self.write('types.cx', 'module types; pub struct Simd<T, const N: usize> { pub lane: T; }')
        client = self.client()
        ordinary = ('module main; import types as simd; '
                    'fn use_it(v: simd::Simd<bool, 4>): bool { return v.lane; } fn main() {}')
        client.open(main, ordinary)
        self.assertEqual(errors(client.diagnostics(main, 1)), [])
        self.change(client, main, 2, ordinary.replace('import types as simd;', ''))
        diagnostics = errors(client.diagnostics(main, 2))
        self.assertIn('E0850', [d['code'] for d in diagnostics], diagnostics)
        self.change(client, main, 3, ordinary)
        self.assertEqual(errors(client.diagnostics(main, 3)), [])
        self.assertEqual(client.stop(), 0)

    def test_vendor_intrinsic_overlay_rebinds(self):
        import platform
        if platform.machine().lower() not in ('x86_64', 'amd64'):
            self.skipTest('x86-64 host only')
        stdlib = Path(__file__).resolve().parents[1] / 'stdlib'
        path = stdlib / 'std' / 'arch' / 'x86_64.cx'
        caller = stdlib / 'std' / 'test.cx'
        source = path.read_text(encoding='utf-8')
        client = self.client(folders=[stdlib])
        client.open(path, source)
        self.assertEqual(errors(client.diagnostics(path, 1)), [])
        code = 'module std::test; import std::arch::x86_64 as hw; fn call() { discard hw::_mm_set1_ps(2.0); }'
        client.open(caller, code)
        self.assertEqual(errors(client.diagnostics(caller, 1)), [])
        self.change(client, path, 2, source.replace('M128: f32x4;', 'M128: i32;'))
        self.assertEqual(errors(client.diagnostics(path, 2)), [])
        diagnostics = errors(client.diagnostics(caller))
        self.assertTrue(any(d['code'] == 'E0801' and 'M128' in d['message'] for d in diagnostics),
                        diagnostics)
        self.change(client, path, 3, 'module std::arch::x86_64; pub fn _mm_set1_ps(x: f32): f32 { return x; }')
        self.assertEqual(errors(client.diagnostics(path, 3)), [])
        self.assertEqual(errors(client.diagnostics(caller)), [])
        self.change(client, path, 4, source)
        self.assertEqual(errors(client.diagnostics(path, 4)), [])
        self.assertEqual(errors(client.diagnostics(caller)), [])
        self.assertEqual(client.stop(), 0)

    def test_bencher_requires_c_layout(self):
        stdlib = Path(__file__).resolve().parents[1] / 'stdlib'
        path = stdlib / 'std' / 'test.cx'
        source = path.read_text(encoding='utf-8')
        client = self.client(folders=[stdlib])
        client.open(path, source.replace('pub c struct Bencher', 'pub struct Bencher'))
        diagnostics = errors(client.diagnostics(path, 1))
        self.assertFalse(any(d['code'] == 'E9000' for d in diagnostics), diagnostics)
        self.assertTrue(any(d['code'] == 'E0801' and '`c struct Bencher`' in d['message']
                            for d in diagnostics), diagnostics)
        self.change(client, path, 2, source)
        self.assertEqual(errors(client.diagnostics(path, 2)), [])
        self.assertEqual(client.stop(), 0)

    def test_range_syntax_requires_registered_template(self):
        # A re-export in a partial std::ops edit can satisfy the parser's
        # synthetic import without supplying the required declaration.
        stdlib = Path(__file__).resolve().parents[1] / 'stdlib'
        client = self.client(folders=[stdlib])
        cell = stdlib / 'std' / 'cell.cx'
        client.open(cell, 'module std::cell; pub struct Cell<T: Copy> { pub start: T; pub end: T; }')
        self.assertEqual(errors(client.diagnostics(cell, 1)), [])
        ops = stdlib / 'std' / 'ops.cx'
        client.open(ops, 'module std::ops; pub import std::cell::Cell as Range; '
                         'pub import std::cell::Cell as RangeInclusive;')
        self.assertEqual(errors(client.diagnostics(ops, 1)), [])
        path = stdlib / 'std' / 'test.cx'
        for version, (name, dots) in enumerate([('Range', '..'), ('RangeInclusive', '..=')], 1):
            text = f'module std::test; fn local() {{ let value = 1{dots}2; }}'
            if version == 1:
                client.open(path, text)
            else:
                self.change(client, path, version, text)
            diagnostics = errors(client.diagnostics(path, version))
            self.assertFalse(any(d['code'] == 'E9000' for d in diagnostics), diagnostics)
            self.assertTrue(any(d['code'] == 'E0801' and f"missing shipped lang item '{name}'" in d['message']
                                for d in diagnostics), diagnostics)
        self.assertEqual(client.stop(), 0)

    def test_missing_reflect_descriptor_reports_lang_item(self):
        # A partial editor buffer can still include the compiler operation
        # before the user restores its result declaration.
        stdlib = Path(__file__).resolve().parents[1] / 'stdlib'
        path = stdlib / 'std' / 'reflect.cx'
        client = self.client(folders=[stdlib])
        for version, (fn, role) in enumerate([('type_id', 'TypeId'), ('layout_id', 'LayoutId')], 1):
            text = ('module std::reflect;\n'
                    f'@runtime::builtin pub fn {fn}<T>(): i32;\n'
                    f'fn local() {{ discard {fn}<u32>(); }}\n')
            if version == 1:
                client.open(path, text)
            else:
                self.change(client, path, version, text)
            diagnostics = errors(client.diagnostics(path, version))
            self.assertFalse(any(d['code'] == 'E9000' for d in diagnostics), diagnostics)
            self.assertTrue(any(d['code'] == 'E0801' and f"missing shipped lang item '{role}'" in d['message']
                                for d in diagnostics), diagnostics)
        self.assertEqual(client.stop(), 0)

    def test_interface_lang_item_checks_marker_and_arity(self):
        stdlib = Path(__file__).resolve().parents[1] / 'stdlib'
        path = stdlib / 'std' / 'ops.cx'
        client = self.client(folders=[stdlib])
        text = 'module std::ops;\npub interface Add<Rhs = Self> {}\n'
        client.open(path, text)
        diagnostics = errors(client.diagnostics(path, 1))
        self.assertTrue(any(d['code'] == 'E0801' and 'missing @runtime::lang_item' in d['message']
                            for d in diagnostics), diagnostics)
        marker = '@runtime::lang_item("Add")\n'
        marked = text.replace('pub interface', marker + 'pub interface')
        self.change(client, path, 2, marked.replace('<Rhs = Self>', ''))
        diagnostics = errors(client.diagnostics(path, 2))
        self.assertTrue(any(d['code'] == 'E0801' and "lang item 'Add'" in d['message']
                            for d in diagnostics), diagnostics)
        self.change(client, path, 3, path.read_text(encoding='utf-8'))
        self.assertEqual(errors(client.diagnostics(path, 3)), [])
        self.assertEqual(client.stop(), 0)

    def test_enum_lang_item_disallows_struct_role(self):
        stdlib = Path(__file__).resolve().parents[1] / 'stdlib'
        path = stdlib / 'std' / 'atomic.cx'
        text = path.read_text(encoding='utf-8')
        client = self.client(folders=[stdlib])
        client.open(path, text.replace('lang_item("MemoryOrder")', 'lang_item("Atomic")'))
        diagnostics = errors(client.diagnostics(path))
        self.assertTrue(any(d['code'] == 'E0801' and "lang item 'Atomic'" in d['message']
                            for d in diagnostics), diagnostics)
        self.assertEqual(client.stop(), 0)

    def test_runtime_builtin_rejects_wrong_shipped_module(self):
        stdlib = Path(__file__).resolve().parents[1] / 'stdlib'
        path = stdlib / 'std' / 'atomic.cx'
        text = path.read_text(encoding='utf-8')
        client = self.client(folders=[stdlib])
        client.open(path, text + '\n@runtime::builtin\npub fn size_of<T>(): usize;\n')
        diagnostics = errors(client.diagnostics(path))
        self.assertTrue(any(d['code'] == 'E0801' and "unknown runtime builtin 'size_of'" in d['message']
                            for d in diagnostics), diagnostics)
        self.assertEqual(client.stop(), 0)

    def test_local_atomic_fences_bind_only_marked_declarations(self):
        stdlib = Path(__file__).resolve().parents[1] / 'stdlib'
        path = stdlib / 'std' / 'atomic.cx'
        text = path.read_text(encoding='utf-8')
        client = self.client(folders=[stdlib])
        body = '\nfn local_fences() { fence(.acquire); compiler_fence(.release); }\n'
        client.open(path, text + body)
        self.assertEqual(errors(client.diagnostics(path, 1)), [])
        self.change(client, path, 2, text + body.replace('.acquire', '.relaxed'))
        self.assertEqual([d['code'] for d in errors(client.diagnostics(path, 2))], ['E0861'])
        # Even in the same module, real bodies follow ordinary call rules.
        for name in ('fence', 'compiler_fence'):
            signature = f'pub fn {name}(order: MemoryOrder)'
            text = text.replace('@runtime::builtin\n' + signature + ';', signature + ' {}')
        relaxed = body.replace('.acquire', '.relaxed').replace('.release', '.relaxed')
        self.change(client, path, 3, text + relaxed)
        self.assertEqual(errors(client.diagnostics(path, 3)), [])
        self.assertEqual(client.stop(), 0)

    def test_unmarked_reflect_names_require_ordinary_borrow_source(self):
        # Overlay the real module without any builtin markers. A name cannot
        # exempt an ordinary function from choosing between borrowed inputs.
        stdlib = Path(__file__).resolve().parents[1] / 'stdlib'
        path = stdlib / 'std' / 'reflect.cx'
        names = ('reflect_field_annotation', 'reflect_type_annotation',
                 'reflect_variant_annotation', 'fn_annotation')
        text = 'module std::reflect;\n' + ''.join(
            f'fn {name}(a: &i32, b: &i32): &i32 {{ return a; }}\n' for name in names)
        client = self.client(folders=[stdlib])
        client.open(path, text)
        diagnostics = errors(client.diagnostics(path))
        self.assertEqual([d['code'] for d in diagnostics], ['E0212'] * len(names), diagnostics)
        self.assertEqual(client.stop(), 0)

    def test_reflect_annotation_intrinsics_carry_static_loan(self):
        # `reflect_field_annotation<T, A>(index)` / `reflect_variant_annotation<E, A>(tag)` (std
        # only) return compiler-emitted static annotation data (`json::typed::Member { name }`).
        # Their result had no loan, so a `from` call on it (`zap_keep(...)`) gave a loan-less
        # borrowed value: F3 pruned the `some` edge of `if let` and the body went unchecked, so a
        # missing `move` there passed check and reached lowering as E9000. Now the result holds
        # a static-text loan like `type_name<T>()`: the body is checked (E0205). Old code: no
        # errors. An overlay, disk untouched.
        stdlib=Path(__file__).resolve().parents[1]/'stdlib'
        path=stdlib/'std'/'reflect.cx'
        body=('\nstruct ZapNode {\n    pub items: ArrayList<u8>;\n    pub flag: bool;\n}\n'
              'fn ZapNode.flagged(self: Self): Self {\n    var n = move self;\n'
              '    n.flag = true;\n    return move n;\n}\n'
              'fn zap_find(want: bool): ZapNode? {\n    if (want) {\n'
              '        return ZapNode { items: ArrayList<u8>.new(), flag: false };\n    }\n'
              '    return null;\n}\n'
              '@meta::annotation("field", "variant")\npub ref struct ZapAnn {\n'
              '    pub name: StringView;\n}\n'
              'reflect struct ZapRec {\n    @std::reflect::ZapAnn { name: "x" }\n    pub x: i32;\n}\n'
              'enum ZapEnum {\n    @std::reflect::ZapAnn { name: "r" } red,\n    green,\n}\n'
              'fn zap_keep(a: ZapAnn?): StringView? from a {\n'
              '    if let x = a {\n        return x.name;\n    }\n    return null;\n}\n'
              'fn zap_field(): ZapNode? {\n'
              '    if let w = zap_keep(reflect_field_annotation<ZapRec, ZapAnn>(0)) {\n'
              '        discard w;\n'
              '        if let n = zap_find(true) {\n            return n.flagged();\n        }\n'
              '    }\n    return null;\n}\n'
              'fn zap_variant(): ZapNode? {\n'
              '    if let w = zap_keep(reflect_variant_annotation<ZapEnum, ZapAnn>(0)) {\n'
              '        discard w;\n'
              '        if let n = zap_find(true) {\n            return n.flagged();\n        }\n'
              '    }\n    return null;\n}\n')
        original=(path.read_text(encoding='utf-8').replace('\r\n','\n')
                  .replace('import std::memory;\n','import std::memory;\nimport std::meta;\n',1))
        for use,want in (('n',['E0205','E0205']),('(move n)',[])):
            with self.subTest(use=use):
                client=self.client(folders=[stdlib])
                client.open(path,original+body.replace('return n.flagged()','return '+use+'.flagged()'))
                published=errors(client.diagnostics(path))
                self.assertEqual([d['code'] for d in published],want,published)
                self.assertEqual(client.stop(),0)

    def test_text_method_hint_reads_open_std_string(self):
        # sv-std3 (sv-std2d review): the D779 import hint asks the loader's SourceProvider, so an
        # open std/string.cx defining a new StringView method answers before the disk file.
        stdlib=Path(__file__).resolve().parents[1]/'stdlib'
        std_string=stdlib/'std'/'string.cx'
        overlay=(std_string.read_text(encoding='utf-8').replace('\r\n','\n')+
                 '\npub fn StringView.zap_sv3(self: Self): bool {\n    return true;\n}\n')
        text='module main;\n\nfn main(): i32 {\n    return "ab".zap_sv3() as i32;\n}\n'
        main=self.write('hint.cx',text)
        client=self.client()
        client.open(std_string,overlay)
        client.open(main,text)
        published=errors(client.diagnostics(main))
        self.assertEqual([d['code'] for d in published],['E0102'],published)
        self.assertIn("has no method 'zap_sv3' here; its std methods live in std::string",
                      published[0]['message'])
        self.assertEqual(client.stop(),0)

    def test_slice_method_hint_nested_bound(self):
        # sa-5 (sv-std3 review nit): an open std/slice.cx member with a nested owner bound
        # (`<T: Foo<U>>`) still gets the hint (the generics skip balances angle brackets).
        stdlib=Path(__file__).resolve().parents[1]/'stdlib'
        std_slice=stdlib/'std'/'slice.cx'
        overlay=(std_slice.read_text(encoding='utf-8').replace('\r\n','\n')+
                 '\npub fn Slice<T: ops::Eq<T>>.zap_sa5(self: Self): bool {\n    return true;\n}\n')
        client=self.client()
        client.open(std_slice,overlay)
        text=('module main;\n\nfn main(): i32 {\n    let xs: u32[1] = [1];\n'
              '    let s: Slice<u32> = &xs;\n    return s.zap_sa5() as i32;\n}\n')
        main=self.write('nested.cx',text)
        client.open(main,text)
        published=errors(client.diagnostics(main))
        self.assertEqual([d['code'] for d in published],['E0102'],published)
        self.assertIn("has no method 'zap_sa5' here; its std methods live in std::slice",
                      published[0]['message'])
        self.assertEqual(client.stop(),0)

    def test_slice_method_hint_arrow_in_bound(self):
        # s1-9b4 (sa-5 review nit): the '>' of a `->` inside an owner bound (`<F: Fn(T) -> U>`,
        # text mid-edit or Rust-style) closes no generics, so the member still gets the hint.
        stdlib=Path(__file__).resolve().parents[1]/'stdlib'
        std_slice=stdlib/'std'/'slice.cx'
        overlay=(std_slice.read_text(encoding='utf-8').replace('\r\n','\n')+
                 '\npub fn Slice<T, F: Fn(T) -> bool>.zap_arrow(self: Self): bool {\n'
                 '    return true;\n}\n')
        client=self.client()
        client.open(std_slice,overlay)
        text=('module main;\n\nfn main(): i32 {\n    let xs: u32[1] = [1];\n'
              '    let s: Slice<u32> = &xs;\n    return s.zap_arrow() as i32;\n}\n')
        main=self.write('arrow.cx',text)
        client.open(main,text)
        published=errors(client.diagnostics(main))
        self.assertEqual([d['code'] for d in published],['E0102'],published)
        self.assertIn("has no method 'zap_arrow' here; its std methods live in std::slice",
                      published[0]['message'])
        self.assertEqual(client.stop(),0)

    def test_non_ascii_path(self):
        path=self.root/'数é'/'main.cx'
        path.parent.mkdir()
        text='module main;\nfn main(): i32 { return 0; }\n'
        path.write_text(text)
        client=self.client()
        client.open(path,text)
        published=client.diagnostics(path)['diagnostics']
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                  'position':{'line':1,'character':4}})
        if published:
            # The frontend keeps narrow paths; a path outside the code page is reported, not fatal.
            self.assertEqual([d['code'] for d in published],['E9000'])
            self.assertIn('cannot analyze this document path',published[0]['message'])
        else:
            self.assertIn('fn main',hover['contents']['value'])
        symbols=client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(path)}})
        self.assertEqual([s['name'] for s in symbols[0]['children']],['main'])
        edits=client.result('textDocument/formatting',{'textDocument':{'uri':uri(path)},
                            'options':{'tabSize':4,'insertSpaces':True}})
        self.assertEqual(len(edits),1)
        self.assertIn('    return 0;\n',edits[0]['newText'])
        client.alive()
        self.assertEqual(client.stop(),0)

    # ----- completion (R3b.6): probe analysis, contexts, privacy, docs, snippets, caps -----
    COMPLETION_LIBRARY=('module shapes::geometry;\n\n/// Default upper bound.\npub const limit: i32 = 7;\n'
                        'const secret: i32 = 1;\n\n/// A box.\npub struct Holder {\n    /// Width in cells.\n'
                        '    pub width: i32;\n}\n\npub struct Gauge {\n    pub level: i32;\n    hidden_level: i32;\n}\n\n'
                        'pub fn Gauge.read(self: &Gauge): i32 {\n    return self.level;\n}\n\n'
                        'fn Gauge.tune(self: &Gauge): i32 {\n    return self.hidden_level;\n}\n\n'
                        'pub fn gauge(): Gauge {\n    return Gauge { level: 1, hidden_level: 2 };\n}\n\n'
                        'pub fn area(b: &Holder): i32 {\n    return b.width;\n}\n\n'
                        'fn hidden(): i32 {\n    return 1;\n}\n\npub type Size = i32;\n')
    COMPLETION_MAIN=('module main;\nimport shapes::geometry::Holder as Crate;\nimport shapes::geometry as geo;\n\n'
                     '/// Local limit doc.\nconst local_limit: i32 = 3;\n\n'
                     'struct Point {\n    x: i32;\n    y: i32;\n}\n\n'
                     '/// Sum doc.\nfn Point.sum(self: &Point): i32 {\n    return self.x + self.y;\n}\n\n'
                     'fn Point.origin(): Point {\n    return Point { x: 0, y: 0 };\n}\n\n'
                     'enum Kind {\n    small,\n    large { size: i32 },\n}\n\n'
                     '/// Adds two numbers.\n/// Second line.\nfn add(a: i32, b: i32): i32 {\n    return a + b;\n}\n\n'
                     'fn main(): i32 {\n    let pt = Point { x: 1, y: 2 };\n    let count = 2;\n'
                     '    let g = geo::gauge();\n    let c = Crate { width: 1 };\n    var total = 0;\n'
                     '    if (count > 1) {\n        let count = true;\n        //INNER\n    }\n'
                     '    //BODY\n    return total + g.level + c.width + pt.x;\n}\n')

    def completion_client(self,snippets=True,env=None,prewarm=None,folders=False):
        self.write('shapes/geometry.cx',self.COMPLETION_LIBRARY)
        path=self.write('main.cx',self.COMPLETION_MAIN)
        capabilities={'textDocument':{'completion':{'completionItem':{'snippetSupport':snippets}}}}
        client=self.raw_client(env)
        crux={'testing':True} if prewarm is None else {'testing':True,'prewarm':prewarm}
        params={'processId':None,'rootUri':None,'capabilities':capabilities,
                'initializationOptions':{'crux':crux}}
        if folders: params['workspaceFolders']=[{'uri':uri(self.root),'name':self.root.name}]
        result=client.result('initialize',params)
        client.notify('initialized',{})
        self.assertEqual(result['capabilities']['completionProvider']['triggerCharacters'],['.',':'])
        client.open(path,self.COMPLETION_MAIN)
        self.assertEqual(errors(client.diagnostics(path)),[])
        client.version=1
        return client,path

    def complete(self,client,path,fragment,anchor='//BODY'):
        """Completion at '|' in `fragment`, written over the anchor line of COMPLETION_MAIN."""
        text=self.COMPLETION_MAIN.replace(anchor,fragment.replace('|',''))
        offset=self.COMPLETION_MAIN.index(anchor)+fragment.index('|')
        client.version+=1
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                'contentChanges':[{'text':text}]})
        result=client.result('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                        'position':position(text,offset,False)})
        self.assertLessEqual(len(result['items']),1000)
        return result

    def test_completion_matrix(self):
        client,path=self.completion_client()
        def labels(fragment,anchor='//BODY'):
            return {i['label'] for i in self.complete(client,path,fragment,anchor)['items']}
        # (fragment, expected labels, labels that must be absent); ';'-terminated = complete text
        cases=(
            ('let r = |;',{'pt','count','g','c','total','local_limit','add','main','Point','Kind','geo',
                           'Crate','let','return','match'},{'secret','hidden','x','sum','self'}),
            ('let r = co|;',{'count','local_limit'},set()),                       # prefix: client filters
            ('let r = pt.|;',{'x','y','sum'},{'origin','count'}),                  # fields + methods
            ('let r = pt.s|;',{'x','y','sum'},{'origin'}),
            ('let r = Point.|;',{'origin'},{'sum','x','y'}),                      # static methods
            ('let r = geo::|;',{'limit','area','gauge','Holder','Gauge','Size'},{'secret','hidden','count'}),
            ('let r = g.|;',{'level','read'},{'hidden_level','tune'}),           # foreign privacy
            ('let r = Kind.|;',{'small','large'},{'count'}),                      # variants
            ('let r: Kind = .|;',{'small','large'},{'count'}),                    # contextual variant
            ('let r = Point { x: 1, | };',{'y'},{'x','count'}),                   # initializer fields
            ('let r = Crate { | };',{'width'},{'count'}),                         # through an import alias
            ('let r = c.|;',{'width'},{'count'}),                                 # value of an aliased type
            ('let r: |= 1;',{'Point','Kind','Crate','i32','bool','geo'},{'count','add','let'}),
            ('let r: geo::| = 1;',{'Holder','Gauge','Size'},{'limit','area','Point'}),
            ('let r = add(1, pt.|);',{'x','y'},{'count'}),
            # incomplete text: no ';', an unterminated call
            ('let r = pt.|',{'x','y','sum'},{'count'}),
            ('let r = count.|;',set(),{'x','y','sum','count','len','slice'}),   # non-structure value: no members
            ('let r = add(1, pt.|',{'x','y','sum'},{'count'}),
            ('let r = geo::|',{'limit','area'},{'secret','hidden'}),
            ('let r = |',{'pt','count','add'},{'secret'}),
        )
        for fragment,present,absent in cases:
            with self.subTest(fragment=fragment):
                got=labels('    '+fragment)
                self.assertTrue(present<=got,(present-got,sorted(got)))
                self.assertFalse(absent&got,absent&got)
        with self.subTest('inside a comment'):
            self.assertEqual(self.complete(client,path,'    // pt.|')['items'],[])
        with self.subTest('shadowing'):
            items=self.complete(client,path,'        let r = |;','//INNER')['items']
            counts=[i for i in items if i['label']=='count']
            self.assertEqual(len(counts),1)
            self.assertEqual(counts[0]['detail'],'let count: bool')
            self.assertEqual(counts[0]['kind'],6)
            items=self.complete(client,path,'    let add = 1;\n    let r = |;')['items']
            adds=[i for i in items if i['label']=='add']
            self.assertEqual([(i['kind'],i['detail']) for i in adds],[(6,'let add: i32')])
        self.assertEqual(client.stop(),0)

    def test_completion_of_statics_says_static(self):
        # HX1.5 (alias-perf nit): a static is never assignable (spec 12 rule 8), so its detail
        # says `static`, never `var` / `let`; imported (`import m::LIMIT;`) and local alike.
        self.write('counts/store.cx','module counts::store;\n\npub static LIMIT: u32 = 7;\n')
        main=('module main;\nimport counts::store::LIMIT;\n\nstatic OWN: u32 = 3;\n'
              'thread_local static SLOT: u32 = 1;\n\nfn main(): i32 {\n    //BODY\n    return 0;\n}\n')
        path=self.write('main.cx',main)
        client=self.raw_client()
        client.result('initialize',{'processId':None,'rootUri':None,'capabilities':{},
                                    'initializationOptions':{'crux':{'testing':True}}})
        client.notify('initialized',{})
        client.open(path,main)
        self.assertEqual(errors(client.diagnostics(path)),[])
        text=main.replace('//BODY','let r = |;'.replace('|',''))
        offset=main.index('//BODY')+len('let r = ')
        client.version=2
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                'contentChanges':[{'text':text}]})
        items=client.result('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                       'position':position(text,offset,False)})['items']
        details={i['label']:i.get('detail') for i in items}
        self.assertEqual(details.get('LIMIT'),'static LIMIT',details)
        self.assertEqual(details.get('OWN'),'static OWN',details)
        self.assertEqual(details.get('SLOT'),'thread_local static SLOT',details)
        self.assertEqual(client.stop(),0)

    def test_type_completion_in_every_type_slot(self):
        # Every place a type is written completes types (structs, enums, aliases, builtins,
        # modules to qualify), never values or keywords; complete and mid-edit text alike.
        client,path=self.completion_client()
        top='fn main(): i32 {'
        # c-debt-batch9 (R1d.1 row): i128 / u128 complete as builtins too.
        types={'Point','Kind','Crate','i32','bool','geo','i128','u128'}
        values={'count','add','local_limit','let','return','pt'}
        cases=(
            ('let x: |',None),('let x: |;',None),('let x: | = 1;',None),('var x: |',None),
            ('var x: | = 1;',None),('let x: |?',None),('let x: |[2]',None),('let x: |[2] = [1, 2];',None),
            ('let x: &|',None),('let x: &mut |',None),('let x: own |',None),('let x: (|)?',None),
            ('let x: Result<|',None),('let x: Result<i32, |',None),('let x: Result<|, i32> = 1;',None),
            ('let x: Slice<|',None),('let x: SliceMut<|>',None),
            ('let r = count as |',None),('let r = count as |;',None),('let r = add(count as |, 1);',None),
            ('const X: |\n'+top,top),('const X: | = 1;\n'+top,top),('pub const X: |\n'+top,top),
            ('fn f(a: |\n'+top,top),('fn f(a: |) {}\n'+top,top),('fn f(a: i32, b: |\n'+top,top),
            ('fn f(var a: |) {}\n'+top,top),('fn f(): |\n'+top,top),('fn f(): | {}\n'+top,top),
            ('fn f(): i32 fails |\n'+top,top),('fn Point.f(self: &|) {}\n'+top,top),
            ('struct S {\n    a: |\n}\n'+top,top),('struct S {\n    a: |;\n}\n'+top,top),
            ('struct S {\n    a: i32;\n    pub b: |\n'+top,top),('enum E {\n    a { v: | },\n}\n'+top,top),
            ('type T = |\n'+top,top),('type T = |;\n'+top,top),('type T = |[4];\n'+top,top),
        )
        for fragment,anchor in cases:
            with self.subTest(fragment=fragment):
                fragment=fragment if anchor else '    '+fragment
                got={i['label'] for i in self.complete(client,path,fragment,anchor or '//BODY')['items']}
                self.assertTrue(types<=got,(types-got,sorted(got)))
                self.assertFalse(values&got,values&got)
        # Value positions next to type-like text stay value completions (functions, keywords).
        for fragment in ('let r = Point { x: |','let r = Point { x: 1, y: |','let r = count < |;','let r = add(1, |',
                         'let r = count > 1 && count < |;','let r: i32 = |;','let r: Kind = (|);'):
            with self.subTest(value=fragment):
                got={i['label'] for i in self.complete(client,path,'    '+fragment)['items']}
                self.assertTrue({'add','local_limit','true'}<=got,sorted(got))
        with self.subTest('qualified'):
            got={i['label'] for i in self.complete(client,path,'    let x: geo::|')['items']}
            self.assertTrue({'Holder','Gauge','Size'}<=got,sorted(got))
            self.assertFalse({'limit','area'}&got)
        self.assertEqual(client.stop(),0)

    def test_completion_probe_rechecks_match_fresh_probes(self):
        # D256: probes after the first recheck the previous probe's root; each answer equals the
        # one a fresh server (a full probe analysis) gives for the same text. D270: those rechecks
        # check only main's body (add, Point.sum, ... skipped); a full probe checks every body.
        fragments=('    let r = |;','    let r = pt.|;','    let r = geo::|;','    let r = Kind.|;',
                   '    let x: |','    let r = Crate { | };','    let r = |;')
        chained,path=self.completion_client()
        before=chained.result('crux/stats',{})
        got=[sorted(i['label'] for i in self.complete(chained,path,f)['items']) for f in fragments]
        after=chained.result('crux/stats',{})
        self.assertGreaterEqual(after['probe_rechecks']-before['probe_rechecks'],len(fragments)-1)
        self.assertGreaterEqual(after['probe_body_rechecks']-before['probe_body_rechecks'],len(fragments)-1)
        self.assertEqual(chained.stop(),0)
        for fragment,labels in zip(fragments,got):
            with self.subTest(fragment=fragment):
                fresh,_=self.completion_client()
                self.assertEqual(sorted(i['label'] for i in self.complete(fresh,path,fragment)['items']),labels)
                stats=fresh.result('crux/stats',{})
                self.assertLess(stats['probe_rechecks'],stats['probe_analyses'],'the first probe is full')
                self.assertEqual(stats['probe_body_rechecks'],stats['probe_rechecks'])
                self.assertEqual(fresh.stop(),0)

    def test_root_recheck_keeps_other_units_closure_environments(self):
        # R4d d3 review fix: a root recheck drops only the root's closure environments; a
        # capturing closure in a dependency keeps its `$closureN$env` struct (its checked body
        # still names it), while the root's own closure is remade on each recheck.
        self.write('shapes/gauge.cx','module shapes::gauge;\n\npub fn bump(base: i32): i32 {\n'
                   '    var t = 0;\n    var add = fn(v: i32) { t = t + v + base; };\n    add(1);\n'
                   '    add(2);\n    return t;\n}\n')
        main=('module main;\nimport shapes::gauge as gauge;\n\nfn main(): i32 {\n'
              '    var n = 0;\n    var step = fn() { n += 1; };\n    step();\n'
              '    //BODY\n    return gauge::bump(n);\n}\n')
        path=self.write('main.cx',main)
        client=self.raw_client(None)
        client.result('initialize',{'processId':None,'rootUri':None,'capabilities':{},
                                    'initializationOptions':{'crux':{'testing':True}}})
        client.notify('initialized',{})
        client.open(path,main)
        self.assertEqual(errors(client.diagnostics(path)),[])
        client.version=1
        before=client.result('crux/stats',{})
        for fragment in ('    let r = n;','    let r = gauge::bump(n);','    let r = n + 1;'):
            text=main.replace('//BODY',fragment)
            client.version+=1
            client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                    'contentChanges':[{'text':text}]})
            self.assertEqual(errors(client.diagnostics(path,client.version)),[],fragment)
            client.result('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                     'position':position(text,text.index(fragment)+len(fragment)-1,False)})
        after=client.result('crux/stats',{})
        self.assertGreaterEqual(after['probe_rechecks']-before['probe_rechecks'],1)
        self.assertEqual(client.stop(),0)

    def test_completion_at_the_module_name_runs_no_probe(self):
        # D339 (C bench 5): the module declaration's name answers top-level keywords from the current
        # analysis, as the probe did; no probe analysis, and the next probe still finds a base it rechecks.
        client,path=self.completion_client()
        def at(offset):
            return client.result('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                            'position':position(self.COMPLETION_MAIN,offset,False)})
        before=client.result('crux/stats',{})
        got=sorted(i['label'] for i in at(len('module ma'))['items'])
        self.assertEqual(got,sorted(['fn','pub','const','type','struct','enum','import','unsafe']))
        stats=client.result('crux/stats',{})
        self.assertEqual(stats['probe_analyses'],before['probe_analyses'])
        self.complete(client,path,'    let r = |;')
        self.complete(client,path,'    let r = pt.|;')
        after=client.result('crux/stats',{})
        self.assertEqual(after['probe_fallbacks'].get('module name',0),0)
        self.assertGreaterEqual(after['probe_rechecks']-stats['probe_rechecks'],1)
        self.assertEqual(client.stop(),0)
        # A fresh server whose text is not analyzed yet still probes: same answer.
        fresh,_=self.completion_client()
        fresh.version+=1
        fresh.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':fresh.version},
                                               'contentChanges':[{'text':self.COMPLETION_MAIN}]})
        probed=fresh.result('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                       'position':position(self.COMPLETION_MAIN,len('module ma'),False)})
        self.assertEqual(sorted(i['label'] for i in probed['items']),got)
        self.assertEqual(fresh.stop(),0)

    def test_completion_module_line_that_is_not_the_declaration_probes(self):
        # D340 (C bench 6 carry): only the file's first token `module` is the declaration; a later
        # `module` line (a body, after the declaration, in a block comment) is not its name slot.
        client,path=self.completion_client()
        for fragment in ('    module ma|','/*x*/ module ma|'):
            before=client.result('crux/stats',{})
            self.complete(client,path,fragment)
            after=client.result('crux/stats',{})
            self.assertGreater(after['probe_analyses'],before['probe_analyses'],fragment)
        self.assertEqual(self.complete(client,path,'/*\nmodule ma|\n*/')['items'],[])
        # A comment before the declaration keeps the slot: no probe.
        text='// lead\n/* note */ '+self.COMPLETION_MAIN
        client.version+=1
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                'contentChanges':[{'text':text}]})
        self.assertEqual(errors(client.diagnostics(path,client.version)),[])
        before=client.result('crux/stats',{})
        got=client.result('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                     'position':position(text,text.index('module ma')+9,False)})
        self.assertEqual(sorted(i['label'] for i in got['items']),
                         sorted(['fn','pub','const','type','struct','enum','import','unsafe']))
        self.assertEqual(client.result('crux/stats',{})['probe_analyses'],before['probe_analyses'])
        self.assertEqual(client.stop(),0)

    def test_completion_prewarm_makes_the_first_probe_a_recheck(self):
        # D341 (C bench 6): with prewarm on, the idle server probes the active document once, so the
        # first completion rechecks that base; answers match a server without prewarm, and a
        # request sent while the prewarm may run answers at once (it never waits on it).
        fragments=('    let r = pt.|;','    let r = |;','    let r = geo::|;')
        def run(prewarm):
            client,path=self.completion_client(prewarm=prewarm)
            if prewarm:
                started=time.monotonic()
                hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                          'position':position(self.COMPLETION_MAIN,
                                                                              self.COMPLETION_MAIN.index('add('),False)})
                self.assertIsNotNone(hover)
                self.assertLess(time.monotonic()-started,2.0*SCALE)
                for _ in range(500):
                    stats=client.result('crux/stats',{})
                    if stats['prewarms_kept']:
                        break
                    time.sleep(0.01)
                self.assertEqual((stats['prewarms'],stats['prewarms_kept']),(1,1))
            before=client.result('crux/stats',{})
            got=[sorted((i['label'],i.get('kind'),i.get('detail'),i.get('insertText'))
                        for i in self.complete(client,path,f)['items']) for f in fragments]
            after=client.result('crux/stats',{})
            self.assertEqual(client.stop(),0)
            return got,before,after
        off,off_before,off_after=run(False)
        on,on_before,on_after=run(True)
        self.assertEqual(on,off)
        self.assertEqual(off_after['prewarms'],0)
        # Off: the first probe loads the program; on: every probe is a recheck.
        self.assertLess(off_after['probe_rechecks']-off_before['probe_rechecks'],len(fragments))
        self.assertEqual(on_after['probe_analyses']-on_before['probe_analyses'],len(fragments))
        self.assertEqual(on_after['probe_rechecks']-on_before['probe_rechecks'],len(fragments))

    def test_completion_cancels_a_running_prewarm_within_budget(self):
        # C bench 6 debt: a completion on another document while the active document's prewarm
        # still runs cancels it (declaration-boundary latency) and answers within budget.
        big='module main;\n'+''.join(f'fn g{i}(a: i32): i32 {{\n    return a + {i};\n}}\n'
                                     for i in range(5000))+'fn main() {}\n'
        small='module other;\nstruct P {\n    x: i32;\n}\nfn main() {\n    let p = P { x: 1 };\n    let r = p.x;\n}\n'
        other=self.write('warm/other.cx',small)
        main=self.write('warm/main.cx',big)
        client=self.client(options={'crux':{'testing':True,'prewarm':True}})
        client.open(other,small)
        self.assertEqual(errors(client.diagnostics(other)),[])
        self.prewarm_kept(client,0,'other.cx never prewarmed')
        client.open(main,big) # the active document now: its prewarm starts once its analysis is in
        self.assertEqual(errors(client.diagnostics(main)),[])
        for _ in range(int(1000*SCALE)):
            stats=client.result('crux/stats',{})
            if stats['prewarms']>1: break
            time.sleep(0.005)
        self.assertEqual((stats['prewarms'],stats['prewarms_kept']),(2,1),'prewarm finished first: grow the doc')
        started=time.monotonic() # no edit: the request alone must preempt the prewarm
        items=client.result('textDocument/completion',{'textDocument':{'uri':uri(other)},
                                                       'position':position(small,small.index('p.x')+2,False)})
        elapsed=time.monotonic()-started
        self.assertIn('x',[i['label'] for i in items['items']])
        self.assertLess(elapsed,2.0*SCALE)
        stats=client.result('crux/stats',{})
        self.assertEqual((stats['prewarms_cancelled'],stats['prewarms_kept']),(1,1),stats)
        self.assertEqual(client.stop(),0)

    def prewarm_kept(self,client,more_than,message):
        for _ in range(int(500*SCALE)):
            stats=client.result('crux/stats',{})
            if stats['prewarms_kept']>more_than:
                return stats
            time.sleep(0.01)
        self.fail(message)

    def test_completion_prewarm_moves_to_the_last_active_document_on_close(self):
        # D342 (C bench 7 carry): closing the active document hands the prewarm to the open
        # document active before it (old: the closed key stayed active, nothing more ran).
        client,path=self.completion_client(prewarm=True)
        kept=self.prewarm_kept(client,0,'main.cx never prewarmed')['prewarms_kept']
        lib=self.root/'shapes'/'geometry.cx'
        client.open(lib,self.COMPLETION_LIBRARY)
        client.diagnostics(lib)
        # Wait for the library to replace the main probe. Closing it can finish
        # the next prewarm before the client gets to send another stats request.
        kept=self.prewarm_kept(client,kept,'geometry.cx never prewarmed')['prewarms_kept']
        client.notify('textDocument/didClose',{'textDocument':{'uri':uri(lib)}})
        before=self.prewarm_kept(client,kept,'main.cx never prewarmed after the close')
        self.complete(client,path,'    let r = pt.|;')
        after=client.result('crux/stats',{})
        self.assertEqual(after['probe_rechecks']-before['probe_rechecks'],1)
        self.assertEqual(client.stop(),0)

    def test_completion_prewarm_backs_off_under_requests_for_another_document(self):
        # D342: a request for another document cancels the active document's prewarm and backs
        # the next one off, so a stream of requests does not restart a full probe per idle gap
        # (old: one prewarm per request); a request for the prewarming document awaits it.
        client,path=self.completion_client(prewarm=True)
        kept=self.prewarm_kept(client,0,'main.cx never prewarmed')['prewarms_kept']
        lib=self.root/'shapes'/'geometry.cx'
        client.open(lib,self.COMPLETION_LIBRARY)
        client.diagnostics(lib)
        kept=self.prewarm_kept(client,kept,'geometry.cx never prewarmed')['prewarms_kept']
        # main.cx active again, without a probe base (the library's prewarm dropped it)
        client.version+=1
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                'contentChanges':[{'text':self.COMPLETION_MAIN}]})
        client.diagnostics(path,client.version)
        before=client.result('crux/stats',{})
        at=position(self.COMPLETION_LIBRARY,self.COMPLETION_LIBRARY.index('b.width')+2,False)
        requests=12
        for _ in range(requests):
            client.result('textDocument/completion',{'textDocument':{'uri':uri(lib)},'position':at})
        mid=client.result('crux/stats',{})
        self.assertLessEqual(mid['prewarms']-before['prewarms'],4,mid)
        self.prewarm_kept(client,kept,'main.cx never prewarmed after the requests')
        self.assertEqual(client.stop(),0)

    def test_completion_prewarm_backoff_holds_the_workspace_build(self):
        # D345: while the active document's prewarm is backed off (D342), the background workspace
        # build waits too, and a request cancelling a background build backs the next one off the
        # same way. Old: a build started in each idle gap of a request stream, each cancelled by
        # the next request (7 of 12 here). The index is held 1.5 s per build so every start in
        # the stream is cancelled and counted. Hold main's probes too so a fast prewarm
        # cannot finish before the first request for geometry.cx can cancel it.
        client,path=self.completion_client(prewarm=True,folders=True,
                                           env={'CRUX_INTERNAL_ANALYSIS_STALL':'__crux_workspace__.cx:1500',
                                                'CRUX_INTERNAL_PROBE_STALL':'main.cx:1500'})
        kept=self.prewarm_kept(client,0,'main.cx never prewarmed')['prewarms_kept']
        lib=self.root/'shapes'/'geometry.cx'
        client.open(lib,self.COMPLETION_LIBRARY)
        client.diagnostics(lib)
        kept=self.prewarm_kept(client,kept,'geometry.cx never prewarmed')['prewarms_kept']
        ready=self.wait_stats(client,lambda s: s['workspace_fresh'])
        client.version+=1
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                'contentChanges':[{'text':self.COMPLETION_MAIN}]})
        client.diagnostics(path,client.version)
        before=self.wait_stats(client,lambda s: s['prewarms']>ready['prewarms'])
        at=position(self.COMPLETION_LIBRARY,self.COMPLETION_LIBRARY.index('b.width')+2,False)
        start=time.monotonic()
        for _ in range(12): # idle gaps; the stream outlasts workspace_debounce (200 ms)
            client.result('textDocument/completion',{'textDocument':{'uri':uri(lib)},'position':at})
            time.sleep(0.04)
        mid=client.result('crux/stats',{})
        # Load-proof bound: the backoff doubles from 250 ms per cancel, so k cancelled builds need
        # 250 ms * (2^(k-1) - 1) between the first and the last -> k <= 1 + log2(1 + stream/250 ms).
        # Nominal stream (~0.6 s) -> 2; a host-load-stretched stream allows the doublings it spans.
        # Old (no backoff): one cancel per idle gap (7 of 12).
        stream_ms=(time.monotonic()-start)*1000
        allowed=1+int(math.log2(1+stream_ms/250))
        self.assertLessEqual(mid['cancelled_workspace_builds']-before['cancelled_workspace_builds'],allowed,
                             {'stream_ms':round(stream_ms),'allowed':allowed,**mid})
        self.assertGreater(mid['prewarms_cancelled'],before['prewarms_cancelled'],mid)
        self.assertGreater(mid['workspace_holds'],before['workspace_holds'],mid)
        self.prewarm_kept(client,kept,'main.cx never prewarmed after the requests')
        self.wait_stats(client,lambda s: s['workspace_fresh'])
        self.assertEqual(client.stop(),0)

    def test_workspace_change_never_shortens_the_build_backoff(self):
        # Review carry C bench 8: a workspace change (here a save of an unopened file every few
        # requests) set workspace_ready_at = now + 200 ms debounce, overwriting the longer backoff
        # make_room set after cancelling a background build -> the build restarted early and
        # was cancelled again. Now the change only pushes the start later.
        client,path=self.completion_client(prewarm=True,folders=True,
                                           env={'CRUX_INTERNAL_ANALYSIS_STALL':'__crux_workspace__.cx:1500'})
        lib=self.root/'shapes'/'geometry.cx'
        client.open(lib,self.COMPLETION_LIBRARY)
        client.diagnostics(lib)
        self.wait_stats(client,lambda s: s['workspace_fresh'])
        client.version+=1
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                'contentChanges':[{'text':self.COMPLETION_MAIN}]})
        client.diagnostics(path,client.version)
        before=client.result('crux/stats',{})
        at=position(self.COMPLETION_LIBRARY,self.COMPLETION_LIBRARY.index('b.width')+2,False)
        extra=self.root/'extra_unopened.cx'
        for i in range(16):
            client.result('textDocument/completion',{'textDocument':{'uri':uri(lib)},'position':at})
            if i%2==1:
                extra.write_text(f'module extra_unopened;\n\npub const N: i32 = {i};\n',encoding='utf-8')
                client.notify('workspace/didChangeWatchedFiles',{'changes':[{'uri':uri(extra),'type':2 if i>1 else 1}]})
            time.sleep(0.25)
        mid=client.result('crux/stats',{})
        # Old 8 cancelled builds, new 4 (the backoff doubles past the 250 ms gaps).
        self.assertLessEqual(mid['cancelled_workspace_builds']-before['cancelled_workspace_builds'],5,mid)
        self.wait_stats(client,lambda s: s['workspace_fresh'])
        self.assertEqual(client.stop(),0)

    def test_completion_probe_body_scope_matches_unscoped_rechecks(self):
        # D270 differential: the same chained probes with the body scope on (other bodies of the
        # multi-body main.cx skipped) and off (every body rechecked) answer item for item alike.
        fragments=('    let r = |;','    let r = pt.|;','    let r = geo::|;','    let r = Kind.|;',
                   '    let x: |','    let r = Crate { | };','    let r = pt.s|um();','    let r = |;')
        def run(env):
            client,path=self.completion_client(env=env)
            got=[sorted((i['label'],i.get('kind'),i.get('detail'),i.get('insertText'))
                        for i in self.complete(client,path,f)['items']) for f in fragments]
            stats=client.result('crux/stats',{})
            self.assertEqual(client.stop(),0)
            return got,stats
        scoped,scoped_stats=run(None)
        unscoped,unscoped_stats=run({'CRUX_INTERNAL_PROBE_ALL_BODIES':'1'})
        self.assertGreaterEqual(scoped_stats['probe_body_rechecks'],len(fragments)-1)
        self.assertGreaterEqual(unscoped_stats['probe_rechecks'],len(fragments)-1)
        self.assertEqual(unscoped_stats['probe_body_rechecks'],0,'no body skipped')
        for fragment,a,b in zip(fragments,scoped,unscoped):
            with self.subTest(fragment=fragment):
                self.assertTrue(a)
                self.assertEqual(a,b)

    def test_completion_probe_trusts_disk_until_an_event(self):
        # D272: a probe recheck skips the base's disk revalidation while no disk event arrived;
        # an edit's analysis never does, so an external write without a watch event is seen by
        # the next real check, and the watch event ends the probes' trust.
        client,path=self.completion_client()
        lib=self.root/'shapes'/'geometry.cx'
        uses=self.COMPLETION_MAIN.replace('//BODY','    total = total + geo::fresh_limit;')
        def check(text):
            client.version+=1
            client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                    'contentChanges':[{'text':text}]})
            return errors(client.diagnostics(path,client.version))
        self.assertNotEqual(check(uses),[],'fresh_limit does not exist yet')
        self.complete(client,path,'    let r = geo::|;') # full probe: the next one's base
        before=client.result('crux/stats',{})
        self.complete(client,path,'    let r = |;')
        after=client.result('crux/stats',{})
        self.assertEqual(after['probe_disk_trusted']-before['probe_disk_trusted'],1)
        lib.write_bytes((self.COMPLETION_LIBRARY+'pub const fresh_limit: i32 = 9;\n').encode())
        self.assertEqual(check(uses),[],'the edit analysis read the external write')
        client.notify('workspace/didChangeWatchedFiles',{'changes':[{'uri':uri(lib),'type':2}]})
        before=client.result('crux/stats',{})
        got={i['label'] for i in self.complete(client,path,'    let r = geo::|;')['items']}
        after=client.result('crux/stats',{})
        self.assertIn('fresh_limit',got)
        self.assertEqual(after['probe_disk_trusted'],before['probe_disk_trusted'],'the event ends the trust')
        self.assertEqual(client.stop(),0)

    def test_diagnostic_code_description_and_hover_explain(self):
        # D264: a diagnostic whose code is in the manual index links to its chapter section when
        # the repo's docs/manual exists above the file; hovering the error range explains the code.
        self.write('docs/manual/13-diagnostics.md','# stub\n')
        text='module main;\n\nfn main(): i32 {\n    let flag: i32 = true;\n    return flag;\n}\n'
        path=self.write('main.cx',text)
        # D344: codeDescription only for a client that declares codeDescriptionSupport.
        plain=self.client()
        plain.open(path,text)
        found=[d for d in plain.diagnostics(path)['diagnostics'] if d.get('code')=='E0102']
        self.assertEqual(len(found),1)
        self.assertNotIn('codeDescription',found[0])
        self.assertEqual(plain.stop(),0)
        supports={'textDocument':{'publishDiagnostics':{'codeDescriptionSupport':True}}}
        client=self.client(extra={'capabilities':supports})
        client.open(path,text)
        found=[d for d in client.diagnostics(path)['diagnostics'] if d.get('code')=='E0102']
        self.assertEqual(len(found),1)
        self.assertEqual(found[0]['codeDescription']['href'],
                         uri(self.root/'docs'/'manual')+'/03-types.md#conversions')
        at=text.index('true')
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                  'position':position(text,at+1,False)})
        self.assertIn('**E0102**: type mismatch',hover['contents']['value'])
        self.assertIn('Manual: [chapter',hover['contents']['value'])
        self.assertEqual(hover['range'],found[0]['range'])
        elsewhere=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                      'position':position(text,text.index('main()'),False)})
        self.assertNotIn('E0102',json.dumps(elsewhere))
        self.assertEqual(client.stop(),0)

    def test_manual_link_follows_a_watched_manual_change(self):
        # D357: the manual lookup cache drops on a watched docs/manual event and republishes.
        text='module main;\n\nfn main(): i32 {\n    let flag: i32 = true;\n    return flag;\n}\n'
        path=self.write('mw/main.cx',text)
        supports={'textDocument':{'publishDiagnostics':{'codeDescriptionSupport':True}}}
        client=self.client(extra={'capabilities':supports})
        client.open(path,text)
        local=uri(self.root/'mw'/'docs'/'manual')+'/'
        href=lambda: [d['codeDescription']['href'] for d in client.diagnostics(path)['diagnostics']
                      if d.get('code')=='E0102' and 'codeDescription' in d]
        self.assertFalse(any(h.startswith(local) for h in href()))
        chapter=self.write('mw/docs/manual/13-diagnostics.md','# stub\n')
        client.notify('workspace/didChangeWatchedFiles',{'changes':[{'uri':uri(chapter),'type':1}]})
        self.assertEqual(href(),[local+'03-types.md#conversions'])
        self.assertEqual(client.stop(),0)

    def test_manual_link_follows_the_disk_without_watchers(self):
        # D363: no watched files -> no cache: a manual created later links on the next publish.
        text='module main;\n\nfn main(): i32 {\n    let flag: i32 = true;\n    return flag;\n}\n'
        path=self.write('mn/main.cx',text)
        supports={'textDocument':{'publishDiagnostics':{'codeDescriptionSupport':True}}}
        client=self.client(extra={'capabilities':supports})
        client.open(path,text)
        local=uri(self.root/'mn'/'docs'/'manual')+'/'
        href=lambda version: [d['codeDescription']['href'] for d in client.diagnostics(path,version)['diagnostics']
                              if d.get('code')=='E0102' and 'codeDescription' in d]
        self.assertFalse(any(h.startswith(local) for h in href(1)))
        self.write('mn/docs/manual/13-diagnostics.md','# stub\n')
        time.sleep(2.2) # D366: the lookup lives 2 s
        self.change(client,path,2,text+'\n')
        self.assertEqual(href(2),[local+'03-types.md#conversions'])
        self.assertEqual(client.stop(),0)

    def test_manual_lookup_is_reused_across_hover_moves_without_watchers(self):
        # D366: no watchers -> the manual lookup (up to 32 stats) lives 2 s, so a run of hover
        # moves over an explained error walks the directories at most once more.
        text='module main;\n\nfn main(): i32 {\n    let flag: i32 = true;\n    return flag;\n}\n'
        path=self.write('mh/main.cx',text)
        supports={'textDocument':{'publishDiagnostics':{'codeDescriptionSupport':True}}}
        client=self.client(extra={'capabilities':supports},options={'crux':{'testing':True}})
        client.open(path,text)
        client.diagnostics(path)
        before=client.result('crux/stats',{})['manual_lookups']
        at=text.index('true')
        for step in range(20):
            hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                      'position':position(text,at+step%4,False)})
            self.assertIn('**E0102**',hover['contents']['value'])
        self.assertLessEqual(client.result('crux/stats',{})['manual_lookups']-before,1)
        self.assertEqual(client.stop(),0)

    def test_file_outside_package_source_roots_warns_it_is_not_indexed(self):
        # D365: a file under a manifest directory but outside its packages' source roots is
        # left out of the workspace index too: a workspace-index warning beside the context note.
        self.write('pk/crux.toml','[package]\nname = "pk"\nversion = "0.1.0"\n')
        self.write('pk/src/main.cx','module main;\nfn main() {}\n')
        text='module tools;\nfn main() {}\n'
        path=self.write('pk/tools.cx',text)
        client=self.client(folders=[self.root])
        client.open(path,text)
        found=client.diagnostics(path)['diagnostics']
        self.assertEqual([(d['code'],d['severity']) for d in found],
                         [('project-context',2),('workspace-index',2)],found)
        self.assertIn('outside its package source roots',found[1]['message'])
        self.assertEqual(client.stop(),0)

    def test_broken_manifest_does_not_claim_the_file_is_outside_source_roots(self):
        # A half-typed crux.toml makes resolution throw: only the project-context note, no
        # 'outside source roots' index warning (the graph never said so).
        self.write('pb/crux.toml','[package\nname = "pb"\n')
        text='module main;\nfn main() {}\n'
        path=self.write('pb/src/main.cx',text)
        client=self.client(folders=[self.root])
        client.open(path,text)
        found=client.diagnostics(path)['diagnostics']
        self.assertEqual([d['code'] for d in found],['project-context'],found)
        self.assertEqual(client.stop(),0)

    def test_only_the_docs_manual_chapter_is_the_manual(self):
        # D360: a `13-diagnostics.md` outside docs/manual is any other non-source file (full
        # restale, project graph resolved again); the real chapter keeps the resolved graph.
        self.write('crux.toml','[package]\nname = "demo"\nversion = "0.1.0"\n')
        text='module main;\nfn main() {}\n'
        main=self.write('src/main.cx',text)
        client=self.client(options={'crux':{'testing':True}})
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main,1)),[])
        resolutions=lambda: client.result('crux/stats',{})['project_resolutions']
        self.assertEqual(resolutions(),1)
        for name,expected in (('notes/13-diagnostics.md',2),('docs/manual/13-diagnostics.md',2),
                              ('manual/13-diagnostics.md',3),
                              # D364: the folder names compare ignoring case. The URI is
                              # spelled by hand: uri() resolves to the on-disk case on Windows.
                              ('Docs/Manual/13-diagnostics.md',3)):
            with self.subTest(name=name):
                chapter=self.write(name,'# stub\n')
                spelled=uri(chapter)
                if name.startswith('Docs/'):
                    spelled=spelled.replace('/docs/manual/','/Docs/Manual/')
                    self.assertIn('/Docs/Manual/',spelled)
                client.notify('workspace/didChangeWatchedFiles',{'changes':[{'uri':spelled,'type':1}]})
                self.assertEqual(errors(client.diagnostics(main,1)),[])
                self.assertEqual(resolutions(),expected)
        self.assertEqual(client.stop(),0)

    def test_completion_probe_double_miss_keeps_the_first_result(self):
        # D256 miss path (features_completion.cpp): both probe texts of `foo(` miss; the first
        # miss is let go for the second probe and taken back when that probe did not consume it,
        # so the answer is scope completion (module scope: the unclosed call hides the body's
        # locals) and the next probe still rechecks a base.
        client,path=self.completion_client()
        self.complete(client,path,'    let r = geo::|;') # full probe: the next one's base
        before=client.result('crux/stats',{})
        got={i['label'] for i in self.complete(client,path,'    foo(|')['items']}
        after=client.result('crux/stats',{})
        self.assertEqual(after['probe_analyses']-before['probe_analyses'],2,after)
        self.assertEqual(after['probe_hits'],before['probe_hits'],after)
        self.assertTrue({'add','Point','local_limit','geo'}<=got,got)
        before=after
        got={i['label'] for i in self.complete(client,path,'    let r = |;')['items']}
        after=client.result('crux/stats',{})
        self.assertIn('count',got)
        self.assertEqual(after['probe_hits']-before['probe_hits'],1,after)
        self.assertEqual(after['probe_rechecks']-before['probe_rechecks'],1,after)
        self.assertEqual(client.stop(),0)

    def test_completion_probe_before_a_disk_event_is_never_a_trusted_base(self):
        # D272 (documents.cpp probe()): a probe held while a watched-file event arrives may have
        # read the old file, so it never becomes the next probe's base: the next completion
        # reads the changed library instead of trusting a pre-event disk view.
        client,path=self.completion_client(env={'CRUX_INTERNAL_PROBE_STALL':'main.cx:800:1'})
        lib=self.root/'shapes'/'geometry.cx'
        self.complete(client,path,'    let r = geo::|;') # full probe: the next one's base
        text=self.COMPLETION_MAIN.replace('//BODY','    let r = geo::;')
        offset=self.COMPLETION_MAIN.index('//BODY')+len('    let r = geo::')
        client.version+=1
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                'contentChanges':[{'text':text}]})
        id,message=client.request_message('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                                     'position':position(text,offset,False)})
        client.send(message)
        time.sleep(0.3) # inside the 800 ms recheck hold
        lib.write_bytes((self.COMPLETION_LIBRARY+'pub const fresh_limit: i32 = 9;\n').encode())
        client.notify('workspace/didChangeWatchedFiles',{'changes':[{'uri':uri(lib),'type':2}]})
        held=client.response(id)
        self.assertNotIn('error',held)
        before=client.result('crux/stats',{})
        self.assertEqual(before['analysis_holds'],1,'the probe recheck was held')
        got={i['label'] for i in self.complete(client,path,'    let r = geo::|;')['items']}
        after=client.result('crux/stats',{})
        self.assertIn('fresh_limit',got)
        self.assertEqual(after['probe_disk_trusted'],before['probe_disk_trusted'],'no pre-event trust')
        self.assertEqual(client.stop(),0)

    def test_cancelled_probe_recheck_leaves_a_complete_base(self):
        # A probe recheck moves its base's references; one cancelled inside the recheck must put
        # them back (the root's too), so the next probe and the edit analysis's references /
        # rename still see everything. The hold is in the probe recheck only (PROBE_STALL).
        client,path=self.completion_client(env={'CRUX_INTERNAL_PROBE_STALL':'main.cx:1500:1'})
        self.complete(client,path,'    let r = geo::|;') # full probe: the next one's base
        before=client.result('crux/stats',{})
        text=self.COMPLETION_MAIN.replace('//BODY','    let r = ;')
        offset=self.COMPLETION_MAIN.index('//BODY')+len('    let r = ')
        client.version+=1
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                'contentChanges':[{'text':text}]})
        id,message=client.request_message('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                                     'position':position(text,offset,False)})
        client.send(message)
        time.sleep(0.4) # inside the 1500 ms hold, after the new root was installed
        client.send({'jsonrpc':'2.0','method':'$/cancelRequest','params':{'id':id}})
        self.assertEqual(client.response(id)['error']['code'],-32800)
        after=client.result('crux/stats',{})
        self.assertEqual(after['analysis_holds']-before['analysis_holds'],1,'the probe recheck was held')
        got={i['label'] for i in self.complete(client,path,'    let r = |;')['items']}
        self.assertIn('count',got)
        client.version+=1
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                'contentChanges':[{'text':self.COMPLETION_MAIN}]})
        client.diagnostics(path,client.version)
        text=self.COMPLETION_MAIN
        sites=self.sites(self.references(client,path,text,'count = 2'))
        self.assertEqual(sites,{self.at(path,text,'count = 2'),self.at(path,text,'count > 1')})
        self.assertEqual(client.stop(),0)

    def test_completion_details_docs_snippets_and_counters(self):
        client,path=self.completion_client()
        stats=client.result('crux/stats',{})
        items={i['label']:i for i in self.complete(client,path,'    let r = |;')['items']}
        self.assertEqual(items['add']['kind'],3)
        self.assertEqual(items['add']['detail'],'fn add(a: i32, b: i32): i32')
        self.assertEqual(items['add']['documentation'],{'kind':'markdown','value':'Adds two numbers.\nSecond line.'})
        self.assertEqual(items['add']['insertText'],'add(${1:a}, ${2:b})$0')
        self.assertEqual(items['add']['insertTextFormat'],2)
        self.assertEqual(items['local_limit']['documentation']['value'],'Local limit doc.')
        self.assertEqual((items['pt']['kind'],items['pt']['detail']),(6,'let pt: main::Point'))
        self.assertEqual((items['Point']['kind'],items['Kind']['kind'],items['geo']['kind']),(22,13,9))
        self.assertEqual(items['let']['kind'],14)
        self.assertNotIn('documentation',items['main'])
        self.assertLess(items['pt']['sortText'],items['add']['sortText'])
        self.assertLess(items['add']['sortText'],items['let']['sortText'])
        client.diagnostics(path,client.version) # the edit's own analysis, after the completion
        after=client.result('crux/stats',{})
        self.assertEqual(after['probe_analyses']-stats['probe_analyses'],1,'complete text: one probe analysis')
        self.assertEqual(after['probe_hits']-stats['probe_hits'],1)
        self.assertEqual(after['finished_analyses']-stats['finished_analyses'],1,'only the edit''s analysis; completion probes separately')
        members={i['label']:i for i in self.complete(client,path,'    let r = pt.|;')['items']}
        self.assertEqual(members['sum']['insertText'],'sum()$0','the receiver is not a snippet argument')
        self.assertEqual(members['sum']['kind'],2)
        self.assertEqual(members['sum']['documentation']['value'],'Sum doc.')
        self.assertEqual(members['x']['kind'],5)
        # An existing '(' after the cursor: no second argument list.
        members={i['label']:i for i in self.complete(client,path,'    let r = pt.s|um();')['items']}
        self.assertNotIn('insertText',members['sum'])
        foreign={i['label']:i for i in self.complete(client,path,'    let r = geo::|;')['items']}
        self.assertEqual(foreign['limit']['documentation']['value'],'Default upper bound.')
        self.assertEqual(foreign['limit']['detail'],'pub const limit: i32')
        fields={i['label']:i for i in self.complete(client,path,'    let r = Crate { | };')['items']}
        self.assertEqual(fields['width']['documentation']['value'],'Width in cells.')
        variants={i['label']:i for i in self.complete(client,path,'    let r = Kind.|;')['items']}
        self.assertEqual(variants['large']['kind'],20)
        before=client.result('crux/stats',{})
        self.complete(client,path,'    let r = pt.|')
        after=client.result('crux/stats',{})
        self.assertEqual(after['probe_analyses']-before['probe_analyses'],2,'incomplete text: in place, then closed')
        self.assertEqual(after['probe_hits']-before['probe_hits'],1)
        self.assertEqual(after['requests']['textDocument/completion'],7)
        self.assertEqual(client.stop(),0)
        plain,path=self.completion_client(snippets=False)
        items={i['label']:i for i in self.complete(plain,path,'    let r = |;')['items']}
        self.assertNotIn('insertText',items['add'])
        self.assertEqual(plain.stop(),0)

    def test_completion_is_capped(self):
        text='module main;\n\n'+''.join(f'const c{i}: i32 = {i};\n' for i in range(1500))
        text+='\nfn main(): i32 {\n    let r = c14;\n    return 0;\n}\n'
        path=self.write('main.cx',text)
        client=self.client(options={'crux':{'testing':True}})
        client.open(path,text)
        client.diagnostics(path)
        at={'textDocument':{'uri':uri(path)},'position':position(text,text.index('c14;')+3,False)}
        result=client.result('textDocument/completion',at)
        self.assertTrue(result['isIncomplete'])
        self.assertEqual(len(result['items']),1000)
        labels=[i['label'] for i in result['items']]
        matching=[f'c{i}' for i in range(1500) if f'c{i}'.startswith('c14')]
        self.assertEqual(labels[:len(matching)],matching,'prefix matches are kept first')
        self.assertEqual(client.result('crux/stats',{})['truncated_responses'],1)
        small=text.replace(''.join(f'const c{i}: i32 = {i};\n' for i in range(10,1500)),'')
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':2},
                                                'contentChanges':[{'text':small}]})
        at['position']=position(small,small.index('c14;')+3,False)
        self.assertFalse(client.result('textDocument/completion',at)['isIncomplete'])
        # `///` docs are cut at 4096 bytes on a UTF-8 boundary (+ '...'); a 3-byte char straddles the cut.
        docs=small.replace('const c1:','/// '+'x'*4091+'\u20ac'*900+'\nconst c1:')
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':3},
                                                'contentChanges':[{'text':docs}]})
        at['position']=position(docs,docs.index('c14;')+3,False)
        item=next(i for i in client.result('textDocument/completion',at)['items'] if i['label']=='c1')
        value=item['documentation']['value']
        self.assertTrue(value.endswith('...'))
        self.assertLessEqual(len(value[:-3].encode('utf-8')),4096)
        self.assertEqual(value[:-3],('x'*4091+'\u20ac')[:len(value)-3])
        client.alive()
        self.assertEqual(client.stop(),0)

    # ----- request table (R3b.5): params schemas, response caps, test-only requests -----
    # ----- signatureHelp, hover docs, folding, selection (R3b.7) -----
    @staticmethod
    def offset_of(text,pos,utf8=False):
        """Character offset in a Python string of an LSP position."""
        lines=text.split('\n')
        base=sum(len(l)+1 for l in lines[:pos['line']])
        units=0
        for index,char in enumerate(lines[pos['line']]):
            if units>=pos['character']: return base+index
            units+=len(char.encode('utf-8')) if utf8 else len(char.encode('utf-16-le'))//2
        return base+len(lines[pos['line']])

    def slice_of(self,text,rng,utf8=False):
        return text[self.offset_of(text,rng['start'],utf8):self.offset_of(text,rng['end'],utf8)]

    SIGNATURE_MAIN=('module main;\n\n/// Adds two numbers.\nfn add(a: i32, b: i32): i32 {\n    return a + b;\n}\n\n'
                    'struct Point {\n    x: i32;\n    y: i32;\n}\n\n'
                    '/// Scales the point.\nfn Point.scale(self: &Point, factor: i32): i32 {\n'
                    '    return self.x * factor;\n}\n\n'
                    'fn Point.origin(): Point {\n    return Point { x: 0, y: 0 };\n}\n\n'
                    'fn main(): i32 {\n    let pt = Point { x: 1, y: 2 };\n    //BODY\n    return 0;\n}\n')

    def signature_client(self,**initialize):
        path=self.write('main.cx',self.SIGNATURE_MAIN)
        client=self.client(**initialize)
        client.open(path,self.SIGNATURE_MAIN)
        self.assertEqual(errors(client.diagnostics(path)),[])
        client.version=1
        return client,path

    def signature(self,client,path,fragment,utf8=False):
        """signatureHelp at '|' in `fragment`, written over the anchor line of SIGNATURE_MAIN."""
        text=self.SIGNATURE_MAIN.replace('//BODY',fragment.replace('|',''))
        offset=self.SIGNATURE_MAIN.index('//BODY')+fragment.index('|')
        client.version+=1
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                'contentChanges':[{'text':text}]})
        return client.result('textDocument/signatureHelp',{'textDocument':{'uri':uri(path)},
                                                          'position':position(text,offset,utf8)})

    def parameters(self,result):
        signature=result['signatures'][0]
        return [signature['label'][a:b] for a,b in (p['label'] for p in signature['parameters'])]

    def test_signature_help(self):
        client,path=self.signature_client(options={'crux':{'testing':True}})
        before=client.result('crux/stats',{})
        add=['a: i32','b: i32']
        # (fragment with '|' = cursor, active parameter); the text is mid-edit in most of them
        cases=(
            ('let r = add(|',0),('let r = add(1, |',1),('let r = add(|);',0),('let r = add(1, |);',1),
            ('let r = add(1, 2|);',1),('let r = add(1|, 2);',0),('let r = add(1, 2, |);',2),
            ('let r = add(add(1, |',1),('let r = add(add(1, 2), |',1),('let r = add(add(1, 2)|, 3);',0),
            ('let r = add(pt.x, add(|',0),('let r = add(\n        1,\n        |',1),
            ('let r = add(1, [2, 3|',1),('let r = add(1, "a, b"|',1),('let r = add (1, |',1),
        )
        for fragment,active in cases:
            with self.subTest(fragment=fragment):
                result=self.signature(client,path,'    '+fragment)
                self.assertEqual(result['signatures'][0]['label'],'fn add(a: i32, b: i32): i32')
                self.assertEqual(self.parameters(result),add)
                self.assertEqual((result['activeSignature'],result['activeParameter']),(0,active))
                self.assertEqual(result['signatures'][0]['documentation'],
                                 {'kind':'markdown','value':'Adds two numbers.'})
        with self.subTest('method: the receiver is not an argument'):
            result=self.signature(client,path,'    let r = pt.scale(1, |')
            self.assertEqual(result['signatures'][0]['label'],'fn Point.scale(self: &main::Point, factor: i32): i32')
            self.assertEqual(self.parameters(result),['factor: i32'])
            self.assertEqual(result['signatures'][0]['documentation']['value'],'Scales the point.')
            self.assertEqual(self.parameters(self.signature(client,path,'    let r = pt.scale(|);')),['factor: i32'])
        with self.subTest('static method, no parameters'):
            result=self.signature(client,path,'    let r = Point.origin(|')
            self.assertEqual(result['signatures'][0]['label'],'fn Point.origin(): main::Point')
            self.assertEqual((self.parameters(result),result['activeParameter']),([],0))
            self.assertNotIn('documentation',result['signatures'][0])
        for fragment in ('let r = (1 + |','let r = add("a, |','// add(1, |','/* add(1, |','if (|\n    return 0;',
                         'while (pt.x < |','let r = nope(|','let r = pt.x(|','let r = 1 + |;'):
            with self.subTest(null=fragment):
                self.assertIsNone(self.signature(client,path,'    '+fragment))
        with self.subTest('non-BMP text before the call, both position encodings'):
            fragment='    /* a😀b */ let r = add(1, |'
            for encodings,utf8 in ((None,False),(['utf-8'],True)):
                other,other_path=self.signature_client(encodings=encodings) if encodings else (client,path)
                result=self.signature(other,other_path,fragment,utf8)
                self.assertEqual((self.parameters(result),result['activeParameter']),(add,1))
        stats=client.result('crux/stats',{})
        self.assertGreater(stats['probe_analyses'],before['probe_analyses'])
        self.assertGreater(stats['probe_hits'],before['probe_hits'])
        self.assertLessEqual(stats['probe_hits'],stats['probe_analyses'])
        self.assertGreater(stats['probe_rechecks'],before['probe_rechecks'],'D256: chained probes recheck')
        self.assertEqual(client.stop(),0)

    def test_multi_source_from_hover_signature_and_hints(self):
        # R4-14 s3 (D949): hover + signature help show the whole `from a, b` list (as a single
        # `from` is shown); an explicit list gets no borrow-source inlay hint (only inferred do).
        text=('module main;\n\nstruct Item { n: i32; }\n\n'
              'fn pick(a: &Item, b: &Item, first: bool): &Item from a, b {\n'
              '    if (first) {\n        return a;\n    }\n    return b;\n}\n\n'
              'fn main(): i32 {\n    let x = Item { n: 1 };\n    let y = Item { n: 2 };\n'
              '    let r = pick(&x, &y, true);\n    //BODY\n    return r.n;\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        label='fn pick(a: &main::Item, b: &main::Item, first: bool): &main::Item from a, b'
        at=text.rindex('pick(')+1
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                  'position':position(text,at,False)})['contents']['value']
        self.assertIn('from a, b',hover)
        self.assertEqual([h for h in self.hints(client,path,text) if h[0].startswith('from')],[])
        fragment='let s = pick(&x, |'
        body=text.replace('//BODY',fragment.replace('|',''))
        client.version=2
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                'contentChanges':[{'text':body}]})
        offset=text.index('//BODY')+fragment.index('|')
        result=client.result('textDocument/signatureHelp',{'textDocument':{'uri':uri(path)},
                                                          'position':position(body,offset,False)})
        self.assertEqual(result['signatures'][0]['label'],label)
        self.assertEqual(self.parameters(result),['a: &main::Item','b: &main::Item','first: bool'])
        self.assertEqual(result['activeParameter'],1)
        self.assertEqual(client.stop(),0)

    def test_signature_help_ranges_unsafe_and_never_fn(self):
        # The parameter ranges are found from '(' in display_function's label: an `unsafe fn`
        # prefix and a `: never` suffix must not shift them (c-syntax-tools nit).
        text=('module main;\n\nunsafe fn poke(p: u8*, v: u8) {\n    unsafe { *p = v; }\n}\n\n'
              'fn stop(code: i32, why: bool): never {\n    while (true) {\n    }\n}\n\n'
              'fn main(): i32 {\n    //BODY\n    return 0;\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        client.version=1
        for fragment,label,params,active in (
                ('unsafe { poke(null, |); }',
                 'unsafe fn poke(p: u8*, v: u8)',['p: u8*','v: u8'],1),
                # c-debt-batch2 (c-lsp-interp row): an open `unsafe {` mid-edit. Old: null.
                ('unsafe { poke(null, |',
                 'unsafe fn poke(p: u8*, v: u8)',['p: u8*','v: u8'],1),
                ('stop(1, |','fn stop(code: i32, why: bool): never',['code: i32','why: bool'],1)):
            with self.subTest(fragment=fragment):
                body=text.replace('//BODY',fragment.replace('|',''))
                client.version+=1
                client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                        'contentChanges':[{'text':body}]})
                offset=text.index('//BODY')+fragment.index('|')
                result=client.result('textDocument/signatureHelp',{'textDocument':{'uri':uri(path)},
                                                                  'position':position(body,offset,False)})
                self.assertEqual(result['signatures'][0]['label'],label)
                self.assertEqual(self.parameters(result),params)
                self.assertEqual(result['activeParameter'],active)
        self.assertEqual(client.stop(),0)

    def test_signature_help_and_hover_show_params(self):
        # R5.8b (D615): hover + signature help spell `params xs: Slice<T>`; every argument at or
        # past the `params` position marks it active.
        text=('module main;\n\nfn sum(scale: i64, params xs: Slice<i64>): i64 {\n    return scale;\n}\n\n'
              'fn main(): i32 {\n    let t = sum(1, 2, 3);\n    //BODY\n    return 0;\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        label='fn sum(scale: i64, params xs: Slice<i64>): i64'
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                  'position':position(text,text.rindex('sum(')+1,False)})
        self.assertIn(label,hover['contents']['value'])
        client.version=1
        for fragment,active in (('sum(|',0),('sum(1, |',1),('sum(1, 2, 3, |',1),('sum(1, 2, 3, 4, 5|);',1)):
            with self.subTest(fragment=fragment):
                body=text.replace('//BODY',fragment.replace('|',''))
                client.version+=1
                client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                        'contentChanges':[{'text':body}]})
                offset=text.index('//BODY')+fragment.index('|')
                result=client.result('textDocument/signatureHelp',{'textDocument':{'uri':uri(path)},
                                                                  'position':position(body,offset,False)})
                self.assertEqual(result['signatures'][0]['label'],label)
                self.assertEqual(self.parameters(result),['scale: i64','params xs: Slice<i64>'])
                self.assertEqual(result['activeParameter'],active)
        self.assertEqual(client.stop(),0)

    def test_signature_help_uses_the_documents_own_analysis_for_a_complete_call(self):
        client,path=self.signature_client(options={'crux':{'testing':True}})
        before=client.result('crux/stats',{})
        result=self.signature(client,path,'    let r = add(1, 2|);')
        self.assertEqual(result['activeParameter'],1)
        after=client.result('crux/stats',{})
        self.assertEqual(after['probe_analyses'],before['probe_analyses'],'resolved by the edit analysis')
        result=self.signature(client,path,'    let r = add(1, |')
        self.assertEqual(result['activeParameter'],1)
        again=client.result('crux/stats',{})
        self.assertEqual(again['probe_analyses']-after['probe_analyses'],1,'one probe analysis of the closed call')
        self.assertEqual(again['probe_hits']-after['probe_hits'],1)
        self.assertEqual(client.stop(),0)

    def test_signature_help_probe_arguments_do_not_leak_state(self):
        # D235 review: a failed argument of a wrong-arity call (here a match arm that binds `add`
        # and then fails) must not leave its scope for the next argument, where `add` would
        # shadow the function and end the probe before the call under the cursor is indexed.
        text=('module main;\n\n/// Adds two numbers.\nfn add(a: i32, b: i32): i32 {\n    return a + b;\n}\n\n'
              'enum Kind {\n    small,\n    large { add: i32 },\n}\n\n'
              'fn main(): i32 {\n    let k = Kind.small;\n    //BODY\n    return 0;\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        fragment='let r = add(match k { .large { add } => add + nope, .small => 0, }, 7, add(1, |'
        edited=text.replace('//BODY',fragment.replace('|',''))
        offset=text.index('//BODY')+fragment.index('|')
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':2},
                                                'contentChanges':[{'text':edited}]})
        result=client.result('textDocument/signatureHelp',{'textDocument':{'uri':uri(path)},
                                                          'position':position(edited,offset,False)})
        self.assertIsNotNone(result)
        self.assertEqual(result['signatures'][0]['label'],'fn add(a: i32, b: i32): i32')
        self.assertEqual(result['activeParameter'],1)
        self.assertEqual(client.stop(),0)

    def test_signature_help_label_is_capped(self):
        params=', '.join(f'p{i:05}: u8' for i in range(8000))
        text=(f'module main;\n\n/// Wide.\nfn wide({params}): i32 {{\n    return 0;\n}}\n\n'
              'fn main(): i32 {\n    return wide(1, 2);\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        client.diagnostics(path) # the call has the wrong argument count: the callee still resolves
        offset=text.index('wide(1, 2')+len('wide(1, ')
        result=client.result('textDocument/signatureHelp',{'textDocument':{'uri':uri(path)},
                                                          'position':position(text,offset,False)})
        signature=result['signatures'][0]
        self.assertLessEqual(len(signature['label'].encode()),64*1024+3)
        self.assertTrue(signature['label'].endswith('...'))
        self.assertEqual(result['activeParameter'],1)
        self.assertEqual(signature['parameters'][0]['label'],[8,18])
        self.assertTrue(0<len(signature['parameters'])<8000)
        self.assertTrue(all(p['label'][1]<=len(signature['label']) for p in signature['parameters']))
        self.assertEqual(client.stop(),0)

    def test_hover_shows_doc_comments(self):
        client,path=self.completion_client()
        fragment=('    let r = add(local_limit, geo::limit);\n    let b = Crate { width: 1 };\n'
                  '    let c = geo::gauge();')
        text=self.COMPLETION_MAIN.replace('//BODY',fragment)
        client.version+=1
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                'contentChanges':[{'text':text}]})
        def hover(needle,shift=0):
            at=text.index(needle)+shift
            return client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                      'position':position(text,at,False)})['contents']['value']
        with self.subTest('function, constant, imported constant, field'):
            self.assertTrue(hover('add(local').endswith('\n```\n\nAdds two numbers.\nSecond line.'))
            # A constant's folded value (D262 systems block) sits between the code and the docs.
            self.assertTrue(hover('local_limit,').endswith('\n```\n\nvalue 3\n\nLocal limit doc.'))
            self.assertTrue(hover('limit)',0).endswith('\n```\n\nvalue 7\n\nDefault upper bound.'))
            self.assertTrue(hover('width: 1').endswith('\n```\n\nWidth in cells.'))
        with self.subTest('no docs: the code block only'):
            self.assertTrue(hover('geo::gauge').endswith('\n```'),hover('geo::gauge'))
            self.assertTrue(hover('r = add').endswith('\n```'))
            # A structure has no docs here, only the layout block (D262): nothing after it.
            self.assertIn('\n```\n\nsize ',hover('Point { x: 1'))
            self.assertNotIn('///',hover('Point { x: 1'))
        self.assertEqual(client.stop(),0)

    def test_hover_skips_four_slash_comments(self):
        # c-debt-batch7 (crux-doc 4 row): `////` is a plain comment, never docs (src/lsp/docs.cpp);
        # a `///` block above still shows.
        text=('module main;\n\n'
              '//// Plain note, not docs.\n'
              'fn plain(): i32 { return 1; }\n'
              '/// Real docs.\n'
              'fn real(): i32 { return 2; }\n'
              'fn main(): i32 { return plain() + real() - 3; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        client.diagnostics(main)
        def hover(needle):
            return client.result('textDocument/hover',{'textDocument':{'uri':uri(main)},
                                                      'position':position(text,text.index(needle),False)})['contents']['value']
        self.assertTrue(hover('plain() +').endswith('\n```'),hover('plain() +'))
        self.assertNotIn('Plain note',hover('plain() +'))
        self.assertTrue(hover('real() -').endswith('\n```\n\nReal docs.'),hover('real() -'))
        self.assertEqual(client.stop(),0)

    def test_hover_shows_interface_docs(self):
        # W0701 fix: an interface requirement shows its `///` docs on hover.
        text=('module main;\n\n'
              '/// Equality.\n'
              'interface Same {\n'
              '    /// The test.\n'
              '    fn same(self: &Self, other: &Self): bool;\n'
              '}\n'
              'fn check<T: Same>(a: &T, b: &T): bool { return a.same(b); }\n'
              'fn main() {}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        client.diagnostics(main)
        def hover(needle):
            return client.result('textDocument/hover',{'textDocument':{'uri':uri(main)},
                                                      'position':position(text,text.index(needle),False)})['contents']['value']
        # An interface NAME has no hover yet (hardening-debt docs row); its requirement does.
        self.assertTrue(hover('same(b)').endswith('\n```\n\nThe test.'),hover('same(b)'))
        self.assertEqual(client.stop(),0)

    @staticmethod
    def link_text(body):
        # The editor rendering of a JSON `doc` body (src/doc/editor.cpp link_text), fences kept.
        lines,fence=[],False
        for line in body.split('\n'):
            if line.strip().startswith('```'):
                fence=not fence
            elif not fence:
                line=re.sub(r'\{@link\s+([^\s}]+)(?:\s+([^}]*?))?\s*\}',
                            lambda m: m.group(2) or f'`{m.group(1)}`',line)
            lines.append(line)
        return '\n'.join(lines)

    def test_doc_hover_matches_doc_json(self):
        # crux-doc.md step 4 / D310: hover formats `///` through src/doc/; its body is the
        # `cruxc doc --format json` body of the same fixture, then the tag sections.
        fixture=Path(__file__).resolve().parent/'doc'/'links'
        expected=json.loads((fixture/'expected.json').read_text())
        shift=next(item for module in expected['modules'] for item in module['items']
                   if item['id']=='geo::shift')
        self.write('geo.cx',(fixture/'geo.cx').read_text())
        text=(fixture/'app.cx').read_text().replace(
            'fn main() {}','fn main() {\n    let q = geo::shift(Point { x: 1, y: 2 }, 3);\n}')
        path=self.write('app.cx',text)
        client=self.client()
        client.open(path,text)
        client.diagnostics(path)
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                 'position':position(text,text.index('shift('),False)})
        value=hover['contents']['value']
        docs=value[value.index('\n```\n\n')+len('\n```\n\n'):]
        body=self.link_text(shift['doc'])
        self.assertEqual(body,'Moves a point; see `Point.x` and the left side.\n\n'
                              '```crux\n{@link not_a_link_in_a_fence}\n```')
        self.assertEqual(docs,body+'\n\n**Parameters**\n\n- `p` the point\n- `by` how far'
                              '\n\n**Returns** the moved point\n\n**See** `width`')
        with self.subTest('signatureHelp: the active parameter shows its @param'):
            at=text.index(', 3)')+2
            result=client.result('textDocument/signatureHelp',{'textDocument':{'uri':uri(path)},
                                                              'position':position(text,at,False)})
            signature=result['signatures'][0]
            self.assertEqual(result['activeParameter'],1)
            self.assertEqual([p['documentation']['value'] for p in signature['parameters']],
                             ['`p` the point','`by` how far'])
            self.assertEqual(signature['documentation']['value'],docs)
        self.assertEqual(client.stop(),0)

    FOLDING_TEXT=('module main;\nimport a::b;\nimport a::c;\n\n/// Doc line one.\n/// Doc line two.\n'
                  'fn main(): i32 {\n    let x = [\n        1,\n        2,\n    ];\n    /* block\n       comment */\n'
                  '    // single\n    return 0;\n}\n\nfn short() { }\nfn call(a: i32) {\n    call(\n        1\n    );\n}\n')

    def fold(self,client,path,text,version=1):
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':version},
                                                'contentChanges':[{'text':text}]})
        return client.result('textDocument/foldingRange',{'textDocument':{'uri':uri(path)}})

    def test_folding_ranges(self):
        path=self.write('main.cx',self.FOLDING_TEXT)
        client=self.client()
        client.open(path,self.FOLDING_TEXT)
        client.diagnostics(path)
        expected=[{'startLine':1,'endLine':2,'kind':'imports'},{'startLine':4,'endLine':5,'kind':'comment'},
                  {'startLine':6,'endLine':14},{'startLine':7,'endLine':9},
                  {'startLine':11,'endLine':12,'kind':'comment'},
                  {'startLine':18,'endLine':21},{'startLine':19,'endLine':20}]
        with self.subTest('lf'):
            self.assertEqual(client.result('textDocument/foldingRange',{'textDocument':{'uri':uri(path)}}),expected)
        with self.subTest('crlf'):
            self.assertEqual(self.fold(client,path,self.FOLDING_TEXT.replace('\n','\r\n'),2),expected)
        with self.subTest('mid-edit text still folds what closed'):
            broken='fn a() {\n    if x {\n        let s = "abc\n        call(\n    }\n}\nfn b( {\n    /* open\n'
            ranges=self.fold(client,path,broken,3)
            self.assertIn({'startLine':0,'endLine':4},ranges)
            self.assertTrue(all(r['endLine']>r['startLine'] for r in ranges))
            self.assertEqual(self.fold(client,path,'',4),[])
        with self.subTest('stray closers and a deep unclosed stack'):
            self.assertEqual(self.fold(client,path,'}\n)\n]\n{{{{{{{{\n',5),[])
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_folding_ranges_are_capped(self):
        text=''.join(f'fn f{i}() {{\n    return;\n}}\n' for i in range(6000))
        path=self.write('main.cx',text)
        client=self.client(options={'crux':{'testing':True}})
        client.open(path,text)
        client.diagnostics(path)
        ranges=client.result('textDocument/foldingRange',{'textDocument':{'uri':uri(path)}})
        self.assertEqual(len(ranges),5000)
        self.assertEqual(ranges[0],{'startLine':0,'endLine':1})
        notice=client.wait(lambda m: m.get('method')=='window/showMessage')
        self.assertIn('6000 results, showing the first 5000',notice['params']['message'])
        self.assertEqual(client.result('crux/stats',{})['truncated_responses'],1)
        self.assertEqual(client.stop(),0)

    def test_folding_ranges_cap_the_work_not_just_the_response(self):
        depth=500000
        text='(\n'*depth+')'*depth
        path=self.write('main.cx',text)
        client=self.client(options={'crux':{'testing':True}})
        client.open(path,text)
        client.diagnostics(path)
        ranges=client.result('textDocument/foldingRange',{'textDocument':{'uri':uri(path)}})
        self.assertEqual(len(ranges),5000)
        self.assertEqual(ranges[0],{'startLine':0,'endLine':depth})
        notice=client.wait(lambda m: m.get('method')=='window/showMessage')['params']['message']
        self.assertRegex(notice,r'^textDocument/foldingRange: (\d+) results, showing the first 5000$')
        self.assertGreater(int(notice.split()[1]),400000)
        self.assertEqual(client.result('crux/stats',{})['truncated_responses'],1)
        self.assertEqual(client.stop(),0)

    SELECTION_TEXT='module main;\n\nfn main(): i32 {\n    let total = add(1, "é😀x");\n    return total;\n}\n'

    def chain(self,client,path,text,needle,shift=0,utf8=False,nth=0):
        at=-1
        for _ in range(nth+1): at=text.index(needle,at+1)
        result=client.result('textDocument/selectionRange',{'textDocument':{'uri':uri(path)},
                             'positions':[position(text,at+shift,utf8)]})
        self.assertEqual(len(result),1)
        node,levels=result[0],[]
        while node:
            levels.append(self.slice_of(text,node['range'],utf8))
            node=node.get('parent')
        return levels

    def test_selection_ranges(self):
        text=self.SELECTION_TEXT
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        client.diagnostics(path)
        body='let total = add(1, "é😀x");\n    return total;'
        function='fn main(): i32 {\n    '+body+'\n}'
        with self.subTest('argument'):
            self.assertEqual(self.chain(client,path,text,'1, ',0),
                             ['1','1, "é😀x"','(1, "é😀x")','let total = add(1, "é😀x")',body,'{\n    '+body+'\n}',
                              function,text])
        with self.subTest('inside a text literal, after a non-BMP character'):
            for encodings,utf8 in ((None,False),(['utf-8'],True)):
                other=client if encodings is None else self.client(encodings=encodings)
                if encodings: other.open(path,text); other.diagnostics(path)
                levels=self.chain(other,path,text,'x"',0,utf8)
                self.assertEqual(levels[:4],['x','é😀x','"é😀x"','1, "é😀x"'])
        with self.subTest('statement keyword and identifier'):
            self.assertEqual(self.chain(client,path,text,'return total',3)[:3],['return','return total',body])
            self.assertEqual(self.chain(client,path,text,'total;',2)[:2],['total','return total'])
        with self.subTest('whitespace and the end of the text'):
            levels=self.chain(client,path,text,'    let',2)
            self.assertEqual(levels[0],'')
            self.assertEqual(levels[-1],text)
            self.assertEqual(self.chain(client,path,text,'}\n',2)[-1],text)
        with self.subTest('several positions, in request order'):
            result=client.result('textDocument/selectionRange',{'textDocument':{'uri':uri(path)},
                'positions':[position(text,text.index('return'),False),position(text,text.index('main'),False),
                             position(text,text.index('return'),False)]})
            self.assertEqual([self.slice_of(text,r['range']) for r in result],['return','main','return'])
            self.assertEqual(client.result('textDocument/selectionRange',{'textDocument':{'uri':uri(path)},
                                                                         'positions':[]}),[])
        with self.subTest('text that does not parse'):
            broken='fn a( {\n    let q = add(1, "unclosed\n    /* open\n'
            client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':2},
                                                    'contentChanges':[{'text':broken}]})
            levels=self.chain(client,path,broken,'add',1)
            self.assertEqual(levels[0],'add')
            self.assertEqual(levels[-1],broken)
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_selection_ranges_are_bounded(self):
        depth=500
        text='fn main() {\n    let v = '+'('*depth+'7'+')'*depth+';\n}\n'
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        client.diagnostics(path)
        chain=self.chain(client,path,text,'7')
        self.assertEqual(len(chain),64)
        self.assertEqual(chain[0],'7')
        self.assertEqual(chain[-1],text)
        for inner,outer in zip(chain,chain[1:]):
            self.assertIn(inner,outer)
        at=position(text,text.index('7'),False)
        for positions in ([at]*256,):
            self.assertEqual(len(client.result('textDocument/selectionRange',
                             {'textDocument':{'uri':uri(path)},'positions':positions})),256)
        for bad in ([at]*257,None,{},'x',[at,{'line':-1,'character':0}],[at,{'line':0}],[7]):
            with self.subTest(positions=bad):
                params={'textDocument':{'uri':uri(path)}}
                if bad is not None: params['positions']=bad
                self.assertEqual(client.request('textDocument/selectionRange',params)['error']['code'],-32602)
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_selection_ranges_stop_climbing_at_the_level_cap(self):
        # A deep unclosed stack: work must be positions x levels, not positions x depth.
        # (One bracket per line: a single huge line makes every position conversion O(line).)
        depth=500000
        text='(\n'*depth
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        client.diagnostics(path)
        positions=[position(text,2*(depth-i)-1,False) for i in range(256)]
        with Stopwatch(client.process.pid) as cost: # server CPU time: load-robust
            result=client.result('textDocument/selectionRange',
                                 {'textDocument':{'uri':uri(path)},'positions':positions})
        elapsed=cost.seconds
        self.assertEqual(len(result),256)
        for node in result:
            levels=0
            while node:
                levels+=1
                node=node.get('parent')
            self.assertEqual(levels,64)
        self.assertLess(elapsed,8) # ~2 s fixed, ~13 s without the climb stop (Debug)
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_selection_ranges_trim_blank_frames_in_constant_time(self):
        # A frame that is only whitespace, filling the document: trimming it must not walk the
        # whitespace per position (was ~0.4 s per position at 4 MiB, ~12 s for 256 positions).
        blanks=4*1024*1024-16 # the largest document the server keeps (4 MiB)
        text='fn f() {('+'\n'*blanks+')}'
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        client.diagnostics(path)
        positions=[{'line':1+i*1000,'character':0} for i in range(256)]
        with Stopwatch(client.process.pid) as cost: # server CPU time: load-robust
            result=client.result('textDocument/selectionRange',
                                 {'textDocument':{'uri':uri(path)},'positions':positions})
        elapsed=cost.seconds
        self.assertEqual(len(result),256)
        for node in result:
            while node.get('parent'):
                node=node['parent']
            self.assertEqual(node['range']['start'],{'line':0,'character':0})
            self.assertEqual(node['range']['end'],{'line':blanks,'character':2})
        self.assertLess(elapsed,4) # ~12 s with a byte walk per position (Debug)
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_scan_probes_past_the_work_bound_see_no_brackets(self):
        # The text scan stops after max_scan_items (2 Mi) items; a probe past the stop has no
        # known frame, so selection gives the word and the document, never the frame the scan
        # happened to be in when it stopped.
        text='fn main() {\n    let v = f('+','*(2*1024*1024+64)+' tail);\n}\n'
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        client.diagnostics(path)
        self.assertEqual(self.chain(client,path,text,'tail'),['tail',text])
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_folding_sees_past_a_backslash_at_a_string_line_end(self):
        # A text literal ends at the line break even after a backslash (the lexer does the same),
        # so the brackets on the next lines still fold.
        text='fn a() {\n    let s = "x\\\n    call(\n        1,\n    );\n}\n'
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        client.diagnostics(path)
        ranges=self.fold(client,path,text,2)
        self.assertEqual(ranges,[{'startLine':0,'endLine':4},{'startLine':2,'endLine':3}])
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_selection_past_the_text_end_clamps_to_the_end(self):
        text='fn main() {\n    return;\n}\n'
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        client.diagnostics(path)
        for at in ({'line':99,'character':0},{'line':2,'character':99},{'line':3,'character':7}):
            with self.subTest(position=at):
                result=client.result('textDocument/selectionRange',
                                     {'textDocument':{'uri':uri(path)},'positions':[at]})
                node=result[0]
                self.assertEqual(node['range']['start'],node['range']['end'])
                self.assertGreaterEqual(node['range']['start']['line'],2)
                while node.get('parent'):
                    inner=node['range']
                    node=node['parent']
                    self.assertLessEqual((node['range']['start']['line'],node['range']['start']['character']),
                                         (inner['start']['line'],inner['start']['character']))
                self.assertEqual(node['range']['start'],{'line':0,'character':0})
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_request_params_are_validated(self):
        text='module main;\n\nfn main(): i32 {\n    return 0;\n}\n'
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        client.diagnostics(path)
        document={'uri':uri(path)}
        good={'line':2,'character':4}
        bad_positions=[None,{},{'line':2},{'line':-1,'character':0},{'line':2,'character':-5},
                       {'line':'2','character':4},{'line':2.5,'character':4},
                       {'line':2,'character':2**31},{'line':2**63,'character':0},[2,4]]
        for method in ('textDocument/hover','textDocument/definition','textDocument/completion',
                       'textDocument/signatureHelp'):
            for bad in bad_positions:
                with self.subTest(method=method,position=bad):
                    params={'textDocument':document}
                    if bad is not None: params['position']=bad
                    response=client.request(method,params)
                    self.assertEqual(response.get('error',{}).get('code'),-32602,response)
            self.assertNotIn('error',client.request(method,{'textDocument':document,'position':good}))
            self.assertNotIn('error',client.request(method,{'textDocument':document,
                             'position':{'line':2**31-1,'character':2**31-1}}))
        for bad in (None,{},{'start':good},{'start':good,'end':{'line':-1,'character':0}},'0-1'):
            with self.subTest(range=bad):
                params={'textDocument':document,'options':{'tabSize':4,'insertSpaces':True}}
                if bad is not None: params['range']=bad
                response=client.request('textDocument/rangeFormatting',params)
                self.assertEqual(response.get('error',{}).get('code'),-32602,response)
        for method in ('textDocument/documentSymbol','textDocument/formatting','textDocument/foldingRange',
                       'textDocument/selectionRange'):
            for bad in ({},{'textDocument':{}},{'textDocument':{'uri':7}},{'textDocument':'x'}):
                with self.subTest(method=method,params=bad):
                    self.assertEqual(client.request(method,bad)['error']['code'],-32602)
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_unknown_method_echo_is_bounded(self):
        client=self.client()
        response=client.request('x'*100000,{})
        self.assertEqual(response['error']['code'],-32601)
        self.assertLess(len(response['error']['message']),200)
        # A cut never splits a UTF-8 sequence (the reply must stay valid JSON text).
        response=client.request('é'*1000,{})
        self.assertLess(len(response['error']['message'].encode()),200)
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_document_symbols_are_capped(self):
        text='module main;\n\n'+''.join(f'const c{i}: i32 = {i};\n' for i in range(1500))
        text+='\nfn main(): i32 {\n    return 0;\n}\n'
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        client.diagnostics(path)
        symbols=client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(path)}})
        def count(items): return sum(1+count(s.get('children',[])) for s in items)
        self.assertEqual(count(symbols),1000)
        self.assertEqual(symbols[0]['name'],'main')
        notice=client.wait(lambda m: m.get('method')=='window/showMessage')
        self.assertIn('1502 results, showing the first 1000',notice['params']['message'])
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_hover_is_capped(self):
        params=', '.join(f'p{i:05}: u8' for i in range(8000))
        # The comment marks wide and its parameters unused on purpose (no W0927/W0924 lint
        # explain text appended after the capped signature).
        text=(f'module main;\n\n// unused stub: only its signature matters\nfn wide({params}): i32 {{\n'
              '    return 0;\n}\n\nfn main(): i32 {\n    return 0;\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                            'position':position(text,text.index('wide')+1,False)})
        value=hover['contents']['value']
        self.assertLess(len(value.encode()),64*1024+200)
        self.assertIn('fn wide(p00000: u8',value)
        self.assertIn('hover truncated at 65536 bytes',value)
        self.assertTrue(value.endswith('\n```'))
        self.assertEqual(client.stop(),0)

    def test_stats_request_only_in_testing_mode(self):
        text='module main;\n\nfn main(): i32 {\n    let value = 1;\n    return value;\n}\n'
        path=self.write('main.cx',text)
        plain=self.client()
        self.assertEqual(plain.request('crux/stats',{})['error']['code'],-32601)
        disabled=self.client(options={'crux':{'testing':False}})
        self.assertEqual(disabled.request('crux/stats',{})['error']['code'],-32601)
        for options in ({'crux':{'testing':True}},{'crux.testing':True}):
            with self.subTest(options=options):
                client=self.client(options=options)
                client.open(path,text)
                client.diagnostics(path)
                at={'textDocument':{'uri':uri(path)},'position':position(text,text.rindex('value'),False)}
                for _ in range(3):
                    self.assertIn('let value',client.result('textDocument/hover',at)['contents']['value'])
                client.result('textDocument/definition',at)
                # Only dispatched requests count: not for a document that is not open.
                closed={'textDocument':{'uri':uri(self.root/'closed.cx')},'position':{'line':0,'character':0}}
                self.assertEqual(client.request('textDocument/hover',closed)['error']['code'],-32602)
                stats=client.result('crux/stats',{})
                self.assertEqual(stats['finished_analyses'],1)
                self.assertEqual(stats['position_indexes'],1,'one interval index per analysis')
                self.assertEqual(stats['requests'],{'textDocument/hover':3,'textDocument/definition':1,
                                                    'crux/stats':1})
                self.assertEqual((stats['open_documents'],stats['analyzed_documents']),(1,1))
                self.assertEqual(stats['open_bytes'],len(text))
                self.assertEqual(stats['truncated_responses'],0)
                self.assertEqual(client.stop(),0)
        self.assertEqual(plain.stop(),0)
        self.assertEqual(disabled.stop(),0)

    # ----- analysis worker, snapshots, cancellation, project contexts (R3c.1, D212, D239, D240) -----
    UTIL_TEXT='module util;\npub fn value(): i32 { return 1; }\n'

    STALL_MS=2000

    def stalled(self,name='main.cx',**options):
        """A client whose analysis of `name` is held for STALL_MS (CRUX_INTERNAL_ANALYSIS_STALL),
        stopping early on cancellation: the analysis outlasts any request round trip whatever the
        build configuration or machine speed."""
        return self.client(env={'CRUX_INTERNAL_ANALYSIS_STALL':f'{name}:{self.STALL_MS}'},**options)

    def long_text(self,count=20):
        """A document with many declarations (the analysis duration comes from the stall)."""
        body=''.join(f'fn work{i}(a: i32): i32 {{\n    var s = a;\n    var i = 0;\n    while (i < 10) {{\n'
                     f'        s = s + util::value() + i;\n        i = i + 1;\n    }}\n    return s;\n}}\n'
                     for i in range(count))
        return 'module main;\nimport util;\n'+body+'fn main(): i32 { return work0(1); }\n'

    def wait_stats(self,client,predicate):
        deadline=time.time()+TIMEOUT
        while True:
            stats=client.result('crux/stats',{})
            if predicate(stats): return stats
            if time.time()>deadline: raise AssertionError(f'stats never matched: {stats}')
            time.sleep(0.005)

    def change(self,client,path,version,text):
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':version},
                                                'contentChanges':[{'text':text}]})

    def test_generic_result_requirements_follow_edits(self):
        good="module util; pub fn finish<T>(x: T) { discard move x; }\n"
        bad=good.replace("discard move x;","")
        util=self.write("util.cx",bad)
        self.write("relay.cx","module relay; import util; "
                   "pub fn relay<U>(x: U) { util::finish(move x); }\n")
        plain="module main; import relay; fn main() { relay::relay(1); }\n"
        result=plain.replace("relay(1)","relay<Result<i32, i32>>(ok(1))")
        main=self.write("main.cx",plain)
        client=self.client()
        client.open(util,bad)
        self.assertEqual(errors(client.diagnostics(util,1)),[])
        client.open(main,plain)
        self.assertEqual(errors(client.diagnostics(main,1)),[])

        def check(version,rejected):
            ds=errors(client.diagnostics(main,version))
            self.assertEqual([d["code"] for d in ds],["E0301"] if rejected else [],ds)
            if rejected:
                self.assertEqual(ds[0]["range"]["start"],position(result,result.index("relay::"),False))

        # Root-only rechecks keep the inferred restriction from the provider.
        for version,text in enumerate((result,plain,result),2):
            self.change(client,main,version,text)
            check(version,text==result)
        # A provider body edit changes the restriction without changing its signature.
        for version,text in enumerate((good,bad),2):
            self.change(client,util,version,text)
            self.assertEqual(errors(client.diagnostics(util,version)),[])
            check(4,text==bad)

    def test_projected_result_requirements_follow_edits(self):
        good="""module util;
pub interface Get { type Item; fn get(self: &Self): Self.Item; }
pub struct S impl Get {}
type S.Item = Result<i32, i32>;
pub fn S.get(self: &Self): Result<i32, i32> { return ok(1); }
pub struct N impl Get {}
type N.Item = i32;
pub fn N.get(self: &Self): i32 { return 1; }
pub interface Outer { type Inner: Get; }
pub struct A impl Outer {}
type A.Inner = N;
pub struct B impl Outer {}
type B.Inner = S;
pub fn take<I: Get>(x: &I) { discard x.get(); }
"""
        bad=good.replace("discard x.get();","let y = x.get();")
        util=self.write("util.cx",bad)
        self.write("relay.cx","module relay; import util; "
                   "pub fn relay<T: util::Outer>(x: &T.Inner) { util::take(x); }\n")
        plain=("module main; import util; import relay; "
               "fn main() { let x = util::N{}; relay::relay<util::A>(&x); }\n")
        result=plain.replace("util::N","util::S").replace("util::A","util::B")
        main=self.write("main.cx",plain)
        client=self.client()
        client.open(util,bad)
        self.assertEqual(errors(client.diagnostics(util,1)),[])
        client.open(main,plain)
        self.assertEqual(errors(client.diagnostics(main,1)),[])

        def check(version,rejected):
            ds=errors(client.diagnostics(main,version))
            self.assertEqual([d["code"] for d in ds],["E0301"] if rejected else [],ds)
            if rejected:
                self.assertIn("'T.Inner.Item'",ds[0]["message"])
                self.assertEqual(ds[0]["range"]["start"],position(result,result.index("relay::"),False))

        for version,text in enumerate((result,plain,result),2):
            self.change(client,main,version,text)
            check(version,text==result)
        for version,text in enumerate((good,bad),2):
            self.change(client,util,version,text)
            self.assertEqual(errors(client.diagnostics(util,version)),[])
            check(4,text==bad)

    def test_hover_answers_during_a_long_dependent_analysis(self):
        # D212: the worker analyzes; the main thread answers from finished snapshots meanwhile.
        util=self.write('util.cx',self.UTIL_TEXT)
        main=self.root/'main.cx'
        client=self.stalled(options={'crux':{'testing':True}})
        client.open(util,self.UTIL_TEXT)
        client.diagnostics(util,1)
        client.open(main,self.long_text())
        self.assertEqual(errors(client.diagnostics(main,1)),[])
        base=client.result('crux/stats',{})
        edited='module util;\n/// Edited.\npub fn value(): i32 { return 1; }\n'
        self.change(client,util,2,edited)
        client.diagnostics(util,2)
        # main imports util: its background analysis starts after the dependent debounce.
        self.wait_stats(client,lambda s: s['analyzing'] and s['analyses_started']==base['analyses_started']+2)
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(util)},
                                                  'position':position(edited,edited.index('value'),False)})
        self.assertIn('Edited.',hover['contents']['value'])
        during=client.result('crux/stats',{})
        self.assertTrue(during['analyzing'],'answered while the dependent analysis still ran')
        self.assertEqual(during['finished_analyses']-base['finished_analyses'],1,'only util finished so far')
        self.assertEqual(errors(client.diagnostics(main,1)),[],'the dependent republishes after')
        after=client.result('crux/stats',{})
        self.assertEqual(after['finished_analyses']-base['finished_analyses'],2)
        self.assertEqual(after['cancelled_analyses'],base['cancelled_analyses'])
        self.assertEqual(client.stop(),0)

    def test_request_on_another_document_preempts_a_background_job_and_reruns_it(self):
        # D240: a request that needs the worker for document X cancels a running background job of
        # document Y and leaves Y stale; Y's analysis runs again afterwards and republishes.
        util=self.write('util.cx',self.UTIL_TEXT)
        main=self.root/'main.cx'
        client=self.stalled(options={'crux':{'testing':True}})
        client.open(util,self.UTIL_TEXT)
        client.diagnostics(util,1)
        client.open(main,self.long_text())
        self.assertEqual(errors(client.diagnostics(main,1)),[])
        base=client.result('crux/stats',{})
        edited='module util;\npub fn value(): i32 {\n    let x = 1;\n    return x;\n}\n'
        self.change(client,util,2,edited)
        client.diagnostics(util,2)
        self.wait_stats(client,lambda s: s['analyzing'] and s['analyses_started']==base['analyses_started']+2)
        # completion probes util on the worker (D207): make_room cancels main's running job.
        offset=edited.index('return x')+len('return x')
        result=client.result('textDocument/completion',{'textDocument':{'uri':uri(util)},
                                                        'position':position(edited,offset,False)})
        self.assertIn('items',result)
        mid=client.result('crux/stats',{})
        self.assertGreaterEqual(mid['probe_analyses']-base['probe_analyses'],1,'the request used the worker')
        self.assertEqual(mid['cancelled_analyses']-base['cancelled_analyses'],1,'main preempted')
        self.assertEqual(mid['finished_analyses']-base['finished_analyses'],1,'only util finished so far')
        # main was left stale: it analyzes again and republishes.
        self.assertEqual(errors(client.diagnostics(main,1)),[],'the preempted dependent republishes')
        after=client.result('crux/stats',{})
        self.assertEqual(after['finished_analyses']-mid['finished_analyses'],1,'main re-analyzed once')
        self.assertEqual(after['cancelled_analyses'],mid['cancelled_analyses'])
        self.assertEqual(client.stop(),0)

    def test_superseded_analysis_stops_early(self):
        # D212: an edit cancels the running analysis of the older version at a declaration
        # boundary; only the newest version finishes and publishes.
        self.write('util.cx',self.UTIL_TEXT)
        main=self.root/'main.cx'
        text=self.long_text()
        client=self.stalled(options={'crux':{'testing':True}})
        client.open(main,text)
        client.diagnostics(main,1)
        base=client.result('crux/stats',{})
        self.change(client,main,2,text.replace('return work0(1);','return work0(2);'))
        self.wait_stats(client,lambda s: s['analyzing'] and s['analyses_started']==base['analyses_started']+1)
        self.change(client,main,3,text.replace('return work0(1);','return work0(3);'))
        self.assertEqual(errors(client.diagnostics(main,3)),[])
        stats=client.result('crux/stats',{})
        self.assertEqual(stats['cancelled_analyses']-base['cancelled_analyses'],1,'version 2 stopped early')
        self.assertEqual(stats['finished_analyses']-base['finished_analyses'],1,'only version 3 finished')
        self.assertEqual(stats['analyses_started']-base['analyses_started'],2)
        self.assertNotIn(2,[m['params'].get('version') for m in client.published()])
        self.assertEqual(client.stop(),0)

    def test_cancelled_request_stops_waiting_for_its_analysis(self):
        # D212: a request waits for its own version's analysis; a cancellation ends the wait at
        # once, while the analysis itself goes on and publishes.
        self.write('util.cx',self.UTIL_TEXT)
        main=self.root/'main.cx'
        text=self.long_text()
        client=self.stalled()
        client.open(main,text)
        client.diagnostics(main,1)
        edited=text.replace('return work0(1);','return work0(2);')
        self.change(client,main,2,edited)
        id,message=client.request_message('textDocument/hover',{'textDocument':{'uri':uri(main)},
            'position':position(edited,edited.index('work0(2)'),False)})
        client.send(message)
        time.sleep(0.1)
        client.send({'jsonrpc':'2.0','method':'$/cancelRequest','params':{'id':id}})
        self.assertEqual(client.response(id)['error']['code'],-32800)
        self.assertNotIn(2,[m['params'].get('version') for m in client.published()],
                         'cancelled before the analysis finished')
        self.assertEqual(errors(client.diagnostics(main,2)),[])
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(main)},
            'position':position(edited,edited.index('work0(2)'),False)})
        self.assertIn('fn work0',hover['contents']['value'])
        self.assertEqual(client.stop(),0)

    def test_project_context_is_cached_until_a_manifest_changes(self):
        # D239: one package-graph resolution per manifest root, again after a manifest change
        # on disk or workspace/didChangeWatchedFiles.
        examples=Path(__file__).resolve().parent.parent/'examples'/'packages'
        for name in ('vortex-common','vortex-packer'):
            shutil.copytree(examples/name,self.root/name,ignore=shutil.ignore_patterns('.crux'))
        main=self.root/'vortex-packer/src/main.cx'
        text=main.read_text()
        client=self.client(options={'crux':{'testing':True}})
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main,1)),[])
        resolutions=lambda: client.result('crux/stats',{})['project_resolutions']
        self.assertEqual(resolutions(),1)
        version=1
        def edit():
            nonlocal version
            version+=1
            self.change(client,main,version,text+'\n'*version)
            self.assertEqual(errors(client.diagnostics(main,version)),[])
        edit()
        edit()
        self.assertEqual(resolutions(),1,'edits reuse the resolved graph')
        for manifest,expected in (('vortex-packer/crux.toml',2),('vortex-common/crux.toml',3)):
            with open(self.root/manifest,'a') as stream: stream.write('\n# edited\n')
            edit()
            self.assertEqual(resolutions(),expected,manifest)
        lock=uri(self.root/'vortex-packer/crux.lock')
        client.notify('workspace/didChangeWatchedFiles',{'changes':[{'uri':lock,'type':2}]})
        self.assertEqual(errors(client.diagnostics(main,version)),[],'a lock change restales')
        self.assertEqual(resolutions(),4)
        # Malformed or over max_watched_changes: everything restales; unusable entries are skipped.
        for changes in (5,[{'uri':lock,'type':2}]*10001):
            with self.subTest(changes=str(changes)[:40]):
                client.notify('workspace/didChangeWatchedFiles',{'changes':changes})
                client.diagnostics(main,version)
        client.notify('workspace/didChangeWatchedFiles',{'changes':[{'uri':5},7,{'uri':'http://x/y.cx'}]})
        client.alive()
        self.assertEqual(client.stop(),0)

    def test_context_cache_sees_entry_changes_without_watchers(self):
        # D239: resolution also reads which default entry exists (src/main.cx over src/lib.cx);
        # the cache stamps that, and didSave (the fallback for clients without watchers) forgets it.
        self.write('crux.toml','[package]\nname = "demo"\nversion = "0.1.0"\n')
        lib=self.write('src/lib.cx','module lib;\npub fn value(): i32 { return 1; }\n')
        text=lib.read_text()
        client=self.client(options={'crux':{'testing':True}})
        client.open(lib,text)
        self.assertEqual(errors(client.diagnostics(lib,1)),[])
        resolutions=lambda: client.result('crux/stats',{})['project_resolutions']
        self.assertEqual(resolutions(),1)
        self.change(client,lib,2,text+'\n')
        client.diagnostics(lib,2)
        self.assertEqual(resolutions(),1,'an edit reuses the resolved graph')
        # The default entry moves to src/main.cx: the stamp sees the new file, no event needed.
        self.write('src/main.cx','module main;\nfn main(): i32 { return 0; }\n')
        self.change(client,lib,3,text+'\n\n')
        client.diagnostics(lib,3)
        self.assertEqual(resolutions(),2,'a created default entry re-resolves')
        # Editing the entry on disk is not what resolution reads: no new resolution from the stamp.
        self.write('src/main.cx','module main;\nfn main(): i32 { return 1; }\n')
        self.change(client,lib,4,text+'\n\n\n')
        client.diagnostics(lib,4)
        self.assertEqual(resolutions(),2,'entry contents stay out of the stamp')
        # didSave forgets every cached context.
        client.notify('textDocument/didSave',{'textDocument':{'uri':uri(lib)}})
        client.diagnostics(lib,4)
        self.assertEqual(resolutions(),3,'a save resolves again')
        self.assertEqual(client.stop(),0)

    def test_watched_source_change_restales_its_importers(self):
        util=self.write('util.cx',self.UTIL_TEXT)
        main=self.write('main.cx','module main;\nimport util;\nfn main(): i32 { return util::value(); }\n')
        other=self.write('other.cx','module other;\nfn main(): i32 { return 0; }\n')
        client=self.client(options={'crux':{'testing':True}})
        client.open(main,main.read_text())
        client.open(other,other.read_text())
        self.assertEqual(errors(client.diagnostics(main,1)),[])
        client.diagnostics(other,1)
        base=client.result('crux/stats',{})
        util.write_text('module util;\npub fn other(): i32 { return 1; }\n')
        client.notify('workspace/didChangeWatchedFiles',{'changes':[{'uri':uri(util),'type':2}]})
        self.assertTrue(errors(client.diagnostics(main,1)),'main reads the changed util')
        stats=client.result('crux/stats',{})
        self.assertEqual(stats['finished_analyses']-base['finished_analyses'],1,'other does not import util')
        self.assertEqual(client.stop(),0)

    def test_watched_source_change_keeps_project_contexts(self):
        # D239: a `.cx` change restales its importers only; resolution never reads source
        # contents, so the cached package graph stays. A manifest change still re-resolves.
        examples=Path(__file__).resolve().parent.parent/'examples'/'packages'
        for name in ('vortex-common','vortex-packer'):
            shutil.copytree(examples/name,self.root/name,ignore=shutil.ignore_patterns('.crux'))
        main=self.root/'vortex-packer/src/main.cx'
        client=self.client(options={'crux':{'testing':True}})
        client.open(main,main.read_text())
        self.assertEqual(errors(client.diagnostics(main,1)),[])
        resolutions=lambda: client.result('crux/stats',{})['project_resolutions']
        self.assertEqual(resolutions(),1)
        source=next(p for p in (self.root/'vortex-common').rglob('*.cx'))
        client.notify('workspace/didChangeWatchedFiles',{'changes':[{'uri':uri(source),'type':2}]})
        self.assertEqual(errors(client.diagnostics(main,1)),[],'the importer re-analyzes')
        self.assertEqual(resolutions(),1,'a source change keeps the resolved graph')
        manifest=uri(self.root/'vortex-common/crux.toml')
        client.notify('workspace/didChangeWatchedFiles',{'changes':[{'uri':uri(source),'type':2},
                                                                    {'uri':manifest,'type':2}]})
        client.diagnostics(main,1)
        self.assertEqual(resolutions(),2,'a manifest in the batch forgets the contexts')
        self.assertEqual(client.stop(),0)

    def test_own_edit_preempts_a_background_job_of_another_document(self):
        # D240: an edit of document X cancels a running background analysis of an unrelated
        # document Y at once (as a request on X would); Y stays stale and runs again after X.
        self.write('util.cx',self.UTIL_TEXT)
        main=self.write('main.cx',self.long_text())
        other_text='module other;\nfn main(): i32 { return 0; }\n'
        other=self.write('other.cx',other_text)
        client=self.stalled(options={'crux':{'testing':True}})
        client.open(main,main.read_text())
        client.open(other,other_text)
        self.assertEqual(errors(client.diagnostics(main,1)),[])
        client.diagnostics(other,1)
        base=client.result('crux/stats',{})
        # A manifest-like change restales every document in the background (main first).
        client.notify('workspace/didChangeWatchedFiles',
                      {'changes':[{'uri':uri(self.root/'crux.toml'),'type':1}]})
        self.wait_stats(client,lambda s: s['analyzing'] and s['analyses_started']==base['analyses_started']+1)
        self.change(client,other,2,other_text.replace('return 0;','return 1;'))
        client.diagnostics(other,2)
        mid=client.result('crux/stats',{})
        self.assertEqual(mid['cancelled_analyses']-base['cancelled_analyses'],1,
                         'the edit preempted main without waiting for its stall')
        self.assertEqual(errors(client.diagnostics(main,1)),[],'main runs again and republishes')
        self.assertEqual(client.stop(),0)

    def test_watchers_are_registered_when_the_client_supports_it(self):
        client=self.raw_client()
        client.result('initialize',{'processId':None,'rootUri':None,'capabilities':{
            'workspace':{'didChangeWatchedFiles':{'dynamicRegistration':True}}}})
        client.notify('initialized',{})
        request=client.wait(lambda m: m.get('method')=='client/registerCapability')
        registration=request['params']['registrations'][0]
        self.assertEqual(registration['method'],'workspace/didChangeWatchedFiles')
        self.assertEqual([w['globPattern'] for w in registration['registerOptions']['watchers']],
                         ['**/*.cx','**/clynx.toml','**/clynx.lock','**/crux.toml','**/crux.lock','**/docs/manual/13-diagnostics.md'])
        client.send({'jsonrpc':'2.0','id':request['id'],'result':None})
        client.alive()
        plain=self.client()
        plain.alive()
        self.assertNotIn('client/registerCapability',[m.get('method') for m in plain.seen])
        self.assertEqual(client.stop(),0)
        self.assertEqual(plain.stop(),0)

    # ----- workspace index: references, documentHighlight, workspace/symbol (R3c.3, D245-D249) -----
    def sites(self,locations):
        """References / highlights as a set of (file key, line, character, end character)."""
        return {(uri_key(l['uri']) if 'uri' in l else None,l['range']['start']['line'],
                 l['range']['start']['character'],l['range']['end']['character']) for l in locations or []}

    def at(self,path,text,needle,occurrence=0,delta=0):
        """(file key, line, character, end) of the `occurrence`th `needle` in `text`."""
        index=-1
        for _ in range(occurrence+1): index=text.index(needle,index+1)
        index+=delta
        start=position(text,index,False)
        name=needle[delta:] if delta else needle
        word=name.split('(')[0].split(';')[0].split(' ')[0].split(':')[0].split('.')[0]
        return (uri_key(uri(path)),start['line'],start['character'],start['character']+len(word))

    def references(self,client,path,text,needle,occurrence=0,declaration=True,delta=0):
        index=-1
        for _ in range(occurrence+1): index=text.index(needle,index+1)
        return client.result('textDocument/references',{
            'textDocument':{'uri':uri(path)},'position':position(text,index+delta,False),
            'context':{'includeDeclaration':declaration}})

    def packages(self):
        """app (main + helper) depends on the `shared` library under one workspace folder."""
        app=self.root/'app'; library=self.root/'shared'
        for path,kind in ((app,[]),(library,['--lib'])):
            subprocess.run([str(TOOL),'new',str(path),*kind],check=True,capture_output=True,timeout=60*SCALE)
        subprocess.run([str(TOOL),'add','shared','--path',str(library),'--manifest-path',
                        str(app/'crux.toml'),'--offline'],check=True,capture_output=True,timeout=60*SCALE)
        files={
            library/'src/lib.cx':'module lib;\n\npub fn answer(): i32 {\n    return helper();\n}\n'
                                 'fn helper(): i32 {\n    return 42;\n}\n',
            app/'src/helper.cx':'module helper;\nimport shared::answer as reply;\n\n'
                                'pub fn twice(): i32 {\n    return reply() * 2;\n}\n'
                                'fn helper(): i32 {\n    return 1;\n}\n',
            app/'src/main.cx':'module main;\nimport shared;\nimport helper;\n\n'
                              'fn main(): i32 {\n    return helper::twice() + shared::answer();\n}\n',
        }
        for path,text in files.items(): path.write_text(text)
        return app,library,files

    def test_references_cross_packages_with_alias_identities(self):
        app,library,files=self.packages()
        lib=library/'src/lib.cx'; helper=app/'src/helper.cx'; main=app/'src/main.cx'
        client=self.client(folders=[self.root],options={'crux':{'testing':True}})
        client.open(lib,files[lib])
        self.assertEqual(client.diagnostics(lib)['diagnostics'],[])
        # Only lib is open: its uses in app's modules come from the workspace index.
        got=self.sites(self.references(client,lib,files[lib],'answer'))
        expected={self.at(lib,files[lib],'answer'),
                  self.at(helper,files[helper],'answer'),            # the import path segment
                  self.at(helper,files[helper],'reply'),             # the alias binding
                  self.at(helper,files[helper],'reply',1),           # a use through the alias
                  self.at(main,files[main],'answer')}
        self.assertEqual(got,expected)
        without=self.sites(self.references(client,lib,files[lib],'answer',declaration=False))
        self.assertEqual(without,expected-{self.at(lib,files[lib],'answer')})
        # The same identity from a use site through the alias, in another package's document.
        client.open(helper,files[helper])
        self.assertEqual(client.diagnostics(helper)['diagnostics'],[])
        self.assertEqual(self.sites(self.references(client,helper,files[helper],'reply',1)),expected)
        # Privacy: the two private `helper` functions are distinct declarations.
        self.assertEqual(self.sites(self.references(client,lib,files[lib],'helper')),
                         {self.at(lib,files[lib],'helper'),self.at(lib,files[lib],'helper',1)})
        self.assertEqual(self.sites(self.references(client,helper,files[helper],'fn helper',delta=3)),
                         {self.at(helper,files[helper],'helper',1)})
        stats=client.result('crux/stats',{})
        self.assertGreaterEqual(stats['workspace_programs'],2,stats)
        self.assertTrue(stats['workspace_fresh'],stats)
        self.assertEqual(client.stop(),0)

    def test_module_name_off_its_path_warns_it_is_not_indexed(self):
        # D361: a standalone file the workspace index skips (module name vs path) says so.
        bad_text='module tools::util;\npub fn u() {}\nfn main() {}\n'
        bad=self.write('tools/helpers.cx',bad_text)
        good_text='module tools::kit;\nfn main() {}\n'
        good=self.write('tools/kit.cx',good_text)
        client=self.client(folders=[self.root])
        client.open(bad,bad_text)
        found=client.diagnostics(bad)['diagnostics']
        self.assertEqual([(d['code'],d['severity']) for d in found],[('workspace-index',2)],found)
        at=bad_text.index('util')
        self.assertEqual(found[0]['range'],{'start':position(bad_text,at,False),
                                            'end':position(bad_text,at+4,False)})
        client.open(good,good_text)
        self.assertEqual(client.diagnostics(good)['diagnostics'],[])
        # Outside every workspace folder the index never looks: no warning.
        other=self.client(folders=[self.root/'elsewhere'])
        other.open(bad,bad_text)
        self.assertEqual(other.diagnostics(bad)['diagnostics'],[])
        self.assertEqual(client.stop(),0)
        self.assertEqual(other.stop(),0)

    def test_workspace_indexes_a_local_module_named_like_a_dependency(self):
        # Bug carry R3c.3: app/src/shared.cx next to the `shared` dependency was resolved as the
        # dependency by the synthetic workspace import, so the local module was never indexed.
        app,library,files=self.packages()
        self.write('app/src/shared.cx','module shared;\npub fn local_only(): i32 { return 3; }\n')
        client=self.client(folders=[self.root],options={'crux':{'testing':True}})
        names=lambda query: {s['name'] for s in client.result('workspace/symbol',{'query':query})}
        self.assertEqual(names('local_only'),{'local_only'})
        self.assertEqual(names('answer'),{'answer'},'the dependency stays indexed too')
        self.assertEqual(client.stop(),0)

    def test_workspace_index_rereads_disk_on_save_and_close_without_watchers(self):
        # D246 debt: no watchers -> didSave of a file that is not open, and didClose of an open
        # file whose disk text differs from its last overlay, rebuild the index from disk.
        app,library,files=self.packages()
        extra=self.write('app/src/extra.cx','module extra;\npub fn first_name(): i32 { return 1; }\n')
        client=self.client(folders=[self.root],options={'crux':{'testing':True}})
        names=lambda query: {s['name'] for s in client.result('workspace/symbol',{'query':query})}
        self.assertEqual(names('first_name'),{'first_name'})
        self.write('app/src/extra.cx','module extra;\npub fn saved_name(): i32 { return 1; }\n')
        client.notify('textDocument/didSave',{'textDocument':{'uri':uri(extra)}})
        self.assertEqual(names('saved_name'),{'saved_name'})
        self.assertEqual(names('first_name'),set())
        overlay='module extra;\npub fn overlay_name(): i32 { return 1; }\n'
        client.open(extra,overlay)
        client.diagnostics(extra)
        self.assertEqual(names('overlay_name'),{'overlay_name'})
        self.write('app/src/extra.cx','module extra;\npub fn closed_name(): i32 { return 1; }\n')
        client.notify('textDocument/didClose',{'textDocument':{'uri':uri(extra)}})
        self.assertEqual(names('closed_name'),{'closed_name'})
        self.assertEqual(names('overlay_name'),set())
        self.assertEqual(client.stop(),0)

    def test_workspace_scan_never_follows_links_out_of_the_folder(self):
        # Security review 2 (R3c.8): a directory link (symlink; a junction on Windows, which
        # needs no privilege) under the folder must not pull outside files into the index, nor
        # make them rename targets.
        app,library,files=self.packages()
        outside=Path(tempfile.mkdtemp(prefix='crux-lsp-outside-'))
        self.addCleanup(shutil.rmtree,outside,True)
        (outside/'leak.cx').write_text('module leak;\npub fn answer_outside(): i32 { return 0; }\n')
        link=self.root/'linked'
        if os.name=='nt':
            subprocess.run(['cmd','/c','mklink','/J',str(link),str(outside)],check=True,
                           stdout=subprocess.DEVNULL)
        else:
            os.symlink(outside,link,target_is_directory=True)
        self.addCleanup(os.rmdir if os.name=='nt' else os.unlink,link) # runs before the rmtree
        self.assertTrue((link/'leak.cx').exists())
        client=self.client(folders=[self.root],options={'crux':{'testing':True}})
        names={s['name'] for s in client.result('workspace/symbol',{'query':'answer'})}
        self.assertIn('answer',names)
        self.assertNotIn('answer_outside',names)
        self.assertEqual(client.stop(),0)

    def test_workspace_symbols_match_rank_and_bound_the_query(self):
        app,library,files=self.packages()
        self.write('loose/tools.cx','module tools;\npub struct Answerer { value: i32; }\n'
                                    'pub enum Mode { Answering, Idle }\n')
        self.write('.hidden/secret.cx','module secret;\npub fn answer_hidden(): i32 { return 0; }\n')
        self.write('loose/broken.cx','module broken;\nfn answer_broken( {\n')
        client=self.client(folders=[self.root],options={'crux':{'testing':True}})
        result=client.result('workspace/symbol',{'query':'answer'})
        names=[(s['name'],s['containerName'],s['kind']) for s in result]
        # exact first, then prefix (by name), then substring; containers name the module.
        self.assertEqual(names[0],('answer','lib',12),names)
        self.assertEqual(names[1:3],[('Answerer','tools',23),('Answering','tools::Mode',22)],names)
        self.assertNotIn('answer_hidden',[n for n,_,_ in names])   # hidden directory
        self.assertNotIn('answer_broken',[n for n,_,_ in names])   # did not parse
        location=result[0]['location']
        self.assertEqual(uri_key(location['uri']),uri_key(uri(library/'src/lib.cx')))
        self.assertEqual(location['range']['start'],{'line':2,'character':7})
        helpers=client.result('workspace/symbol',{'query':'HELPER'})
        self.assertEqual(sorted((s['name'],s['containerName']) for s in helpers),
                         [('helper','helper'),('helper','lib')])
        self.assertEqual([s['name'] for s in client.result('workspace/symbol',{'query':'twc'})],['twice'])
        for bad in ({'query':'x'*257},{'query':3},{}):
            response=client.request('workspace/symbol',bad)
            self.assertEqual(response['error']['code'],-32602,response)
        self.assertEqual(client.result('workspace/symbol',{'query':'y'*256}),[])
        # A new file on disk joins the index after the watched-file event.
        added=self.write('loose/extra.cx','module extra;\npub fn answer_extra(): i32 { return 0; }\n')
        client.notify('workspace/didChangeWatchedFiles',{'changes':[{'uri':uri(added),'type':1}]})
        self.assertIn('answer_extra',[s['name'] for s in client.result('workspace/symbol',{'query':'answer'})])
        self.assertEqual(client.stop(),0)

    def test_workspace_symbols_are_capped(self):
        self.write('many.cx','module many;\n'+''.join(f'fn f{i}(): i32 {{ return {i}; }}\n' for i in range(1100)))
        client=self.client(folders=[self.root],options={'crux':{'testing':True}})
        result=client.result('workspace/symbol',{'query':'f'})
        self.assertEqual(len(result),1000)
        self.assertEqual(result[0]['name'],'f0')
        note=client.wait(lambda m: m.get('method')=='window/showMessage')
        self.assertIn('1100 results, showing the first 1000',note['params']['message'])
        self.assertEqual(client.result('crux/stats',{})['truncated_responses'],1)
        self.assertEqual(client.stop(),0)

    def test_references_are_capped(self):
        count=100001
        text='module many;\nfn f(): i32 { return 0; }\nfn main(): i32 {\n'+'    f();\n'*count+'    return 0;\n}\n'
        path=self.write('many.cx',text)
        client=self.client(options={'crux':{'testing':True}})   # no folders: the document alone
        client.open(path,text)
        client.diagnostics(path)
        result=self.references(client,path,text,'fn f',delta=3)
        self.assertEqual(len(result),100000)
        note=client.wait(lambda m: m.get('method')=='window/showMessage')
        self.assertIn(f'{count+1} results, showing the first 100000',note['params']['message'])
        self.assertEqual(client.result('crux/stats',{})['truncated_responses'],1)
        self.assertEqual(client.stop(),0)

    def test_document_highlight_is_the_documents_own_sites(self):
        util=self.write('util.cx','module util;\npub fn value(): i32 { return 1; }\n')
        text='module main;\nimport util::value as v;\n\nfn main(): i32 {\n    let value = v();\n'\
             '    return value + v();\n}\n'
        path=self.write('main.cx',text)
        client=self.client(folders=[self.root])
        client.open(path,text)
        self.assertEqual(client.diagnostics(path)['diagnostics'],[])
        def highlight(needle,occurrence=0):
            index=-1
            for _ in range(occurrence+1): index=text.index(needle,index+1)
            return {(None,*k[1:]) for k in self.sites(client.result('textDocument/documentHighlight',{
                'textDocument':{'uri':uri(path)},'position':position(text,index,False)}))}
        strip=lambda keys: {(None,*k[1:]) for k in keys}
        # `v` names util's `value`: its import segment, the alias and both calls; never the local.
        self.assertEqual(highlight('v()'),strip({self.at(path,text,'value'),self.at(path,text,'v;'),
                                                 self.at(path,text,'v()'),self.at(path,text,'v()',1)}))
        self.assertEqual(highlight('value ='),strip({self.at(path,text,'value ='),
                                                     self.at(path,text,'value +')}))
        self.assertEqual(highlight('return value'),set())   # a keyword
        self.assertNotIn(uri_key(uri(util)),{k[0] for k in self.sites(client.result('textDocument/documentHighlight',{
            'textDocument':{'uri':uri(path)},'position':position(text,text.index('v()'),False)}))})
        self.assertEqual(client.stop(),0)

    def test_references_never_answer_from_another_version(self):
        # D246: the index serves only the open versions it read; an edit shifting util's
        # declaration makes the next request rebuild (a held background build is cancelled).
        util_text='module util;\npub fn value(): i32 { return 1; }\n'
        util=self.write('util.cx',util_text)
        text='module main;\nimport util;\n\nfn main(): i32 {\n    return util::value() + util::value();\n}\n'
        path=self.write('main.cx',text)
        client=self.client(env={'CRUX_INTERNAL_ANALYSIS_STALL':'__crux_workspace__.cx:1500'},
                           folders=[self.root],options={'crux':{'testing':True}})
        client.open(util,util_text)
        client.diagnostics(util)
        first=self.sites(self.references(client,util,util_text,'value'))
        self.assertEqual(first,{self.at(util,util_text,'value'),self.at(path,text,'value'),
                                self.at(path,text,'value',1)})
        shifted='module util;\n\n\n// moved\npub fn value(): i32 { return 1; }\n'
        self.change(client,util,2,shifted)
        client.diagnostics(util,2)
        # The background rebuild starts after the debounce and is held; the next edit cancels it.
        self.wait_stats(client,lambda s: s['analyzing'] and not s['workspace_fresh'])
        shifted_again='module util;\n\n\n\n// moved\npub fn value(): i32 { return 1; }\n'
        self.change(client,util,3,shifted_again)
        got=self.sites(self.references(client,util,shifted_again,'value'))
        self.assertEqual(got,{self.at(util,shifted_again,'value'),self.at(path,text,'value'),
                              self.at(path,text,'value',1)})
        stats=client.result('crux/stats',{})
        self.assertGreaterEqual(stats['cancelled_workspace_builds'],1,stats)
        self.assertTrue(stats['workspace_fresh'],stats)
        self.assertEqual(client.stop(),0)

    def test_workspace_folders_null_indexes_nothing(self):
        # Bug carry R3c.3: `workspaceFolders: null` (no folder open) fell back to rootUri.
        self.write('a/alpha.cx','module alpha;\npub fn alpha_value(): i32 { return 1; }\n')
        none=self.client(options={'crux':{'testing':True}},
                         extra={'workspaceFolders':None,'rootUri':uri(self.root/'a')})
        self.assertEqual(none.result('workspace/symbol',{'query':'alpha'}),[])
        legacy=self.client(options={'crux':{'testing':True}},extra={'rootUri':uri(self.root/'a')})
        self.assertEqual([s['name'] for s in legacy.result('workspace/symbol',{'query':'alpha'})],
                         ['alpha_value'],'absent workspaceFolders still falls back to rootUri')
        self.assertEqual(none.stop(),0)
        self.assertEqual(legacy.stop(),0)

    def test_workspace_folders_come_and_go(self):
        self.write('a/alpha.cx','module alpha;\npub fn alpha_value(): i32 { return 1; }\n')
        many=[self.root/f'f{i}' for i in range(70)]
        for folder in many: folder.mkdir()
        client=self.client(folders=many,options={'crux':{'testing':True}})
        note=client.wait(lambda m: m.get('method')=='window/showMessage')
        self.assertIn('first 64 workspace folders; 6 more',note['params']['message'])
        self.assertEqual(client.result('workspace/symbol',{'query':'alpha'}),[])
        client.notify('workspace/didChangeWorkspaceFolders',{'event':{
            'added':[{'uri':uri(self.root/'a'),'name':'a'}],'removed':[{'uri':uri(many[0]),'name':'f0'}]}})
        self.assertEqual([s['name'] for s in client.result('workspace/symbol',{'query':'alpha'})],['alpha_value'])
        client.notify('workspace/didChangeWorkspaceFolders',{'event':{
            'added':[],'removed':[{'uri':uri(self.root/'a'),'name':'a'}]}})
        self.assertEqual(client.result('workspace/symbol',{'query':'alpha'}),[])
        plain=self.client()
        self.assertEqual(plain.result('workspace/symbol',{'query':'alpha'}),[])
        self.assertEqual(client.stop(),0)
        self.assertEqual(plain.stop(),0)

    # ----- rename (R3c.4, D214, D250) -----
    def rename(self,client,path,text,needle,name,occurrence=0,delta=0,method='textDocument/rename'):
        index=-1
        for _ in range(occurrence+1): index=text.index(needle,index+1)
        params={'textDocument':{'uri':uri(path)},'position':position(text,index+delta,False)}
        if method=='textDocument/rename': params['newName']=name
        return client.request(method,params)

    def test_navigation_through_pub_import_facade(self):
        # R5.3d: a re-exported name resolves to the defining declaration for definition, hover
        # and rename (the facade holds no copy).
        util=self.write('util.cx','module util;\npub fn value(): i32 { return 1; }\n')
        self.write('facade.cx','module facade;\npub import util::value;\n')
        text='module main;\nimport facade::value;\nfn main(): i32 { return value(); }\n'
        main=self.write('main.cx',text)
        client=self.client(folders=[self.root])
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        at=position(text,text.index('value()'),False)
        definition=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},'position':at})
        self.assertEqual(uri_key(definition['uri']),uri_key(uri(util)))
        self.assertEqual(definition['range']['start'],{'line':1,'character':7})
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(main)},'position':at})
        self.assertIn('fn value',json.dumps(hover))
        changes=self.edits(self.rename(client,main,text,'value()','amount'))
        self.assertEqual(set(changes),{uri_key(uri(self.root/name)) for name in ('util.cx','facade.cx','main.cx')},changes)
        self.assertEqual(client.stop(),0)

    def edits(self,response):
        """documentChanges as {file key: (version, {(line, character, end character)}, new texts)}."""
        assert 'error' not in response,response
        result={}
        for change in response['result']['documentChanges']:
            key=uri_key(change['textDocument']['uri'])
            result[key]=(change['textDocument']['version'],
                         {(e['range']['start']['line'],e['range']['start']['character'],
                           e['range']['end']['character']) for e in change['edits']},
                         {e['newText'] for e in change['edits']})
        return result

    def refused(self,response,why):
        self.assertEqual(response.get('error',{}).get('code'),-32803,response)
        self.assertIn(why,response['error']['message'])

    def test_rename_cross_module_alias_and_collisions(self):
        app,library,files=self.packages()
        lib=library/'src/lib.cx'; helper=app/'src/helper.cx'; main=app/'src/main.cx'
        client=self.client(folders=[self.root])
        client.open(lib,files[lib],version=7)
        self.assertEqual(client.diagnostics(lib)['diagnostics'],[])
        prepared=self.rename(client,lib,files[lib],'answer',None,method='textDocument/prepareRename')
        self.assertEqual(prepared['result']['placeholder'],'answer')
        self.assertEqual(prepared['result']['range']['start'],{'line':2,'character':7})
        # Every site spelled `answer`: the declaration, the import segment and the qualified call;
        # the alias `reply` keeps its spelling. The open document carries its version.
        site=lambda path,needle,occurrence=0: self.at(path,files[path],needle,occurrence)[1:]
        got=self.edits(self.rename(client,lib,files[lib],'answer','reckon'))
        self.assertEqual(got,{uri_key(uri(lib)):(7,{site(lib,'answer')},{'reckon'}),
                              uri_key(uri(helper)):(None,{site(helper,'answer')},{'reckon'}),
                              uri_key(uri(main)):(None,{site(main,'answer')},{'reckon'})})
        # Collisions in an affected file: lib's private `helper`, helper.cx's `twice`.
        self.refused(self.rename(client,lib,files[lib],'answer','helper'),"'helper' already names")
        self.refused(self.rename(client,lib,files[lib],'answer','twice'),"'twice' already names")
        # Through the alias: only the binding and its uses in this module.
        client.open(helper,files[helper])
        self.assertEqual(client.diagnostics(helper)['diagnostics'],[])
        got=self.edits(self.rename(client,helper,files[helper],'reply',"respond",occurrence=1))
        self.assertEqual(got,{uri_key(uri(helper)):(1,{site(helper,'reply'),site(helper,'reply',1)},{'respond'})})
        # Modules are files; keywords and non-identifiers are refused.
        client.open(main,files[main])
        self.assertEqual(client.diagnostics(main)['diagnostics'],[])
        self.refused(self.rename(client,main,files[main],'helper::',None,method='textDocument/prepareRename'),
                     'moving their file')
        self.refused(self.rename(client,helper,files[helper],'return',None,method='textDocument/prepareRename'),
                     'no symbol')
        for bad,why in (('while','keyword'),('2x','not an identifier'),('a-b','not an identifier'),
                        ('',"not an identifier"),('née','not an identifier')):
            with self.subTest(bad=bad):
                self.refused(self.rename(client,lib,files[lib],'answer',bad),why)
        too_long=self.rename(client,lib,files[lib],'answer','a'*257)
        self.assertEqual(too_long['error']['code'],-32602,too_long)
        self.assertIn('error',self.rename(client,lib,files[lib],'answer',None))   # newName missing
        self.assertEqual(client.stop(),0)

    def test_rename_to_a_name_only_qualified_elsewhere(self):
        # D374 (hardening-debt rename collision): main's `shared::answer` and helper's aliased
        # `import shared::answer as reply` resolve into lib, so renaming helper's `twice` to
        # `answer` captures nothing; an unaliased symbol import still binds `answer` -> refused.
        app,library,files=self.packages()
        helper=app/'src/helper.cx'; main=app/'src/main.cx'
        client=self.client(folders=[self.root])
        client.open(helper,files[helper])
        self.assertEqual(client.diagnostics(helper)['diagnostics'],[])
        site=lambda path,needle: self.at(path,files[path],needle)[1:]
        got=self.edits(self.rename(client,helper,files[helper],'twice','answer'))
        self.assertEqual(got,{uri_key(uri(helper)):(1,{site(helper,'twice')},{'answer'}),
                              uri_key(uri(main)):(None,{site(main,'twice')},{'answer'})})
        bare=files[helper].replace('import shared::answer as reply;','import shared::answer;').replace('reply() * 2','2')
        self.assertEqual(self.recheck(client,helper,bare,2),[])
        self.refused(self.rename(client,helper,bare,'twice','answer'),"'answer' already names")
        # Batch 17 review BUG: a word just before `import` (a comment line, a block comment on
        # the same line) must not hide the symbol import -> still refused.
        version=3
        # Batch 19 review BUG: a `/*` inside a line comment (`// src/*.cx`) opens no block comment.
        # c-debt-batch5 (batch4 "rename hang"): the version steps before the assert, so one failed
        # subtest no longer resends its version (didChange ignored as not newer) and stalls every
        # later wait for TIMEOUT; recheck refuses a stale version at once.
        for above in ('// helpers\n','/* uses shared */ ','// src/*.cx\n'):
            with self.subTest(above=above):
                text=bare.replace('import shared::answer;',above+'import shared::answer;')
                version+=1
                self.assertEqual(self.recheck(client,helper,text,version),[])
                self.refused(self.rename(client,helper,text,'twice','answer'),"'answer' already names")
        # The batch4 probe: a const above the import (E0003) answers the rename promptly.
        # c-debt-batch5 nit BUG (D-C111): asserting the edit ranges showed only helper's
        # declaration edited (main's call kept `twice`): the errored document drops its
        # cross-file uses from the index, so the rename refuses instead of a partial edit.
        text=bare.replace('import shared::answer;','const k: i32 = 1;\nimport shared::answer;')
        version+=1
        self.assertEqual([d['code'] for d in self.recheck(client,helper,text,version)],['E0003'])
        self.refused(self.rename(client,helper,text,'twice','answer'),'has errors that hide its uses')
        # c-debt-batch2 (C batch 18 row): a block comment between path segments still reads as
        # the symbol import. Old: `import shared /*x*/ ::answer;` counted as qualified -> applied.
        # c-debt-batch3: a line comment holding `*/` (old: read as a block-comment end -> applied).
        for spelled in ('import shared /*x*/ ::answer;','import shared:: /* y */ answer;',
                        'import shared // see a */\n::answer;','import shared:: // c\nanswer;'):
            with self.subTest(spelled=spelled):
                text=bare.replace('import shared::answer;',spelled)
                version+=1
                self.assertEqual(self.recheck(client,helper,text,version),[])
                self.refused(self.rename(client,helper,text,'twice','answer'),"'answer' already names")
        # Batch 18 review: a comment ending in the word `import` right before a qualified path
        # (`// see import\nshared::answer()`) is no symbol import -> the rename still applies.
        version+=1
        self.assertEqual(self.recheck(client,helper,files[helper],version),[])
        commented=files[main].replace(' + shared::answer()',' +\n        // see import\n        shared::answer()')
        client.open(main,commented)
        self.assertEqual(errors(client.diagnostics(main)),[])
        got=self.rename(client,helper,files[helper],'twice','answer')
        self.assertNotIn('error',got)
        self.assertEqual(set(self.edits(got)),{uri_key(uri(helper)),uri_key(uri(main))})
        # is1-c3 (c-debt-batch3 nit): one shared scanner skips char literals, so `'"'` opens no
        # text that hides the block comment in `shared:: /* x */ answer()`. Old: the site read
        # as unqualified -> refused.
        quoted=files[main].replace('    return helper::twice() + shared::answer();',
                                   "    var q = '\"';\n    return helper::twice() + shared:: /* x */ answer();")
        quoted=quoted.replace("var q = '\"';\n    ","var q = '\"'; ")
        self.assertEqual(self.recheck(client,main,quoted,2),[])
        got=self.rename(client,helper,files[helper],'twice','answer')
        self.assertNotIn('error',got)
        self.assertEqual(client.stop(),0)

    def test_rename_refuses_only_for_files_the_index_lost(self):
        # c-fmt-newline fix round 1 (D-C111): only a file whose load failed (E0003 misplaced
        # import) drops its uses from the workspace index. An unrelated checking error keeps the
        # rename working; a caller with the load error refuses it instead of editing a subset.
        app,library,files=self.packages()
        helper=app/'src/helper.cx'; main=app/'src/main.cx'
        site=lambda path,needle: self.at(path,files[path],needle)[1:]
        client=self.client(folders=[self.root])
        client.open(helper,files[helper])
        self.assertEqual(client.diagnostics(helper)['diagnostics'],[])
        broken=files[helper]+'\nfn broken(): i32 {\n    return true;\n}\n'
        self.assertTrue(self.recheck(client,helper,broken,2))
        got=self.edits(self.rename(client,helper,broken,'twice','double'))
        self.assertEqual(set(got),{uri_key(uri(helper)),uri_key(uri(main))})
        self.assertEqual(got[uri_key(uri(main))][1:],({site(main,'twice')},{'double'}))
        # The errored file is the caller, not the file the rename starts from.
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(helper),'version':3},
                                                'contentChanges':[{'text':files[helper]}]})
        self.assertEqual(errors(client.diagnostics(helper,3)),[])
        caller=files[main].replace('import shared;','const k: i32 = 1;\nimport shared;')
        client.open(main,caller)
        self.assertIn('E0003',[d['code'] for d in errors(client.diagnostics(main))])
        self.refused(self.rename(client,helper,files[helper],'twice','double'),
                     'has errors that hide its uses')
        self.assertEqual(client.stop(),0)

    def test_rename_each_member_kind_edits_its_declaration(self):
        # Bug carry R3c.4: alias detection compares the use spelling with the declaration span's
        # text, so every kind's declaration span must be the name bytes (fields, variants,
        # methods, consts), or a rename turns into an alias rename of one file.
        library_text=('module shapes::geometry;\n\npub const limit: i32 = 7;\n\n'
                      'pub struct Holder {\n    pub width: i32;\n}\n\n'
                      'pub fn Holder.area(self: &Holder): i32 {\n    return self.width;\n}\n')
        library=self.write('shapes/geometry.cx',library_text)
        text=('module main;\nimport shapes::geometry as geo;\n\n'
              'enum Kind {\n    small,\n    large,\n}\n\n'
              'fn pick(kind: Kind): i32 {\n    return match kind {\n        .small => 0,\n'
              '        .large => 1,\n    };\n}\n\n'
              'fn main(): i32 {\n    let b = geo::Holder { width: geo::limit };\n'
              '    return b.width + b.area() + pick(Kind.large);\n}\n')
        main=self.write('main.cx',text)
        client=self.client(folders=[self.root])
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        site=lambda path,source,needle,occurrence=0: self.at(path,source,needle,occurrence)[1:]
        lib_key=uri_key(uri(library)); main_key=uri_key(uri(main))
        cases=(('width',1,{lib_key:{site(library,library_text,'width'),site(library,library_text,'width',1)},
                           main_key:{site(main,text,'width'),site(main,text,'width',1)}}),
               ('limit',0,{lib_key:{site(library,library_text,'limit')},main_key:{site(main,text,'limit')}}),
               ('area',0,{lib_key:{site(library,library_text,'area')},main_key:{site(main,text,'area')}}),
               ('large',2,{main_key:{site(main,text,'large'),site(main,text,'large',1),
                                     site(main,text,'large',2)}}))
        for needle,occurrence,expected in cases:
            with self.subTest(kind=needle):
                got=self.edits(self.rename(client,main,text,needle,'renamed',occurrence=occurrence))
                self.assertEqual({key:value[1] for key,value in got.items()},expected)
        self.assertEqual(client.stop(),0)

    def test_rename_local_scope_uses_the_documents_own_module(self):
        # Bug carry R3c.4: the local's item bounds came from units[0] and only fn / struct / enum
        # starts, so `const LIMIT` after twice() was inside twice's item and its `BASE` use read
        # as a collision for renaming twice's local `a` to `BASE`.
        app,library,files=self.packages()
        helper=app/'src/helper.cx'
        text=('module helper;\nimport shared::answer as reply;\n\nconst BASE: i32 = 2;\n'
              'pub fn twice(): i32 {\n    let a = 1;\n    return reply() * 2 + a;\n}\n'
              'const LIMIT: i32 = BASE;\n'
              'fn helper(): i32 {\n    let b = 1;\n    return 1 + b + LIMIT;\n}\n')
        helper.write_text(text)
        client=self.client(folders=[self.root])
        client.open(helper,text)
        self.assertEqual(client.diagnostics(helper)['diagnostics'],[])
        for name in ('b','BASE'):
            got=self.edits(self.rename(client,helper,text,'let a',name,delta=4))
            self.assertEqual(got,{uri_key(uri(helper)):(1,{self.at(helper,text,'let a',delta=4)[1:],
                                                          self.at(helper,text,'+ a',delta=2)[1:]},{name})})
        self.refused(self.rename(client,helper,text,'let a','reply',delta=4),"'reply' already names")
        self.assertEqual(client.stop(),0)

    def test_rename_locals_respect_shadowing(self):
        text=('module main;\n\nfn other(): i32 {\n    let y = 2;\n    return y;\n}\n\n'
              'fn main(): i32 {\n    let x = 1;\n    let z = 3;\n    return x + z + other();\n}\n')
        path=self.write('main.cx',text)
        client=self.client(folders=[self.root])
        client.open(path,text)
        self.assertEqual(client.diagnostics(path)['diagnostics'],[])
        site=lambda needle,occurrence=0: self.at(path,text,needle,occurrence)[1:]
        # `y` lives in another function: no collision.
        got=self.edits(self.rename(client,path,text,'x =','y'))
        self.assertEqual(got,{uri_key(uri(path)):(1,{site('x ='),site('x +')},{'y'})})
        self.refused(self.rename(client,path,text,'x =','z'),"'z' already names")        # a sibling local
        self.refused(self.rename(client,path,text,'x =','other'),"'other' already names")  # captures a call
        self.refused(self.rename(client,path,text,'fn other',"x",delta=3),"'x' already names")  # shadowed by a local
        self.assertEqual(self.edits(self.rename(client,path,text,'fn other','helper',delta=3)),
                         {uri_key(uri(path)):(1,{site('other'),site('other',1)},{'helper'})})
        self.assertEqual(client.stop(),0)

    def test_rename_uses_open_versions_and_stays_in_the_folders(self):
        app,library,files=self.packages()
        main=app/'src/main.cx'
        # Only app is a folder: `shared` (a path dependency) is outside it.
        client=self.client(folders=[app])
        client.open(main,files[main])
        self.assertEqual(client.diagnostics(main)['diagnostics'],[])
        self.refused(self.rename(client,main,files[main],'answer','reckon'),'outside the workspace folders')
        # An unsaved edit: the rename reads version 2's text and says so.
        edited=files[main].replace('fn main(): i32 {','fn main(): i32 {\n    let n = helper::twice();')
        self.change(client,main,2,edited)
        got=self.edits(self.rename(client,main,edited,'twice','double'))
        helper=app/'src/helper.cx'
        self.assertEqual(got,{uri_key(uri(main)):(2,{self.at(main,edited,'twice')[1:],
                                                     self.at(main,edited,'twice',1)[1:]},{'double'}),
                              uri_key(uri(helper)):(None,{self.at(helper,files[helper],'twice')[1:]},{'double'})})
        self.assertEqual(client.stop(),0)

    def test_rename_refuses_an_edit_site_outside_the_folders(self):
        # The declaration (shared/src/extra.cx) is open, so editable, but the library entry
        # lib.cx (unopened, outside the only folder `app`) holds a use: refused whole.
        app,library,files=self.packages()
        extra=library/'src/extra.cx'
        extra_text='module extra;\n\npub fn more(): i32 {\n    return 1;\n}\n'
        extra.write_text(extra_text)
        lib=library/'src/lib.cx'
        lib.write_text('module lib;\nimport extra;\n\npub fn answer(): i32 {\n    return extra::more();\n}\n')
        client=self.client(folders=[app])
        client.open(extra,extra_text)
        self.assertEqual(client.diagnostics(extra)['diagnostics'],[])
        response=self.rename(client,extra,extra_text,'more','plenty')
        self.refused(response,'outside the workspace folders')
        self.assertIn('lib.cx',response['error']['message'])
        self.assertNotIn('declared outside',response['error']['message'])
        self.assertEqual(client.stop(),0)

    def test_rename_refuses_builtin_type_names(self):
        app,library,files=self.packages()
        lib=library/'src/lib.cx'
        client=self.client(folders=[self.root])
        client.open(lib,files[lib])
        self.assertEqual(client.diagnostics(lib)['diagnostics'],[])
        for name in ('i32','u8','bool','void','char','usize','f64'):
            with self.subTest(name=name):
                self.refused(self.rename(client,lib,files[lib],'answer',name),'builtin type name')
        # Not builtins: a near spelling and a prefix still rename.
        for name in ('i128x','u8s','boolean'):
            with self.subTest(name=name):
                self.assertIn('documentChanges',self.rename(client,lib,files[lib],'answer',name)['result'])
        # The cursor on a builtin type (`i32`) is no symbol: no rename range, no edit.
        prepared=self.rename(client,lib,files[lib],'i32',None,method='textDocument/prepareRename')
        self.assertIsNone(prepared.get('result'),prepared)
        renamed=self.rename(client,lib,files[lib],'i32','whole')
        self.assertIsNone(renamed.get('result'),renamed)
        self.assertEqual(client.stop(),0)

    def test_initialize_extra_capabilities_keep_document_changes(self):
        # Test-helper guard: extra capabilities merge into the defaults instead of replacing them.
        self.assertEqual(merged({'workspace':{'workspaceEdit':{'documentChanges':True}}},
                                {'workspace':{'symbol':{}},'textDocument':{}}),
                         {'workspace':{'workspaceEdit':{'documentChanges':True},'symbol':{}},'textDocument':{}})
        app,library,files=self.packages()
        lib=library/'src/lib.cx'
        supports={'textDocument':{'publishDiagnostics':{'codeDescriptionSupport':True}}}
        client=self.client(folders=[self.root],extra={'capabilities':supports})
        client.open(lib,files[lib])
        self.assertEqual(client.diagnostics(lib)['diagnostics'],[])
        self.assertIn('documentChanges',self.rename(client,lib,files[lib],'answer','reckon')['result'])
        self.assertEqual(client.stop(),0)

    def test_rename_answers_changes_without_document_changes_support(self):
        app,library,files=self.packages()
        lib=library/'src/lib.cx'; helper=app/'src/helper.cx'; main=app/'src/main.cx'
        client=self.client(folders=[self.root],document_changes=False)
        client.open(lib,files[lib],version=7)
        self.assertEqual(client.diagnostics(lib)['diagnostics'],[])
        response=self.rename(client,lib,files[lib],'answer','reckon')
        self.assertNotIn('documentChanges',response['result'])
        site=lambda path,needle: self.at(path,files[path],needle)[1:]
        got={uri_key(u):({(e['range']['start']['line'],e['range']['start']['character'],
                            e['range']['end']['character']) for e in edits},{e['newText'] for e in edits})
             for u,edits in response['result']['changes'].items()}
        self.assertEqual(got,{uri_key(uri(lib)):({site(lib,'answer')},{'reckon'}),
                              uri_key(uri(helper)):({site(helper,'answer')},{'reckon'}),
                              uri_key(uri(main)):({site(main,'answer')},{'reckon'})})
        # Same name: an empty edit in the same shape.
        self.assertEqual(self.rename(client,lib,files[lib],'answer','answer')['result'],{'changes':{}})
        self.assertEqual(client.stop(),0)

    @unittest.skipUnless(os.environ.get("CRUX_SLOW_TESTS"),"slow: its own ctest (lsp-rename-cap)")
    def test_rename_over_the_edit_cap_is_refused_whole(self):
        # bounds.hpp max_rename_edits (100000): the declaration + cap uses = cap + 1 sites
        # (~8 s Debug, ~1.1 MiB doc -> full tier).
        cap=bound('max_rename_edits')
        per_line=10; lines_per_fn=100
        fns=-(-cap//(per_line*lines_per_fn))
        line='    x = '+' + '.join(['f()']*per_line)+';\n'
        uses=fns*lines_per_fn*per_line
        self.assertGreaterEqual(uses,cap)
        body=''.join(f'fn g{i}(): i32 {{\n    var x = 0;\n{line*lines_per_fn}    return x;\n}}\n' for i in range(fns))
        text='module main;\n\nfn f(): i32 {\n    return 1;\n}\n'+body
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        response=self.rename(client,main,text,'f(',name='h')
        self.refused(response,f'{uses+1} edits exceed the limit of {cap}')
        self.assertEqual(client.stop(),0)

    # ----- semantic tokens (R3c.5, D220, D251) -----
    def decoded(self,client,text,data):
        """A semantic token stream as (line, character, text, type, [modifiers])."""
        legend=client.capabilities['semanticTokensProvider']['legend']
        lines=text.split('\n')
        out=[];line=0;char=0
        for i in range(0,len(data),5):
            dl,dc,length,kind,bits=data[i:i+5]
            line+=dl; char=dc if dl else char+dc
            word=lines[line][char:char+length]
            out.append((line,char,word,legend['tokenTypes'][kind],
                        [m for b,m in enumerate(legend['tokenModifiers']) if bits>>b&1]))
        return out

    def test_semantic_tokens_cover_the_prefix_of_a_target_annotated_import(self):
        # The import span starts at its `@target(...)` annotation: the prefix scan starts at
        # the `import` keyword, not the span start.
        self.write('shapes/geometry.cx',self.FEATURE_LIBRARY)
        text='module main;\n@target::os("linux") import shapes::geometry;\nfn main() {}\n'
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        client.diagnostics(main)
        full=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})
        got=[(line,word,kind) for line,_,word,kind,_ in self.decoded(client,text,full['data'])]
        self.assertIn((1,'shapes','namespace'),got)
        # c-debt-batch2 (D372 row): a comment holding `import`, or one between segments, is
        # no token. Old: the prefix scan started after the commented `import` -> no namespace.
        for spelled in ('import /* import */ shapes::geometry;','import shapes /*x*/ ::geometry;'):
            with self.subTest(spelled=spelled):
                other=f'module main;\n{spelled}\nfn main() {{}}\n'
                second=self.write('other.cx',other)
                client.open(second,other)
                client.diagnostics(second)
                full=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(second)}})
                got=[(line,word,kind) for line,_,word,kind,_ in self.decoded(client,other,full['data'])]
                self.assertIn((1,'shapes','namespace'),got)
                client.notify('textDocument/didClose',{'textDocument':{'uri':uri(second)}})
        self.assertEqual(client.stop(),0)

    def test_wrapping_operators_tokens_hover_completion(self):
        # c-debt-batch9 (R1d.4 row): `+%` / `-%` / `*%` and `+%=` leave operand tokens, hover
        # and completion intact; the operators themselves get no token / hover.
        text=('module main;\n\nfn main(): i32 {\n    var a: u8 = 250;\n    let b: u8 = 9;\n'
              '    a +%= b;\n    let c = a +% b -% b *% b;\n    return c as i32;\n}\n')
        main=self.write('wrap.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        full=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})
        tokens=self.decoded(client,text,full['data'])
        self.assertFalse([w for _,_,w,_,_ in tokens if '%' in w],tokens)
        lines=text.split('\n')
        for needle in ('    a +%= b;','    let c = a +% b -% b *% b;'):
            row=lines.index(needle)
            got=[(c,w) for l,c,w,_,_ in tokens if l==row]
            expected=[(i,needle[i]) for i in range(len(needle)) if needle[i] in 'abc' and needle[i-1]==' '
                      and (i+1==len(needle) or needle[i+1] in ' ;')]
            self.assertEqual(got,expected,needle)
        self.assertIn('u8',self.hover_at(client,main,text,'b -%',inside=0)['contents']['value'])
        self.assertIsNone(self.hover_at(client,main,text,'+% b'))
        at=text.index('a +% b')+5
        got=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                      'position':position(text,at,False)})
        self.assertTrue({'a','b'}<={i['label'] for i in got['items']})
        self.assertEqual(client.stop(),0)

    def test_semantic_tokens_full_golden(self):
        self.write('shapes/geometry.cx',self.FEATURE_LIBRARY)
        text=self.FEATURE_MAIN
        main=self.write('main.cx',text)
        client=self.client()
        provider=client.capabilities['semanticTokensProvider']
        self.assertEqual(provider['legend']['tokenModifiers'],
                         ['declaration','readonly','defaultLibrary','mutable','public'])
        self.assertEqual((provider['range'],provider['full']),(True,{'delta':True}))
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        full=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})
        self.assertIn('resultId',full)
        got=[(word,kind,mods) for _,_,word,kind,mods in self.decoded(client,text,full['data'])]
        self.maxDiff=None
        self.assertEqual(got,[
            # Imports: every module prefix, the last path segment and the alias (D369).
            ('shapes','namespace',[]),('geometry','namespace',[]),
            ('Holder','struct',['public']),('Crate','struct',['public']),
            ('shapes','namespace',[]),('geometry','namespace',[]),('geo','namespace',[]),
            ('local_limit','variable',['declaration','readonly']),('i32','type',['defaultLibrary']),
            ('Point','struct',['declaration']),('x','property',['declaration']),
            ('i32','type',['defaultLibrary']),
            # D369: the receiver type of `fn Point.sum`; builtin types are defaultLibrary.
            ('Point','struct',[]),('sum','method',['declaration']),
            ('self','variable',['declaration']),('Point','struct',[]),('i32','type',['defaultLibrary']),
            ('self','variable',[]),('x','property',[]),
            ('Kind','enum',['declaration']),('small','enumMember',['declaration']),
            ('large','enumMember',['declaration']),('i32','type',['defaultLibrary']),
            ('measure','function',['declaration']),('item','variable',['declaration']),
            ('Crate','struct',['public']),('count','variable',['declaration']),
            ('i32','type',['defaultLibrary']),('i32','type',['defaultLibrary']),
            ('item','variable',[]),('width','property',['public']),('count','variable',[]),
            ('local_limit','variable',['readonly']),('geo','namespace',[]),
            ('limit','variable',['readonly','public']),
            ('pick','function',['declaration']),('kind','variable',['declaration']),
            ('Kind','enum',[]),('i32','type',['defaultLibrary']),('kind','variable',[]),
            ('small','enumMember',[]),('large','enumMember',[]),
            ('size','variable',['declaration']),('size','variable',[]),
            ('main','function',['declaration']),('i32','type',['defaultLibrary']),
            ('pt','variable',['declaration']),('Point','struct',[]),('x','property',[]),
            ('k','variable',['declaration']),('Kind','enum',[]),('large','enumMember',[]),
            ('c','variable',['declaration']),('Crate','struct',['public']),('width','property',['public']),
            ('pt','variable',[]),('sum','method',[]),('measure','function',[]),('c','variable',[]),
            ('pick','function',[]),('k','variable',[]),
        ])
        # A range answers only the tokens inside it, with no resultId (D251).
        start=text.index('fn measure'); end=text.index('fn pick')
        ranged=client.result('textDocument/semanticTokens/range',{'textDocument':{'uri':uri(main)},
            'range':{'start':position(text,start,False),'end':position(text,end,False)}})
        self.assertNotIn('resultId',ranged)
        self.assertEqual([w for _,_,w,_,_ in self.decoded(client,text,ranged['data'])],
                         ['measure','item','Crate','count','i32','i32','item','width','count','local_limit','geo','limit'])
        bad=client.request('textDocument/semanticTokens/range',{'textDocument':{'uri':uri(main)},
                                                                'range':{'start':{'line':-1,'character':0}}})
        self.assertEqual(bad['error']['code'],-32602)
        self.assertEqual(client.stop(),0)

    def test_semantic_tokens_delta_matches_full_after_an_edit(self):
        text='module main;\n\nfn add(a: i32, b: i32): i32 {\n    var total = a;\n    total = total + b;\n'\
             '    return total;\n}\n\nfn main(): i32 {\n    return add(1, 2);\n}\n'
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        doc={'textDocument':{'uri':uri(main)}}
        first=client.result('textDocument/semanticTokens/full',doc)
        self.assertIn(('total','variable',['declaration','mutable']),
                      [(w,k,m) for _,_,w,k,m in self.decoded(client,text,first['data'])])
        edited=text.replace('    return add(1, 2);','    let x = add(1, 2);\n    return x + add(x, 3);')
        self.change(client,main,2,edited)
        self.assertEqual(errors(client.diagnostics(main,2)),[])
        delta=client.result('textDocument/semanticTokens/full/delta',{**doc,'previousResultId':first['resultId']})
        self.assertIn('edits',delta)
        self.assertNotEqual(delta['resultId'],first['resultId'])
        data=list(first['data'])
        for edit in sorted(delta['edits'],key=lambda e:-e['start']):
            data[edit['start']:edit['start']+edit['deleteCount']]=edit.get('data',[])
        again=client.result('textDocument/semanticTokens/full',doc)
        self.assertEqual(data,again['data'])
        # Unchanged text: an empty delta against the latest id; an unknown or older id -> full.
        same=client.result('textDocument/semanticTokens/full/delta',{**doc,'previousResultId':again['resultId']})
        self.assertEqual(same['edits'],[])
        stale=client.result('textDocument/semanticTokens/full/delta',{**doc,'previousResultId':first['resultId']})
        self.assertEqual(stale['data'],again['data'])
        self.assertEqual(client.stop(),0)

    def test_semantic_tokens_delta_matches_full_over_random_edits(self):
        # R3c.5 debt: seeded edits (insert / delete statements, comments, functions) -> the
        # previous stream with each delta applied equals the full stream of the same version.
        import random
        rng=random.Random(1405)
        head='module main;\n\nfn add(a: i32, b: i32): i32 {\n    return a + b;\n}\n\n'
        body=['    var total = add(1, 2);\n']
        extra=[] # extra top-level functions
        def render():
            return head+''.join(extra)+'fn main(): i32 {\n'+''.join(body)+'    return total;\n}\n'
        text=render()
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        doc={'textDocument':{'uri':uri(main)}}
        last=client.result('textDocument/semanticTokens/full',doc)
        counter=0
        for version in range(2,26):
            counter+=1
            op=rng.randrange(4)
            if op==0 or len(body)<2:
                body.insert(rng.randrange(1,len(body)+1),f'    let v{counter} = add({counter}, total);\n')
            elif op==1:
                body.pop(rng.randrange(1,len(body)))
            elif op==2:
                body.insert(rng.randrange(1,len(body)+1),f'    // note {counter}\n    total = total + add(total, {counter});\n')
            else:
                extra.insert(rng.randrange(len(extra)+1),f'fn f{counter}(x: i32): i32 {{\n    return add(x, x);\n}}\n\n')
            text=render()
            with self.subTest(version=version,op=op):
                self.change(client,main,version,text)
                self.assertEqual(errors(client.diagnostics(main,version)),[])
                delta=client.result('textDocument/semanticTokens/full/delta',{**doc,'previousResultId':last['resultId']})
                data=list(last['data'])
                for edit in sorted(delta['edits'],key=lambda e:-e['start']):
                    data[edit['start']:edit['start']+edit['deleteCount']]=edit.get('data',[])
                last=client.result('textDocument/semanticTokens/full',doc)
                self.assertEqual(data,last['data'])
        self.assertEqual(client.stop(),0)

    def test_semantic_tokens_count_multibyte_text_before_a_token(self):
        # R3c.5 review nit: a token after a 2-byte and an astral (2 UTF-16 units, 4 bytes) char
        # on its line sits at the encoding's units, in utf-16 (default) and utf-8.
        text=('module main;\n\nfn main(): i32 {\n    let s = 1; /* é\U0001F600 */ let total = s;\n'
              '    /* é\U0001F600 */ return total;\n}\n')
        main=self.write('main.cx',text)
        for encoding in ('utf-16','utf-8'):
            with self.subTest(encoding=encoding):
                client=self.client(encodings=[encoding])
                client.open(main,text)
                self.assertEqual(errors(client.diagnostics(main)),[])
                data=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})['data']
                spans=[];line=0;char=0
                for i in range(0,len(data),5):
                    line+=data[i]; char=data[i+1] if data[i] else char+data[i+1]
                    spans.append((line,char,data[i+2]))
                utf8=encoding=='utf-8'
                want=[]
                for needle,length in (('main()',4),('i32',3),('s = 1',1),('total =',5),('= s;',1),('total;',5)):
                    at=text.index(needle)+(2 if needle=='= s;' else 0)
                    p=position(text,at,utf8)
                    want.append((p['line'],p['character'],length))
                self.assertEqual(spans,want)
                self.assertEqual(client.stop(),0)

    def semantic_cap_case(self,functions,cap):
        # ~310 identifier references per generated fn -> the first `cap` in document order,
        # counted + announced once per response; None = the real bounds.hpp cap.
        body='    var x = a;\n'+'    x = x + a;\n'*100+'    return x;\n'
        text='module main;\n\n'+''.join(f'fn g{i}(a: i32): i32 {{\n{body}}}\n' for i in range(functions))
        main=self.write('main.cx',text)
        crux={'testing':True} if cap is None else {'testing':True,'semanticTokenCap':cap}
        client=self.client(options={'crux':crux})
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        expected=bound('max_semantic_tokens') if cap is None else cap
        full=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})
        self.assertEqual(len(full['data']),5*expected)
        last_line=sum(full['data'][0::5])
        self.assertLess(last_line,text.count('\n')-100,'cut before the end of the document')
        notice=client.wait(lambda m: m.get('method')=='window/showMessage')
        self.assertIn(f'cut at {expected} ',notice['params']['message'])
        self.assertEqual(client.result('crux/stats',{})['truncated_responses'],1)
        # A range past the cut still answers: the cap counts tokens inside the range only.
        tail={'start':{'line':last_line+10,'character':0},'end':{'line':last_line+20,'character':0}}
        ranged=client.result('textDocument/semanticTokens/range',{'textDocument':{'uri':uri(main)},'range':tail})
        self.assertGreater(len(ranged['data']),0)
        # D368: a repeated cut of the same version counts but announces nothing new.
        client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})
        self.assertEqual(client.result('crux/stats',{})['truncated_responses'],2)
        notices=[m for m in client.seen if m.get('method')=='window/showMessage']
        self.assertEqual(notices,[]) # the first one was taken by wait() above
        self.assertEqual(client.stop(),0)

    def test_semantic_tokens_cut_at_the_cap(self):
        # bounds.hpp max_semantic_tokens (200000), lowered to 2000 by the test-only
        # crux.semanticTokenCap (D343: the 1 MiB doc took ~10 s Debug); the real cap runs in
        # test_semantic_tokens_cut_at_the_real_cap (full tier).
        self.semantic_cap_case(14,2000)

    @unittest.skipUnless(os.environ.get("CRUX_SLOW_TESTS"),"slow: its own ctest (lsp-semantic-cap)")
    def test_semantic_tokens_cut_at_the_real_cap(self):
        # C bench 7 review carry: the unlowered 200000 path once (~1 MiB doc, ~215000 references).
        self.semantic_cap_case(700,None)

    # ----- inlay hints (R3c.5 slice 2, D221, D252) -----
    HINT_MAIN=('module main;\n\nstruct Inventory {\n    selected: i32;\n}\n\n'
               'fn Inventory.item(self: &Inventory): &i32 {\n    return &self.selected;\n}\n\n'
               'fn add(left: i32, right: i32): i32 {\n    return left + right;\n}\n\n'
               'fn choose(first: &i32, second: &i32): &i32 from second {\n    return second;\n}\n\n'
               'fn keep(value: &i32, count: i32): &i32 {\n    return value;\n}\n\n'
               'fn main(): i32 {\n    let inventory = Inventory { selected: 40 };\n'
               '    let right = 2;\n    var total: i32 = add(1, right);\n'
               '    let r = keep(inventory.item(), add(total, 3));\n'
               '    return *choose(&total, r) + total;\n}\n')

    def hints(self,client,path,text,start=0,end=None):
        end=len(text) if end is None else end
        got=client.result('textDocument/inlayHint',{'textDocument':{'uri':uri(path)},
            'range':{'start':position(text,start,False),'end':position(text,end,False)}})
        lines=text.split('\n')
        out=[]
        for hint in got:
            p=hint['position']
            offset=sum(len(l)+1 for l in lines[:p['line']])+p['character']
            # (label, kind, the text right after the hint, padding)
            out.append((hint['label'],hint['kind'],text[offset:offset+6],
                        hint.get('paddingLeft',False),hint.get('paddingRight',False)))
        return out

    def test_inlay_hints_types_parameters_and_borrow_sources(self):
        text=self.HINT_MAIN
        main=self.write('main.cx',text)
        client=self.client()
        self.assertEqual(client.capabilities['inlayHintProvider'],{'resolveProvider':False})
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        self.assertEqual(self.hints(client,main,text),[
            # `keep` left `from` implied: the checker picked its one borrowed input. A receiver
            # source (`Inventory.item`) is the obvious default and shows nothing (D252).
            ('from value',1,' {\n   ',True,False),
            (': main::Inventory',1,' = Inv',False,False),
            (': i32',1,' = 2;\n',False,False),
            # `add(1, right)`: `right` is the parameter's own name -> no hint; `total` is typed.
            ('left:',2,'1, rig',False,True),
            (': &i32',1,' = kee',False,False),
            # The receiver is not an argument; nested calls get their own hints.
            ('value:',2,'invent',False,True),('count:',2,'add(to',False,True),
            ('left:',2,'total,',False,True),('right:',2,'3));\n ',False,True),
            ('first:',2,'&total',False,True),('second:',2,'r) + t',False,True),
        ])
        # A range answers only the hints inside it; a bad range is InvalidParams.
        start=text.index('    let r ='); end=text.index('    return *choose')
        self.assertEqual([h[0] for h in self.hints(client,main,text,start,end)],
                         [': &i32','value:','count:','left:','right:'])
        # Bug carry R3c.5b: a range holding the arguments but not the callee name still hints.
        start=text.index('total, 3')
        self.assertEqual([h[0] for h in self.hints(client,main,text,start,start+8)],['left:','right:'])
        bad=client.request('textDocument/inlayHint',{'textDocument':{'uri':uri(main)},
                                                     'range':{'start':{'line':-1,'character':0}}})
        self.assertEqual(bad['error']['code'],-32602)
        self.assertEqual(client.stop(),0)

    def test_inlay_hints_multibyte_line_positions(self):
        # c-debt-batch8 (R3c.5b row "no multibyte case"): an astral char + `é` before the call on
        # its line -> hint positions in UTF-16 units (default encoding), labels unchanged.
        text=('module main;\n\nfn add(left: i32, right: i32): i32 {\n    return left + right;\n}\n\n'
              'fn main(): i32 {\n    let s = "\U0001F600é"; let v = add(1, 2);\n'
              '    return v;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        got=client.result('textDocument/inlayHint',{'textDocument':{'uri':uri(main)},
            'range':{'start':position(text,0,False),'end':position(text,len(text),False)}})
        by_label={h['label']:h['position'] for h in got}
        self.assertEqual(by_label.get('left:'),position(text,text.index('1, 2'),False),got)
        self.assertEqual(by_label.get('right:'),position(text,text.index('2);'),False),got)
        self.assertEqual(by_label.get(': i32'),position(text,text.index(' = add'),False),got)
        self.assertEqual(client.stop(),0)

    def test_vg_g4_caller_inlay_hint(self):
        text=(
            'module main;\n'
            'import std::source as source;\n'
            'import std::string::StringView;\n'
            'struct Cmds { tag: i32; }\n'
            'fn Cmds.emit(self: &Self, name: StringView, at: source::Caller): u32 {\n'
            '    return at.line();\n'
            '}\n'
            'fn main(): i32 {\n'
            '    let h = source::here();\n'
            '    let c = Cmds { tag: 1 };\n'
            '    let _line = c.emit("door");\n'
            '    let _explicit = c.emit("gate", h);\n'
            '    return 0;\n'
            '}\n'
        )
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        got=client.result('textDocument/inlayHint',{'textDocument':{'uri':uri(main)},
            'range':{'start':position(text,0,False),'end':position(text,len(text),False)}})
        labels={h['label']:h['position'] for h in got}
        self.assertEqual(labels.get('at: main.cx:9'),position(text,text.index('here()') + 5,False),got)
        self.assertEqual(labels.get(', at: main.cx:11'),position(text,text.index('"door")') + 6,False),got)
        self.assertNotIn(', at: main.cx:12',labels,got)
        self.assertEqual(client.stop(),0)

    def test_inlay_hints_cut_at_the_cap(self):
        # c-debt-batch8 (R3c.5b row): max_inlay_hints (5000) cut untested. 1700 lines of
        # `let vN = add(1, 2);` = 5100 hints (type + 2 parameter names) -> first 5000 in document
        # order + one warning naming the cap.
        body=''.join(f'    let v{i} = add(1, 2);\n' for i in range(1700))
        text=('module main;\n\nfn add(left: i32, right: i32): i32 {\n    return left + right;\n}\n\n'
              'fn main(): i32 {\n'+body+'    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        got=client.result('textDocument/inlayHint',{'textDocument':{'uri':uri(main)},
            'range':{'start':position(text,0,False),'end':position(text,len(text),False)}})
        self.assertEqual(len(got),5000)
        last=text.index('    let v1666 = ')
        # 1666 full lines (4998 hints), then line 1666's type + `left:`.
        self.assertEqual(got[-1]['label'],'left:')
        self.assertEqual(got[-1]['position']['line'],position(text,last,False)['line'])
        message=client.wait(lambda m: m.get('method')=='window/showMessage')
        self.assertIn('inlay hints cut at 5000',message['params']['message'])
        self.assertEqual(client.stop(),0)

    def test_inlay_hints_range_visits_only_nearby_references(self):
        # D367: a range near the end looks at the references ending inside it plus the calls
        # whose arguments reach into it, not every reference before the range end.
        body=''.join(f'    var v{i}: i32 = add({i}, {i});\n' for i in range(300))
        text=('module main;\n\nfn add(left: i32, right: i32): i32 {\n    return left + right;\n}\n\n'
              'fn main(): i32 {\n'+body+'    return add(\n        1,\n        2);\n}\n')
        main=self.write('main.cx',text)
        client=self.client(options={'crux':{'testing':True}})
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        visited=lambda: client.result('crux/stats',{})['hint_references']
        before=visited()
        start=text.index('        2);')
        # The callee `add(` sits on the line above the range: its argument still gets a label.
        self.assertEqual([h[0] for h in self.hints(client,main,text,start)],['right:'])
        self.assertLessEqual(visited()-before,4)
        before=visited()
        self.assertEqual(len(self.hints(client,main,text)),2*301)
        self.assertGreaterEqual(visited()-before,600)
        self.assertEqual(client.stop(),0)

    def test_inlay_hints_range_inside_nested_call_arguments(self):
        # D367 debt: a range starting inside the arguments of a call nested two levels deep
        # gets the hints of every argument that starts inside it, at each level.
        text=('module main;\n\nfn add(left: i32, right: i32): i32 {\n    return left + right;\n}\n\n'
              'fn main(): i32 {\n    return add(1, add(2, add(3, 4)));\n}\n')
        main=self.write('main.cx',text)
        client=self.client(options={'crux':{'inlayHints':{'bindingTypes':False}}})
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        labels=lambda needle: [(h[0],h[2][:1]) for h in self.hints(client,main,text,text.index(needle))]
        self.assertEqual(labels('3, 4'),[('left:','3'),('right:','4')])
        self.assertEqual(labels('2, add(3'),[('left:','2'),('right:','a'),('left:','3'),('right:','4')])
        self.assertEqual(labels('4)))'),[('right:','4')])
        self.assertEqual(client.stop(),0)

    def test_inlay_hints_label_the_receiver_of_a_type_qualified_call(self):
        # D362: `Inventory.pick(&inv, 2)` passes the receiver as its first argument, so it is
        # labelled; `inv.pick(2)` leaves it implied.
        text=('module main;\n\nstruct Inventory {\n    selected: i32;\n}\n\n'
              'fn Inventory.pick(self: &Inventory, slot: i32): i32 {\n    return self.selected + slot;\n}\n\n'
              'fn main(): i32 {\n    let inv = Inventory { selected: 40 };\n'
              '    return Inventory.pick(&inv, 2) + inv.pick(3);\n}\n')
        main=self.write('main.cx',text)
        client=self.client(options={'crux':{'inlayHints':{'bindingTypes':False}}})
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        self.assertEqual(self.hints(client,main,text),[
            ('self:',2,'&inv, ',False,True),('slot:',2,'2) + i',False,True),('slot:',2,'3);\n}\n',False,True)])
        self.assertEqual(client.stop(),0)

    def test_inlay_hint_refresh_only_for_a_client_that_supports_it(self):
        # R3c.5b review nit: a settings change asks for workspace/inlayHint/refresh only when the
        # client announced refreshSupport.
        for support in (True,False):
            with self.subTest(support=support):
                caps={'workspace':{'inlayHint':{'refreshSupport':support}}}
                client=self.client(extra={'capabilities':caps})
                client.notify('workspace/didChangeConfiguration',
                              {'settings':{'crux.inlayHints.bindingTypes':False}})
                client.alive()
                refreshes=[m for m in client.seen if m.get('method')=='workspace/inlayHint/refresh']
                self.assertEqual(len(refreshes),1 if support else 0)
                if support: self.assertIn('id',refreshes[0])
                self.assertEqual(client.stop(),0)

    def test_inlay_hint_settings_round_trip(self):
        text=self.HINT_MAIN
        main=self.write('main.cx',text)
        # VS Code declares the three switches the server reads (D221: all on by default).
        package=json.loads((Path(__file__).resolve().parents[1]/'editors/vscode/package.json').read_text())
        properties=package['contributes']['configuration']['properties']
        for key in ('bindingTypes','parameterNames','borrowSources','moves'):
            self.assertIs(properties['crux.inlayHints.'+key]['default'],True)
        # initializationOptions as the extensions send them: nested `crux.inlayHints`.
        client=self.client(options={'crux':{'inlayHints':{'parameterNames':False,'borrowSources':False}}})
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        self.assertEqual({h[1] for h in self.hints(client,main,text)},{1})
        self.assertNotIn('from value',[h[0] for h in self.hints(client,main,text)])
        # didChangeConfiguration: flat keys too; unnamed switches keep their value.
        client.notify('workspace/didChangeConfiguration',
                      {'settings':{'crux.inlayHints.bindingTypes':False,'crux.inlayHints.borrowSources':True}})
        self.assertEqual([h[0] for h in self.hints(client,main,text)],['from value'])
        client.notify('workspace/didChangeConfiguration',
                      {'settings':{'crux':{'inlayHints':{'parameterNames':True}}}})
        self.assertEqual(sum(h[1]==2 for h in self.hints(client,main,text)),7)
        self.assertEqual(client.stop(),0)

    # ----- ownership in the editor (R3d.6, D261, D282) -----
    OWNER_HEAD=('module main;\n\nstruct Item {\n    value: i32;\n}\n\nstruct Pair {\n    a: own Item;\n    b: own Item;\n}\n\n'
                'fn take(item: own Item): i32 {\n    return item.value;\n}\n\n')

    def raw_hints(self,client,path,text):
        return client.result('textDocument/inlayHint',{'textDocument':{'uri':uri(path)},
            'range':{'start':position(text,0,False),'end':position(text,len(text),False)}})

    def test_move_inlay_hints_and_setting(self):
        text=self.OWNER_HEAD+('fn main(): i32 {\n    let x = new Item { value: 3 };\n    let p = Pair { a: new Item { value: 1 }, b: new Item { value: 2 } };\n'
                              '    return take(move x) + take(move p.a);\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        moved=lambda: [h for h in self.raw_hints(client,main,text) if h['label']=='moved']
        got=moved()
        self.assertEqual(len(got),2)
        for hint in got:  # custom hint: no kind, padded, after the moved value
            self.assertNotIn('kind',hint)
            self.assertTrue(hint['paddingLeft'])
        lines=text.split('\n')
        line=[i for i,l in enumerate(lines) if 'return take(move x)' in l][0]
        self.assertEqual([(h['position']['line'],h['position']['character']) for h in got],
                         [(line,lines[line].index('x)')+1),(line,lines[line].index('p.a')+3)])
        self.assertIn('`x` moves here',got[0]['tooltip'])
        client.notify('workspace/didChangeConfiguration',{'settings':{'crux.inlayHints.moves':False}})
        self.assertEqual(moved(),[])
        client.notify('workspace/didChangeConfiguration',{'settings':{'crux':{'inlayHints':{'moves':True}}}})
        self.assertEqual(len(moved()),2)
        self.assertEqual(client.stop(),0)

    def test_hints_last_good_per_declaration(self):
        # D375: a syntax error skips the borrow check file-wide; `b`'s `moved` hint comes back
        # from the last good analysis at its shifted place, the broken `a`'s own is dropped.
        text=self.OWNER_HEAD+('fn a(): i32 {\n    let x = new Item { value: 1 };\n    return take(move x);\n}\n\n'
                              'fn b(): i32 {\n    let y = new Item { value: 2 };\n    return take(move y);\n}\n\n'
                              'fn main(): i32 {\n    return a() + b();\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        def hints(current):  # (offset, label) of every hint
            lines=current.split('\n')
            return [(sum(len(l)+1 for l in lines[:h['position']['line']])+h['position']['character'],h['label'])
                    for h in self.raw_hints(client,main,current)]
        after=lambda current,needle: current.index(needle)+len(needle)
        good=hints(text)
        self.assertEqual([o for o,l in good if l=='moved'],[after(text,'move x'),after(text,'move y')])
        broken=text.replace('    let x = new','    let half = Item.\n    let x = new')
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(main),'version':2},
                                                'contentChanges':[{'text':broken}]})
        self.assertTrue(errors(client.diagnostics(main,version=2)))
        got=hints(broken)
        self.assertEqual([o for o,l in got if l=='moved'],[after(broken,'move y')])
        # `b`'s binding hint stays too, shifted like its move.
        self.assertIn((after(broken,'let y'),': own main::Item'),got)
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(main),'version':3},
                                                'contentChanges':[{'text':text}]})
        self.assertEqual(errors(client.diagnostics(main,version=3)),[])
        self.assertEqual(hints(text),good)
        self.assertEqual(client.stop(),0)

    def last_good_client(self,text):
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        def hints(current):  # (offset, label) of every hint
            lines=current.split('\n')
            return [(sum(len(l)+1 for l in lines[:h['position']['line']])+h['position']['character'],h['label'])
                    for h in self.raw_hints(client,main,current)]
        def change(current,version):
            client.notify('textDocument/didChange',{'textDocument':{'uri':uri(main),'version':version},
                                                    'contentChanges':[{'text':current}]})
            return client.diagnostics(main,version=version)
        return client,hints,change

    def test_hints_last_good_keeps_fresh_parameter_labels(self):
        # C batch 19 (D375 carry): only borrow facts come from the memo. Renaming the callee's
        # parameter while `a` is broken relabels the unchanged caller `b` (`thing:`, not `item:`).
        text=self.OWNER_HEAD+('fn a(): i32 {\n    let x = new Item { value: 1 };\n    return take(move x);\n}\n\n'
                              'fn b(): i32 {\n    let y = new Item { value: 2 };\n    return take(move y);\n}\n\n'
                              'fn main(): i32 {\n    return a() + b();\n}\n')
        client,hints,change=self.last_good_client(text)
        after=lambda current,needle: current.index(needle)+len(needle)
        good=hints(text)
        self.assertIn((text.index('move y'),'item:'),good)
        broken=(text.replace('    let x = new','    let half = Item.\n    let x = new')
                .replace('fn take(item: own Item): i32 {\n    return item.value;',
                         'fn take(thing: own Item): i32 {\n    return thing.value;'))
        self.assertTrue(errors(change(broken,2)))
        got=hints(broken)
        self.assertIn((broken.index('move y'),'thing:'),got)
        self.assertNotIn((broken.index('move y'),'item:'),got)
        self.assertIn((after(broken,'move y'),'moved'),got)
        self.assertEqual(client.stop(),0)

    def test_hints_last_good_same_name_methods(self):
        # Memo keys carry the owner type: `A.use` and `B.use` keep their own `moved` hints.
        text=self.OWNER_HEAD+('struct A {\n    n: i32;\n}\n\nstruct B {\n    n: i32;\n}\n\n'
                              'fn A.use(self: &A): i32 {\n    let x = new Item { value: 1 };\n    return take(move x);\n}\n\n'
                              'fn B.use(self: &B): i32 {\n    let y = new Item { value: 2 };\n    return take(move y);\n}\n\n'
                              'fn broken(): i32 {\n    return 1;\n}\n\n'
                              'fn main(): i32 {\n    return broken();\n}\n')
        client,hints,change=self.last_good_client(text)
        after=lambda current,needle: current.index(needle)+len(needle)
        self.assertEqual([o for o,l in hints(text) if l=='moved'],[after(text,'move x'),after(text,'move y')])
        broken=text.replace('    return 1;','    let half = Item.\n    return 1;')
        self.assertTrue(errors(change(broken,2)))
        self.assertEqual([o for o,l in hints(broken) if l=='moved'],
                         [after(broken,'move x'),after(broken,'move y')])
        self.assertEqual(client.stop(),0)

    def test_loan_region_highlight(self):
        text=self.OWNER_HEAD+('fn main(): i32 {\n    var n: i32 = 1;\n    let r = &n;\n    let a = *r;\n    let b = *r;\n'
                              '    let w = &mut n;\n    *w = a + b;\n    return n;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        def highlight(needle,inside=0):
            index=text.index(needle)+inside
            got=client.result('textDocument/documentHighlight',{'textDocument':{'uri':uri(main)},
                                                                'position':position(text,index,False)})
            lines=text.split('\n')
            spelled=[]
            for item in got:
                r=item['range']; assert r['start']['line']==r['end']['line']
                spelled.append((lines[r['start']['line']][r['start']['character']:r['end']['character']],
                                item['kind'],r['start']['line']))
            return spelled
        first=text.split('\n').index('    let r = &n;')
        # Shared loan: the borrow and both later reads of `r` (kind Read = 2).
        self.assertEqual(highlight('&n;'),[('&n',2,first),('r',2,first+1),('r',2,first+2)])
        self.assertEqual(highlight('&n;',inside=0),highlight('&n;'))
        # The operand keeps the ordinary symbol highlight (kind Text = 1).
        self.assertEqual({h[1] for h in highlight('&n;',inside=1)},{1})
        # Exclusive loan: the `&mut` keyword anywhere in `&mut`; Write = 3.
        got=highlight('&mut n',inside=2)
        self.assertEqual(got[0],('&mut n',3,first+3))
        self.assertEqual({h[1] for h in got},{3})
        self.assertEqual(client.stop(),0)

    # ----- R3d.7 polish checklist (D268) -----
    POLISH=('module main;\n\nconst LIMIT: i32 = 4;\n\nstruct Point {\n    x: i32;\n    y: i32;\n}\n\n'
            'enum Shape {\n    Dot,\n    Line,\n}\n\n'
            'fn area(p: &Point, scale: i32): i32 {\n    return p.x * p.y * scale;\n}\n\n'
            'fn main(): i32 {\n    let origin = Point { x: 1, y: 2 };\n    var total: i32 = area(&origin, LIMIT);\n'
            '    let kind = Shape.Dot;\n    total = total + origin.x;\n    return total;\n}\n')
    KEYWORDS={'module','const','struct','enum','fn','return','let','var','i32','main'}

    def test_polish_hover_never_empty_on_a_name(self):
        text=self.POLISH
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        empty=[]
        for match in re.finditer(r'[A-Za-z_]\w*',text):
            if match.group() in self.KEYWORDS:
                continue
            got=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                    'position':position(text,match.start(),False)})
            if not got or not got.get('contents',{}).get('value','').strip():
                line=text.count('\n',0,match.start())+1
                empty.append(f'{match.group()}@{line}')
        self.assertEqual(empty,[])
        self.assertEqual(client.stop(),0)

    def test_polish_tokens_and_hints_hold_while_typing(self):
        # A half-typed statement in one function keeps the tokens / hints of the other declarations
        # (per-declaration recovery; hints inside the broken function itself drop until it parses:
        # hardening-debt.md LSP polish line).
        text=self.POLISH+'\nfn helper(): i32 {\n    return 0;\n}\n'
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        doc={'textDocument':{'uri':uri(path)}}
        def area_tokens(current):
            full=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(path)}})
            end=current.index('fn main')
            return [t[2:] for t in self.decoded(client,current,full['data']) if t[0]<current.count('\n',0,end)]
        def hints(current):
            got=client.result('textDocument/inlayHint',{**doc,'range':{'start':position(current,0,False),
                                                                     'end':position(current,len(current),False)}})
            return sorted(h['label'] if isinstance(h['label'],str) else ''.join(p['value'] for p in h['label'])
                          for h in got or [])
        before_tokens,before_hints=area_tokens(text),hints(text)
        self.assertTrue(before_tokens)
        self.assertTrue(before_hints)
        typing=text.replace('    return 0;\n','    let half = LIMIT.\n    return 0;\n')
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':2},
                                                'contentChanges':[{'text':typing}]})
        self.assertTrue(errors(client.diagnostics(path,version=2)))
        self.assertEqual(area_tokens(typing),before_tokens)
        self.assertEqual([h for h in hints(typing) if h in before_hints],before_hints)
        self.assertEqual(client.stop(),0)

    def test_polish_completion_first_item(self):
        # Common slots: a field after `.`, a local in an expression, a type after `:`.
        for fragment,first in (('let a = origin.|','x'),('let a = tot|','total'),('let a: Poi|','Point')):
            with self.subTest(fragment=fragment):
                body=fragment.replace('|','')
                text=self.POLISH.replace('    return total;\n','    '+body+'\n    return total;\n')
                path=self.write('main.cx',text)
                client=self.client()
                client.open(path,text)
                offset=text.index(body)+fragment.index('|')
                got=client.result('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                             'position':position(text,offset,False)})
                items=got['items'] if isinstance(got,dict) else got
                # Clients filter by the typed word, then order by sortText.
                typed=re.search(r'\w*$',fragment.split('|')[0]).group()
                items=[i for i in items if i.get('filterText',i['label']).startswith(typed)]
                ranked=sorted(items,key=lambda i:(i.get('sortText',i['label']),i['label']))
                self.assertEqual(ranked[0]['label'],first,[i['label'] for i in ranked[:5]])
                self.assertEqual(client.stop(),0)

    def test_polish_error_squiggle_is_narrow(self):
        for body,code,spelled in (('    let a: i32 = true;\n','E0102','true'),
                                  ('    let a = missing + 1;\n','E0100','missing')):
            with self.subTest(code=code):
                text=self.POLISH.replace('    return total;\n',body+'    return total;\n')
                path=self.write('main.cx',text)
                client=self.client()
                client.open(path,text)
                found=[d for d in errors(client.diagnostics(path)) if d['code']==code]
                self.assertEqual(len(found),1)
                r=found[0]['range']
                line=text.split('\n')[r['start']['line']]
                self.assertEqual(r['start']['line'],r['end']['line'])
                self.assertEqual(line[r['start']['character']:r['end']['character']],spelled)
                self.assertEqual(client.stop(),0)

    def test_loan_region_highlight_spaced_mut(self):
        # `& mut n`: the cursor on `mut` still names the exclusive loan (token span, not 4 chars).
        text=self.OWNER_HEAD+('fn main(): i32 {\n    var n: i32 = 1;\n    let w = & mut n;\n    *w = 2;\n    return n;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        index=text.index('& mut n')
        def kinds(at):
            got=client.result('textDocument/documentHighlight',{'textDocument':{'uri':uri(main)},
                                                                'position':position(text,at,False)})
            return {item['kind'] for item in got}
        self.assertEqual(kinds(index),{3})
        self.assertEqual(kinds(index+4),{3})   # the `t` of `mut`
        self.assertEqual(kinds(index+6),{1})   # the operand `n`: symbol highlight
        self.assertEqual(client.stop(),0)

    def test_moved_here_notes_reach_related_information(self):
        for body,note,needle in (
            ('    let x = new Item { value: 3 };\n    let c = take(move x);\n    return c + take(move x);\n','moved here','move x'),
            ('    let p = Pair { a: new Item { value: 1 }, b: new Item { value: 2 } };\n    let c = take(move p.a);\n'
             '    return c + take(move p.a);\n','field moved here','move p.a')):
            with self.subTest(note=note):
                text=self.OWNER_HEAD+'fn main(): i32 {\n'+body+'}\n'
                main=self.write('main.cx',text)
                client=self.client()
                client.open(main,text)
                found=errors(client.diagnostics(main))
                self.assertEqual([d['code'] for d in found],['E0201'])
                related=found[0]['relatedInformation']
                self.assertEqual([r['message'] for r in related],[note])
                at=related[0]['location']['range']['start']
                lines=text.split('\n')
                self.assertEqual(at['character'],lines[at['line']].index(needle))
                self.assertEqual(lines[at['line']].count(needle),1)
                self.assertEqual(client.stop(),0)

    # ----- code actions (R3c.6, D215, D253) -----
    def actions(self,client,path,text):
        """Quick fixes over the whole document: {title: documentChanges}."""
        got=client.result('textDocument/codeAction',{'textDocument':{'uri':uri(path)},
            'range':{'start':position(text,0,False),'end':position(text,len(text),False)},
            'context':{'diagnostics':[]}})
        for action in got: self.assertEqual(action['kind'],'quickfix')
        # A client-command fix (D278) has no edit: its command stands in.
        return {a['title']:a['edit']['documentChanges'] if 'edit' in a else a['command'] for a in got}

    def applied(self,text,change):
        """`text` with one documentChanges entry's edits applied (UTF-16 = ASCII here)."""
        lines=text.split('\n')
        offset=lambda p: sum(len(l)+1 for l in lines[:p['line']])+p['character']
        for edit in sorted(change['edits'],key=lambda e:offset(e['range']['start']),reverse=True):
            start=offset(edit['range']['start']); end=offset(edit['range']['end'])
            text=text[:start]+edit['newText']+text[end:]
        return text

    def test_code_action_edit_after_astral_char_on_its_line(self):
        # c-debt-batch8 (R3c.6 row "multibyte positions"): the E0102 `as` fix sits after a
        # U+1F600 literal on the same line -> its edit range is in UTF-16 units and lands on `n`.
        text=('module main;\n\nfn main(): i32 {\n    let n: i32 = 7;\n'
              '    let s = "\U0001F600"; let x: u8 = n;\n    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual([d.get('code') for d in errors(client.diagnostics(main))],['E0102'])
        change=self.actions(client,main,text)["Convert to u8 with 'as'"][0]
        lines=text.split('\n')
        def offset(p):
            line=lines[p['line']].encode('utf-16-le')[:2*p['character']].decode('utf-16-le')
            return sum(len(l)+1 for l in lines[:p['line']])+len(line)
        fixed=text
        for edit in sorted(change['edits'],key=lambda e:offset(e['range']['start']),reverse=True):
            fixed=fixed[:offset(edit['range']['start'])]+edit['newText']+fixed[offset(edit['range']['end']):]
        self.assertIn('    let s = "\U0001F600"; let x: u8 = n as u8;\n',fixed)
        self.assertEqual(client.stop(),0)

    def test_code_action_make_pub_refused_outside_roots_until_open(self):
        # c-debt-batch9 (R3c.6 row "refusal outside roots"): E0111 edits only a file inside the
        # workspace folders or open; here the folder is the library, helper.cx is neither.
        app,library,files=self.packages()
        helper=app/'src/helper.cx'; main=app/'src/main.cx'
        text=files[main].replace('helper::twice()','helper::helper()')
        main.write_text(text)
        client=self.client(folders=[library])
        client.open(main,text)
        self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0111'])
        self.assertEqual(self.actions(client,main,text),{})
        client.open(helper,files[helper],version=2)
        self.assertEqual(list(self.actions(client,main,text)),["Make 'helper' public"])
        self.assertEqual(client.stop(),0)

    def test_code_action_range_filters_diagnostics(self):
        # c-debt-batch9 (R3c.6 row "range filtering"): only diagnostics touching the request
        # range get fixes; a range on `take` gives its two actions, not `pick`'s.
        text=('module main;\n\nfn pick(first: &i32, second: &i32): &i32 {\n    return first;\n}\n\n'
              'fn take(left: &i32, right: &i32): &i32 {\n    return left;\n}\n\n'
              'fn main(): i32 {\n    return 0;\n}\n')
        main=self.write('ranged.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(len(client.diagnostics(main)['diagnostics']),2)
        def titles(start,end):
            got=client.result('textDocument/codeAction',{'textDocument':{'uri':uri(main)},
                'range':{'start':position(text,start,False),'end':position(text,end,False)},
                'context':{'diagnostics':[]}})
            return sorted(a['title'] for a in got)
        at=text.index('fn take')
        self.assertEqual(titles(at,at+7),["Return a borrow from 'left'","Return a borrow from 'right'"])
        at=text.index('fn main')
        self.assertEqual(titles(at,len(text)),[])
        self.assertEqual(len(titles(0,len(text))),4)
        self.assertEqual(client.stop(),0)

    def test_code_action_import_candidates_capped_at_20(self):
        # c-debt-batch9 (R3c.6 row "20-candidate cap", D253): 25 modules with a pub `answer`
        # -> 20 import actions, none preferred.
        project=self.root/'many'
        subprocess.run([str(TOOL),'new',str(project)],check=True,capture_output=True,timeout=60*SCALE)
        for i in range(25):
            (project/f'src/m{i:02}.cx').write_text(f'module m{i:02};\n\npub fn answer(): i32 {{\n    return {i};\n}}\n')
        main=project/'src/main.cx'
        text='module main;\n\nfn main(): i32 {\n    return answer();\n}\n'
        main.write_text(text)
        client=self.client(folders=[self.root])
        client.open(main,text)
        self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0100'])
        got=client.result('textDocument/codeAction',{'textDocument':{'uri':uri(main)},
            'range':{'start':position(text,0,False),'end':position(text,len(text),False)},
            'context':{'diagnostics':[]}})
        imports=[a for a in got if a['title'].startswith('Import ')]
        self.assertEqual(len(imports),20,[a['title'] for a in got])
        self.assertFalse(any(a.get('isPreferred') for a in imports))
        self.assertEqual(client.stop(),0)

    def test_doc_check_findings_publish_as_warnings(self):
        # D347: the open file's doc checks publish as warnings with their codes (E07xx too);
        # W0700 missing docs stays a CI lint; the imported module's doc problems stay its own.
        self.write('docs9/util.cx','module util;\n/// U.\n/// @bogus x\npub fn u() {}\n')
        text=('module main;\nimport util;\n/// F.\n/// @param y none\nfn f(x: i32): i32 { return x; }\n'
              'pub fn bare() {}\n/// G.\n/// @bogus z\nfn g() {}\nfn main() { util::u(); g(); let _r = f(1); }\n')
        main=self.write('docs9/main.cx',text)
        client=self.client()
        client.open(main,text)
        found=client.diagnostics(main,1)['diagnostics']
        self.assertEqual([(d['code'],d['severity']) for d in found],[('E0702',2),('W0707',2)],found)
        self.assertEqual(found[0]['message'],"@param 'y' names no parameter")
        at=text.index('@param y')
        self.assertEqual(found[0]['range']['start'],position(text,at,False))
        # Incremental recheck path: fixed tags clear the warnings.
        fixed=text.replace('/// @param y none','/// @param x some').replace('/// @bogus z\n','')
        self.change(client,main,2,fixed)
        self.assertEqual(client.diagnostics(main,2)['diagnostics'],[])
        # ...and a new bad tag brings a warning back (a recheck that never emits fails here).
        again=fixed.replace('/// G.\n','/// G.\n/// @bogus w\n')
        self.change(client,main,3,again)
        self.assertEqual([d['code'] for d in client.diagnostics(main,3)['diagnostics']],['W0707'])
        # A type error stops checking: no doc warnings beside it.
        broken=fixed.replace('fn main() { util::u(); g(); let _r = f(1); }','fn main() {\n    util::u();\n    let a: i32 = true;\n}')+'/// H.\n/// @bogus\nfn h() {}\n'
        self.change(client,main,4,broken)
        self.assertEqual([d['code'] for d in client.diagnostics(main,4)['diagnostics']],['E0102'])
        self.assertEqual(client.stop(),0)

    def test_doc_warning_code_description_and_hover_explain(self):
        # D348: a doc warning links its manual section and its range hovers the explain text.
        self.write('docsw/docs/manual/13-diagnostics.md','# stub\n')
        text='module main;\n/// G.\n/// @bogus z\nfn g() {}\nfn main() { g(); }\n'
        path=self.write('docsw/main.cx',text)
        supports={'textDocument':{'publishDiagnostics':{'codeDescriptionSupport':True}}}
        client=self.client(extra={'capabilities':supports})
        client.open(path,text)
        found=client.diagnostics(path)['diagnostics']
        self.assertEqual([d['code'] for d in found],['W0707'],found)
        self.assertTrue(found[0]['codeDescription']['href'].startswith(
            uri(self.root/'docsw'/'docs'/'manual')+'/'),found[0])
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                  'position':found[0]['range']['start']})
        self.assertIn('**W0707**: doc check: unknown doc tag',hover['contents']['value'])
        self.assertEqual(hover['range'],found[0]['range'])
        self.assertEqual(client.stop(),0)

    def recheck(self,client,path,text,version):
        # The server ignores a didChange that is not newer, so a reused version would wait out
        # TIMEOUT (c-debt-batch5: a failed subtest skipping `version+=1` cascaded > 120 s).
        sent=client.__dict__.setdefault('rechecked',{})
        assert version>sent.get(uri_key(uri(path)),0),f'recheck version {version} is not newer'
        sent[uri_key(uri(path))]=version
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':version},
                                                'contentChanges':[{'text':text}]})
        return errors(client.diagnostics(path,version))

    def test_code_action_fills_match_arms(self):
        enum='module main;\n\nenum Shape {\n    dot,\n    line { length: i32 },\n    square { side: i32 },\n}\n\n'
        cases=(('fn area(shape: Shape): i32 {\n    match shape {\n        .dot => { return 0; }\n    }\n'
                '    return 1;\n}\n\nfn main(): i32 {\n    return area(.dot);\n}\n',
                '        .line => {}\n        .square => {}'),
               ('fn area(shape: Shape): i32 {\n    return match shape {\n        .dot => 0,\n'
                '        .line { length } => length,\n    };\n}\n\nfn main(): i32 {\n    return area(.dot);\n}\n',
                '        .square => 0,'))
        for i,(body,added) in enumerate(cases):
            with self.subTest(case=i):
                text=enum+body
                main=self.write(f'm{i}/main.cx',text)
                client=self.client()
                self.assertEqual(client.capabilities['codeActionProvider'],{'codeActionKinds':['quickfix']})
                client.open(main,text)
                self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0310'])
                got=self.actions(client,main,text)
                title='Add the missing match arms' if i==0 else 'Add the missing match arm'
                self.assertEqual(list(got),[title])
                self.assertEqual(got[title][0]['textDocument']['version'],1)
                fixed=self.applied(text,got[title][0])
                self.assertIn(added,fixed)
                self.assertEqual(self.recheck(client,main,fixed,2),[])
                self.assertEqual(self.actions(client,main,fixed),{})
                self.assertEqual(client.stop(),0)

    def test_code_action_match_arms_discard_result_payloads(self):
        # c-debt-batch5 (R3c.6 row): a missing arm whose payload holds a Result binds and
        # discards it (old: `.got => {}` -> E0301 after apply); a value match offers nothing.
        enum=('module main;\n\nenum Fail {\n    bad,\n}\n\n'
              'enum Step {\n    idle,\n    got { r: Result<i32, Fail>, n: i32 },\n}\n\n')
        statement=('fn run(step: Step): i32 {\n    match step {\n        .idle => {}\n    }\n'
                   '    return 0;\n}\n\nfn main(): i32 {\n    return run(.idle);\n}\n')
        text=enum+statement
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0310'])
        got=self.actions(client,main,text)
        fixed=self.applied(text,got['Add the missing match arm'][0])
        self.assertIn('        .got { r } => { discard r; }',fixed)
        self.assertEqual(self.recheck(client,main,fixed,2),[])
        value=text.replace('    match step {\n        .idle => {}\n    }\n    return 0;',
                           '    return match step {\n        .idle => 0,\n    };')
        self.assertEqual([d['code'] for d in self.recheck(client,main,value,3)],['E0310'])
        self.assertEqual(self.actions(client,main,value),{})
        self.assertEqual(client.stop(),0)

    def test_code_action_removes_the_unreachable_match_arm(self):
        enum='module main;\n\nenum Shape {\n    dot,\n    line,\n}\n\n'
        cases=(('fn area(shape: Shape): i32 {\n    return match shape {\n        .dot => 0,\n'
                '        _ => 1,\n        .line => 2,\n    };\n}\n',
                '        .line => 2,\n'),                                   # after the catch-all
               ('fn area(shape: Shape): i32 {\n    match shape {\n        .dot => { return 0; }\n'
                '        .line => { return 1; },\n        .dot => { return 2; }\n    }\n    return 3;\n}\n',
                '        .dot => { return 2; }\n'),                         # duplicate block arm
               ('fn area(shape: Shape): i32 {\n    return match shape { .dot => 0, .line => 1, .dot => 2, };\n}\n',
                '.dot => 2, '),                                            # one-line match
               ('fn area(shape: Shape): i32 {\n    return match shape {\n        .dot => 0,\n'
                '        _ => 1,\n        .line => 2, // why\n    };\n}\n',
                '        .line => 2, // why\n'),                           # trailing comment goes too
               ('fn area(shape: Shape): i32 {\n    return match shape {\n        .dot => 0,\n'
                '        _ => 1,\n        .line => 2, /* why */\n    };\n}\n',
                '        .line => 2, /* why */\n'),                        # trailing block comment too
               ('fn area(shape: Shape): i32 {\n    return match shape {\n        .dot => 0,\n'
                '        _ => 1,\n        // stale\n        // note\n        .line => 2,\n    };\n}\n',
                '        // stale\n        // note\n        .line => 2,\n'),  # D356: comment lines above go
               ('fn area(shape: Shape): i32 {\n    return match shape {\n        .dot => 0,\n'
                '        _ => 1,\n        // kept\n\n        .line => 2,\n    };\n}\n',
                '        .line => 2,\n'),                                   # a blank line keeps the comment
               ('fn area(shape: Shape): i32 {\n    return match shape {\n'
                '        .dot => 0, _ => 1, .line => 2,\n    };\n}\n',
                ' .line => 2,'),                                            # D356: last on a shared line
               ('fn area(shape: Shape): i32 {\n    return match shape {\n        .dot => 0,\n'
                '        _ => 1,\n        // .dot => 5,\n        .line => 2,\n    };\n}\n',
                '        .line => 2,\n'),                                   # D359: a commented-out arm stays
               ('fn area(shape: Shape): i32 {\n    return match shape {\n        .dot => 0,\n'
                '        _ => 1,\n    // whole match\n        // why\n        .line => 2,\n    };\n}\n',
                '        // why\n        .line => 2,\n'),                   # D359: only the arm's indent goes
               ('fn area(shape: Shape): i32 {\n    return match shape {\n        .dot => 0,\n'
                '        _ => 1,\n        /* stale */\n        // note\n        .line => 2,\n    };\n}\n',
                '        /* stale */\n        // note\n        .line => 2,\n'))  # c-debt-batch1: one-line /* */ too
        # D356: CRLF documents (comment lines above + shared line).
        cases+=tuple((body.replace('\n','\r\n'),removed.replace('\n','\r\n')) for body,removed in cases[5:8:2])
        for i,(body,removed) in enumerate(cases):
            with self.subTest(case=i):
                newline='\r\n' if '\r\n' in body else '\n'
                text=enum.replace('\n',newline)+body+'\nfn main(): i32 {\n    return area(.dot);\n}\n'.replace('\n',newline)
                main=self.write(f'arm{i}/main.cx',text)
                client=self.client()
                client.open(main,text)
                self.assertEqual([d['code'] for d in errors(client.diagnostics(main))],['E0311'])
                got=self.actions(client,main,text)
                self.assertEqual(list(got),['Remove the unreachable match arm'])
                fixed=self.applied(text,got['Remove the unreachable match arm'][0])
                self.assertEqual(fixed,text.replace(removed,'',1))
                self.assertEqual(self.recheck(client,main,fixed,2),[])
                self.assertEqual(client.stop(),0)

    def test_code_action_closes_the_block_comment(self):
        for i,text in enumerate(('module main;\n\nfn main(): i32 {\n    return 0;\n}\n/* trailing note\n',
                                 'module main;\n\nfn main(): i32 {\n    return 0;\n}\n/* no newline *')):
            with self.subTest(case=i):
                main=self.write(f'comment{i}/main.cx',text)
                client=self.client()
                client.open(main,text)
                self.assertEqual([d['code'] for d in errors(client.diagnostics(main))],['E0006'])
                got=self.actions(client,main,text)
                self.assertEqual(list(got),['Close the block comment'])
                fixed=self.applied(text,got['Close the block comment'][0])
                self.assertEqual(fixed,text+'*/')
                self.assertEqual(self.recheck(client,main,fixed,2),[])
                self.assertEqual(client.stop(),0)

    def test_code_action_drops_explicit_owner_params(self):
        # IS1 A8 (D727): `fn Holder<T>.I<A>.m` / `type Holder<T>.I<A>.Name` -> E0419; the fix
        # drops the written `<..>` (one spelling, owner params implicit).
        head=('module main;\ninterface Get<A> { type Out; fn get(self: &Self, a: A): i32; }\n'
              'struct Holder<T> impl Get<i32> { v: T; }\n')
        good_type='type Holder.Get<i32>.Out = T;\n'
        good_fn='fn Holder.Get<i32>.get(self: &Holder<T>, a: i32): i32 { return a; }\n'
        tail='fn main(): i32 { let h = Holder<u8> { v: 1 }; return h.get(0); }\n'
        for i,(text,fixed) in enumerate(((head+good_type.replace('Holder.','Holder<T>.')+good_fn+tail,head+good_type+good_fn+tail),
                                         (head+good_type+good_fn.replace('fn Holder.','fn Holder<T>.')+tail,head+good_type+good_fn+tail))):
            with self.subTest(case=i):
                main=self.write(f'owner_params{i}/main.cx',text)
                client=self.client()
                client.open(main,text)
                self.assertEqual([d['code'] for d in errors(client.diagnostics(main))],['E0419'])
                got=self.actions(client,main,text)
                self.assertEqual(list(got),["Remove the owner's parameters"])
                self.assertEqual(self.applied(text,got["Remove the owner's parameters"][0]),fixed)
                self.assertEqual(self.recheck(client,main,fixed,2),[])
                self.assertEqual(client.stop(),0)

    def test_code_action_fixes_doc_warnings(self):
        # D377 (hardening-debt D348 quick fixes): a stray `///` block becomes `//` comments; a
        # rejected tag goes with its continuation lines, up to the next tag.
        # main uses g / f (and f uses x): no W0927 / W0924 lint beside the doc warning.
        cases=(('W0701','Make it a plain comment',
                'module main;\n\nfn main() { g(); }\n    /// stray\n    /// note\n\nfn g() {}\n',
                'module main;\n\nfn main() { g(); }\n    // stray\n    // note\n\nfn g() {}\n'),
               ('W0707','Remove the @bogus tag',
                'module main;\n/// G.\n/// @bogus z\n///   more z\n/// @since 0.4\nfn g() {}\nfn main() { g(); }\n',
                'module main;\n/// G.\n/// @since 0.4\nfn g() {}\nfn main() { g(); }\n'),
               ('W0703','Remove the @returns tag',
                'module main;\n/// G.\n/// @returns a value\nfn g() {}\nfn main() { g(); }\n',
                'module main;\n/// G.\nfn g() {}\nfn main() { g(); }\n'),
               ('E0702','Remove the @param tag',
                'module main;\n/// F.\n/// @param y none\nfn f(x: i32): i32 { return x; }\nfn main() { let _r = f(1); }\n',
                'module main;\n/// F.\nfn f(x: i32): i32 { return x; }\nfn main() { let _r = f(1); }\n'))
        for i,(code,title,text,expected) in enumerate(cases):
            with self.subTest(code=code):
                main=self.write(f'docfix{i}/main.cx',text)
                client=self.client()
                client.open(main,text)
                self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],[code])
                got=self.actions(client,main,text)
                self.assertEqual(list(got),[title])
                fixed=self.applied(text,got[title][0])
                self.assertEqual(fixed,expected)
                self.change(client,main,2,fixed)
                self.assertEqual(client.diagnostics(main,2)['diagnostics'],[])
                self.assertEqual(client.stop(),0)

    def test_code_action_counting_for_to_range(self):
        # L1 slice 3 (D-C219): a counting C-style `for` gets W0920 (warning) and a quick fix to
        # the range `for`; the fixed file checks clean.
        text=('module main;\nfn main(): i32 {\n    var t = 0;\n'
              '    for (var i = 0; i < 10; i += 1) { t += i; }\n    return t;\n}\n')
        main=self.write('countfor/main.cx',text)
        client=self.client()
        client.open(main,text)
        got_diags=client.diagnostics(main)['diagnostics']
        self.assertEqual([(d['code'],d['severity']) for d in got_diags],[('W0920',2)])
        got=self.actions(client,main,text)
        self.assertEqual(list(got),['Rewrite as a range `for`'])
        fixed=self.applied(text,got['Rewrite as a range `for`'][0])
        self.assertIn('    for (i in 0..10) { t += i; }\n',fixed)
        self.change(client,main,2,fixed)
        self.assertEqual(client.diagnostics(main,2)['diagnostics'],[])
        self.assertEqual(client.stop(),0)

    def test_code_action_remove_unused_import(self):
        # D1105: W0922 on an unused flat import; the quick fix deletes its whole line.
        text=('module main;\nimport std::collection::ArrayList;\nimport std::time::Duration;\n'
              'fn main(): i32 {\n    var xs = ArrayList<i32>.new();\n    let _n = xs.len(); return 0;\n}\n')
        main=self.write('unusedimport/main.cx',text)
        client=self.client()
        client.open(main,text)
        got_diags=client.diagnostics(main)['diagnostics']
        self.assertEqual([(d['code'],d['severity']) for d in got_diags],[('W0922',2)])
        got=self.actions(client,main,text)
        self.assertEqual(list(got),['Remove unused import'])
        fixed=self.applied(text,got['Remove unused import'][0])
        self.assertEqual(fixed,text.replace('import std::time::Duration;\n',''))
        self.change(client,main,2,fixed)
        self.assertEqual(client.diagnostics(main,2)['diagnostics'],[])
        self.assertEqual(client.stop(),0)

    def test_implicit_move_return_diagnostics(self):
        head = self.OWNER_HEAD + 'fn pass(x: own Item): own Item => x;\n'
        text = head + 'fn Pair.first(self: Pair): own Item { return self.a; }\nfn main() {}\n'
        main = self.write('return_moves/main.cx', text)
        client = self.client()
        client.open(main, text)
        self.assertEqual(errors(client.diagnostics(main)), [])
        moves = [h['tooltip'] for h in self.raw_hints(client, main, text) if h['label'] == 'moved']
        self.assertEqual([m.split('`')[1] for m in moves], ['x', 'self.a'])
        call = text.replace('return self.a;', 'return pass(self.a);')
        self.assertEqual([d['code'] for d in self.recheck(client, main, call, 2)], ['E0205'])
        self.assertEqual(self.recheck(client, main, text, 3), [])
        self.assertEqual(client.stop(), 0)

    def test_code_action_insert_explicit_move(self):
        # E0205: noncopyable local or field gets "Insert explicit 'move'"; overlapping move
        # and static move errors get no action.
        text=self.OWNER_HEAD+('fn main(): i32 {\n    let x = new Item { value: 3 };\n'
                               '    return take(x);\n}\n')
        main=self.write('move_fix/main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual([d['code'] for d in errors(client.diagnostics(main))],['E0205'])
        got=self.actions(client,main,text)
        self.assertEqual(list(got),["Insert explicit 'move'"])
        fixed=self.applied(text,got["Insert explicit 'move'"][0])
        self.assertIn('    return take(move x);\n',fixed)
        self.assertEqual(self.recheck(client,main,fixed,2),[])

        field_text=self.OWNER_HEAD+('fn main(): i32 {\n'
                                     '    let p = Pair { a: new Item { value: 1 }, b: new Item { value: 2 } };\n'
                                     '    return take(p.a);\n}\n')
        self.assertEqual([d['code'] for d in self.recheck(client,main,field_text,3)],['E0205'])
        got=self.actions(client,main,field_text)
        self.assertEqual(list(got),["Insert explicit 'move'"])
        fixed_field=self.applied(field_text,got["Insert explicit 'move'"][0])
        self.assertIn('    return take(move p.a);\n',fixed_field)
        self.assertEqual(self.recheck(client,main,fixed_field,4),[])

        overlap=self.OWNER_HEAD+('fn main(): i32 {\n'
                                  '    var x = new Item { value: 1 };\n'
                                  '    x = new Item { value: take(move x) };\n'
                                  '    return x.value;\n}\n')
        self.assertEqual([d['code'] for d in self.recheck(client,main,overlap,5)],['E0205'])
        self.assertEqual(self.actions(client,main,overlap),{})
        self.assertEqual(client.stop(),0)

    def test_code_action_discard_or_try_result(self):
        # E0301: unhandled Result statement offers "Discard the result", and in a `fails`
        # function also "Propagate error with 'try'"; scope-exit E0301 gets no fix.
        head='module main;\n\nenum Err {\n    bad,\n}\n\nfn work(): i32 fails Err {\n    return ok(1);\n}\n\n'
        safe_text=head+'fn main(): i32 {\n    work();\n    return 0;\n}\n'
        main=self.write('result_stmt/main.cx',safe_text)
        client=self.client()
        client.open(main,safe_text)
        self.assertEqual([d['code'] for d in errors(client.diagnostics(main))],['E0301'])
        got=self.actions(client,main,safe_text)
        self.assertEqual(list(got),['Discard the result'])
        fixed=self.applied(safe_text,got['Discard the result'][0])
        self.assertIn('    discard work();\n',fixed)
        self.assertEqual(self.recheck(client,main,fixed,2),[])

        fallible_text=head+'fn run(): i32 fails Err {\n    work();\n    return ok(0);\n}\n\nfn main(): i32 {\n    discard run();\n    return 0;\n}\n'
        self.assertEqual([d['code'] for d in self.recheck(client,main,fallible_text,3)],['E0301'])
        got=self.actions(client,main,fallible_text)
        self.assertEqual(sorted(got),['Discard the result',"Propagate error with 'try'"])
        fixed_try=self.applied(fallible_text,got["Propagate error with 'try'"][0])
        self.assertIn('    try work();\n',fixed_try)
        self.assertEqual(self.recheck(client,main,fixed_try,4),[])
        fixed_discard=self.applied(fallible_text,got['Discard the result'][0])
        self.assertIn('    discard work();\n',fixed_discard)
        self.assertEqual(self.recheck(client,main,fixed_discard,5),[])

        # Scope-exit E0301 (`let r = work();` unused) is on the function span, not a statement.
        scope_exit=head+'fn main(): i32 {\n    let r = work();\n    return 0;\n}\n'
        self.assertEqual([d['code'] for d in self.recheck(client,main,scope_exit,6)],['E0301'])
        self.assertEqual(self.actions(client,main,scope_exit),{})
        self.assertEqual(client.stop(),0)

    def test_code_action_wrap_result_ok_err(self):
        # E0102 Result mismatch: wrap T in ok(...) or E in err(...); unrelated mismatches
        # and numeric `as` casts do not offer ok/err.
        head='module main;\n\nenum Err {\n    bad,\n}\n\n'
        ok_text=head+'fn make_ok(): i32 fails Err {\n    return 42;\n}\n\nfn main(): i32 {\n    discard make_ok();\n    return 0;\n}\n'
        main=self.write('wrap_res/main.cx',ok_text)
        client=self.client()
        client.open(main,ok_text)
        self.assertEqual([d['code'] for d in errors(client.diagnostics(main))],['E0102'])
        got=self.actions(client,main,ok_text)
        self.assertEqual(list(got),["Wrap in 'ok(...)'"])
        fixed=self.applied(ok_text,got["Wrap in 'ok(...)'"][0])
        self.assertIn('    return ok(42);\n',fixed)
        self.assertEqual(self.recheck(client,main,fixed,2),[])

        err_text=head+'fn make_err(): i32 fails Err {\n    return Err.bad;\n}\n\nfn main(): i32 {\n    discard make_err();\n    return 0;\n}\n'
        self.assertEqual([d['code'] for d in self.recheck(client,main,err_text,3)],['E0102'])
        got=self.actions(client,main,err_text)
        self.assertEqual(list(got),["Wrap in 'err(...)'"])
        fixed_err=self.applied(err_text,got["Wrap in 'err(...)'"][0])
        self.assertIn('    return err(Err.bad);\n',fixed_err)
        self.assertEqual(self.recheck(client,main,fixed_err,4),[])

        err_local=head+'fn make_err(): i32 fails Err {\n    let e = Err.bad;\n    return e;\n}\n\nfn main(): i32 {\n    discard make_err();\n    return 0;\n}\n'
        self.assertEqual([d['code'] for d in self.recheck(client,main,err_local,5)],['E0102'])
        got=self.actions(client,main,err_local)
        self.assertEqual(list(got),["Wrap in 'err(...)'"])
        fixed_el=self.applied(err_local,got["Wrap in 'err(...)'"][0])
        self.assertIn('    return err(e);\n',fixed_el)
        self.assertEqual(self.recheck(client,main,fixed_el,6),[])

        # When T == E, both ok(...) and err(...) are offered and both resolve E0102.
        both_text='module main;\n\nfn both(): i32 fails i32 {\n    return 7;\n}\n\nfn main(): i32 {\n    discard both();\n    return 0;\n}\n'
        self.assertEqual([d['code'] for d in self.recheck(client,main,both_text,7)],['E0102'])
        got=self.actions(client,main,both_text)
        self.assertEqual(sorted(got),["Wrap in 'err(...)'","Wrap in 'ok(...)'"])
        self.assertEqual(self.recheck(client,main,self.applied(both_text,got["Wrap in 'ok(...)'"][0]),8),[])
        self.assertEqual(self.recheck(client,main,self.applied(both_text,got["Wrap in 'err(...)'"][0]),9),[])

        # Unrelated type (`bool` for `Result<i32, Err>`) offers neither ok nor err.
        bad_text=head+'fn bad(): i32 fails Err {\n    return true;\n}\n\nfn main(): i32 {\n    discard bad();\n    return 0;\n}\n'
        self.assertEqual([d['code'] for d in self.recheck(client,main,bad_text,10)],['E0102'])
        self.assertEqual(self.actions(client,main,bad_text),{})
        self.assertEqual(client.stop(),0)

    def test_code_action_ref_and_deref(self):
        # E0102 reference mismatch: &T / &mut T / * on primary expressions; unsafe binary/literal
        # shapes are skipped.
        head='module main;\n\nfn read_ref(p: &i32): i32 { return *p; }\nfn bump_ref(p: &mut i32) { *p += 1; }\n\n'
        ref_text=head+'fn main(): i32 {\n    let x: i32 = 5;\n    return read_ref(x);\n}\n'
        main=self.write('ref_deref/main.cx',ref_text)
        client=self.client()
        client.open(main,ref_text)
        self.assertEqual([d['code'] for d in errors(client.diagnostics(main))],['E0102'])
        got=self.actions(client,main,ref_text)
        self.assertEqual(list(got),["Borrow with '&'"])
        fixed=self.applied(ref_text,got["Borrow with '&'"][0])
        self.assertIn('    return read_ref(&x);\n',fixed)
        self.assertEqual(self.recheck(client,main,fixed,2),[])

        mut_text=head+'fn main(): i32 {\n    var x: i32 = 5;\n    bump_ref(x);\n    return x;\n}\n'
        self.assertEqual([d['code'] for d in self.recheck(client,main,mut_text,3)],['E0102'])
        got=self.actions(client,main,mut_text)
        self.assertEqual(list(got),["Borrow mutably with '&mut'"])
        fixed_mut=self.applied(mut_text,got["Borrow mutably with '&mut'"][0])
        self.assertIn('    bump_ref(&mut x);\n',fixed_mut)
        self.assertEqual(self.recheck(client,main,fixed_mut,4),[])

        deref_text=head+'fn main(): i32 {\n    let x: i32 = 5;\n    let r: &i32 = &x;\n    let v: i32 = r;\n    return v;\n}\n'
        self.assertEqual([d['code'] for d in self.recheck(client,main,deref_text,5)],['E0102'])
        got=self.actions(client,main,deref_text)
        self.assertEqual(list(got),["Dereference with '*'"])
        fixed_deref=self.applied(deref_text,got["Dereference with '*'"][0])
        self.assertIn('    let v: i32 = *r;\n',fixed_deref)
        self.assertEqual(self.recheck(client,main,fixed_deref,6),[])

        deref_mut_text=head+'fn main(): i32 {\n    var x: i32 = 5;\n    let r: &mut i32 = &mut x;\n    let v: i32 = r;\n    return v;\n}\n'
        self.assertEqual([d['code'] for d in self.recheck(client,main,deref_mut_text,7)],['E0102'])
        got=self.actions(client,main,deref_mut_text)
        self.assertEqual(list(got),["Dereference with '*'"])
        fixed_deref_mut=self.applied(deref_mut_text,got["Dereference with '*'"][0])
        self.assertIn('    let v: i32 = *r;\n',fixed_deref_mut)
        self.assertEqual(self.recheck(client,main,fixed_deref_mut,8),[])

        # Guard: unparenthesized binary expression `x + 1` or literal `&mut 1` gets no action.
        binary_text=head+'fn main(): i32 {\n    let x: i32 = 5;\n    return read_ref(x + 1);\n}\n'
        self.assertEqual([d['code'] for d in self.recheck(client,main,binary_text,9)],['E0102'])
        self.assertEqual(self.actions(client,main,binary_text),{})

        lit_mut_text=head+'fn main(): i32 {\n    bump_ref(1);\n    return 0;\n}\n'
        self.assertEqual([d['code'] for d in self.recheck(client,main,lit_mut_text,10)],['E0102'])
        self.assertEqual(self.actions(client,main,lit_mut_text),{})
        self.assertEqual(client.stop(),0)

    def test_code_action_assoc_type_and_const_stubs(self):
        # E0412: missing associated type and associated constant stubs on both conformance lists
        # and conformance statements; invalid statement targets are skipped.
        list_type=('module main;\n\ninterface Iter {\n    type Item;\n    fn peek(self: &Self): Self.Item;\n}\n'
                   'struct Boxed impl Iter {\n    n: i32;\n}\n'
                   'fn Boxed.peek(self: &Self): i32 { return self.n; }\n'
                   'fn main(): i32 { return 0; }\n')
        main=self.write('assoc_stubs/main.cx',list_type)
        client=self.client()
        client.open(main,list_type)
        self.assertEqual([d['code'] for d in errors(client.diagnostics(main))],['E0412'])
        got=self.actions(client,main,list_type)
        self.assertEqual(list(got),['Add `type Boxed.Item` stub'])
        fixed=self.applied(list_type,got['Add `type Boxed.Item` stub'][0])
        self.assertIn('struct Boxed impl Iter {\n    n: i32;\n}\n\ntype Boxed.Item = i32;\n',fixed)
        self.assertEqual(self.recheck(client,main,fixed,2),[])

        stmt_type=('module main;\n\ninterface Iter {\n    type Item;\n    fn peek(self: &Self): Self.Item;\n}\n'
                   'u32 impl Iter;\n'
                   'fn u32.peek(self: &u32): i32 { return 0; }\n'
                   'fn main(): i32 { return 0; }\n')
        self.assertEqual([d['code'] for d in self.recheck(client,main,stmt_type,3)],['E0412'])
        got=self.actions(client,main,stmt_type)
        self.assertEqual(list(got),['Add `type u32.Item` stub'])
        fixed_stmt=self.applied(stmt_type,got['Add `type u32.Item` stub'][0])
        self.assertIn('u32 impl Iter;\n\ntype u32.Item = i32;\n',fixed_stmt)
        self.assertEqual(self.recheck(client,main,fixed_stmt,4),[])

        list_const=('module main;\n\ninterface Tag {\n    const CODE: u32;\n    const READY: bool;\n}\n'
                    'struct Flag impl Tag {\n    v: i32;\n}\n'
                    'fn main(): i32 { return 0; }\n')
        self.assertEqual([d['code'] for d in self.recheck(client,main,list_const,5)],['E0412'])
        got=self.actions(client,main,list_const)
        self.assertEqual(list(got),['Add `const Flag.CODE` stub'])
        step1=self.applied(list_const,got['Add `const Flag.CODE` stub'][0])
        self.assertIn('struct Flag impl Tag {\n    v: i32;\n}\n\nconst Flag.CODE: u32 = 0;\n',step1)
        self.assertEqual([d['code'] for d in self.recheck(client,main,step1,6)],['E0412'])
        got2=self.actions(client,main,step1)
        self.assertEqual(list(got2),['Add `const Flag.READY` stub'])
        step2=self.applied(step1,got2['Add `const Flag.READY` stub'][0])
        self.assertIn('const Flag.READY: bool = false;',step2)
        self.assertEqual(self.recheck(client,main,step2,7),[])

        stmt_const=('module main;\n\ninterface Tag {\n    const CODE: u32;\n}\n'
                    'u32 impl Tag;\n'
                    'fn main(): i32 { return 0; }\n')
        self.assertEqual([d['code'] for d in self.recheck(client,main,stmt_const,8)],['E0412'])
        got=self.actions(client,main,stmt_const)
        self.assertEqual(list(got),['Add `const u32.CODE` stub'])
        fixed_sc=self.applied(stmt_const,got['Add `const u32.CODE` stub'][0])
        self.assertIn('u32 impl Tag;\n\nconst u32.CODE: u32 = 0;\n',fixed_sc)
        self.assertEqual(self.recheck(client,main,fixed_sc,9),[])

        # Guard: compound statement target gets no associated constant stub.
        bad_stmt=('module main;\n\ninterface Tag {\n    const CODE: u32;\n}\n'
                  '[4]u8 impl Tag;\n'
                  'fn main(): i32 { return 0; }\n')
        self.assertTrue(self.recheck(client,main,bad_stmt,10))
        self.assertEqual(self.actions(client,main,bad_stmt),{})
        self.assertEqual(client.stop(),0)

    def test_code_action_wrap_unsafe(self):
        # E0830 / E0601: wrap enclosing statement in `unsafe { ... }` (single-line and multi-line);
        # non-blockable errors (`&c_global` -> `&raw`) get no unsafe-wrap action.
        single=('module main;\n\nunsafe fn danger(): i32 {\n    return 1;\n}\n\n'
                'fn main(): i32 {\n    return danger();\n}\n')
        main=self.write('wrap_unsafe/main.cx',single)
        client=self.client()
        client.open(main,single)
        self.assertEqual([d['code'] for d in errors(client.diagnostics(main))],['E0830'])
        got=self.actions(client,main,single)
        self.assertEqual(list(got),["Wrap statement in 'unsafe { ... }'"])
        fixed=self.applied(single,got["Wrap statement in 'unsafe { ... }'"][0])
        self.assertIn('    unsafe { return danger(); }\n',fixed)
        self.assertEqual(self.recheck(client,main,fixed,2),[])

        multi=('module main;\n\nunsafe fn danger(): i32 {\n    return 1;\n}\n\n'
               'fn main(): i32 {\n    if (danger() == 1) {\n        return 0;\n    }\n    return 1;\n}\n')
        self.assertEqual([d['code'] for d in self.recheck(client,main,multi,3)],['E0830'])
        got=self.actions(client,main,multi)
        self.assertEqual(list(got),["Wrap statement in 'unsafe { ... }'"])
        fixed_multi=self.applied(multi,got["Wrap statement in 'unsafe { ... }'"][0])
        self.assertIn('    unsafe {\n        if (danger() == 1) {\n            return 0;\n        }\n    }\n',
                      fixed_multi)
        self.assertEqual(self.recheck(client,main,fixed_multi,4),[])

        c_read=('module main;\n\nextern C let c_flag: i32;\n\n'
                'fn read_c(): i32 {\n    return c_flag;\n}\n\nfn main(): i32 { return 0; }\n')
        self.assertEqual([d['code'] for d in self.recheck(client,main,c_read,5)],['E0601'])
        got=self.actions(client,main,c_read)
        self.assertEqual(list(got),["Wrap statement in 'unsafe { ... }'"])
        fixed_c=self.applied(c_read,got["Wrap statement in 'unsafe { ... }'"][0])
        self.assertIn('    unsafe { return c_flag; }\n',fixed_c)
        self.assertEqual(self.recheck(client,main,fixed_c,6),[])

        # Guard: non-blockable errors (E0601 `&c_flag` inside unsafe, E0830 pointer operator
        # `p + 1`) get no unsafe-wrap action.
        c_borrow=('module main;\n\nextern C let c_flag: i32;\n\n'
                  'fn bad(): &i32 {\n    unsafe { return &c_flag; }\n}\n\nfn main(): i32 { return 0; }\n')
        self.assertEqual([d['code'] for d in self.recheck(client,main,c_borrow,7)],['E0601'])
        self.assertEqual(self.actions(client,main,c_borrow),{})

        ptr_op=('module main;\n\nfn bad(p: const i32*): const i32* {\n    return p + 1;\n}\n\n'
                'fn main(): i32 { return 0; }\n')
        self.assertEqual([d['code'] for d in self.recheck(client,main,ptr_op,8)],['E0830'])
        self.assertEqual(self.actions(client,main,ptr_op),{})
        self.assertEqual(client.stop(),0)

    def test_code_action_remove_redundant_cast(self):
        # W0921: redundant `as` cast warning gets "Remove redundant cast" applying warning.fix.
        text=('module main;\n\nfn id(x: i32): i32 {\n    return x as i32;\n}\n\n'
              'fn main(): i32 {\n    return id(0);\n}\n')
        main=self.write('redundantcast/main.cx',text)
        client=self.client()
        client.open(main,text)
        got_diags=client.diagnostics(main)['diagnostics']
        self.assertEqual([(d['code'],d['severity']) for d in got_diags],[('W0921',2)])
        got=self.actions(client,main,text)
        self.assertEqual(list(got),['Remove redundant cast'])
        fixed=self.applied(text,got['Remove redundant cast'][0])
        self.assertIn('    return x;\n',fixed)
        self.change(client,main,2,fixed)
        self.assertEqual(client.diagnostics(main,2)['diagnostics'],[])
        self.assertEqual(client.stop(),0)

    def test_code_action_let_to_var(self):
        text='module main;\n\nfn main(): i32 {\n    let total = 1;\n    total = 2;\n    return total;\n}\n'
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0104'])
        got=self.actions(client,main,text)
        self.assertEqual(list(got),["Make 'total' mutable (var)"])
        fixed=self.applied(text,got["Make 'total' mutable (var)"][0])
        self.assertIn('    var total = 1;',fixed)
        self.assertEqual(self.recheck(client,main,fixed,2),[])
        # Bug carry R3c.6: an identifier ending in `if` before `let` is not `if let`.
        text='module main;\n\nfn main(): i32 {\n    // motif\n    let total = 1;\n    total = 2;\n    return total;\n}\n'
        self.assertEqual([d['code'] for d in self.recheck(client,main,text,3)],['E0104'])
        self.assertEqual(list(self.actions(client,main,text)),["Make 'total' mutable (var)"])
        self.assertEqual(client.stop(),0)

    def test_code_action_answers_changes_without_document_changes_support(self):
        # D355: as rename (D346), a client without workspaceEdit.documentChanges gets `changes`.
        text='module main;\n\nfn main(): i32 {\n    let total = 1;\n    total = 2;\n    return total;\n}\n'
        main=self.write('nodc/main.cx',text)
        client=self.client(document_changes=False)
        client.open(main,text)
        self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0104'])
        got=client.result('textDocument/codeAction',{'textDocument':{'uri':uri(main)},
            'range':{'start':position(text,0,False),'end':position(text,len(text),False)},
            'context':{'diagnostics':[]}})
        self.assertEqual([a['title'] for a in got],["Make 'total' mutable (var)"])
        edit=got[0]['edit']
        self.assertNotIn('documentChanges',edit)
        self.assertEqual([uri_key(u) for u in edit['changes']],[uri_key(uri(main))])
        fixed=self.applied(text,{'edits':next(iter(edit['changes'].values()))})
        self.assertIn('    var total = 1;',fixed)
        self.assertEqual(self.recheck(client,main,fixed,2),[])
        self.assertEqual(client.stop(),0)

    def test_code_action_import_goes_after_the_module_declaration(self):
        # Bug carry R3c.6: with no imports, the line was found by text.find("module "), which hit
        # a header comment and put the import above the declaration.
        app,library,files=self.packages()
        main=app/'src/main.cx'
        text='// The module entry.\nmodule main;\n\nfn main(): i32 {\n    return answer();\n}\n'
        main.write_text(text)
        client=self.client(folders=[self.root])
        client.open(main,text)
        self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0100'])
        fixed=self.applied(text,self.actions(client,main,text)['Import shared::answer'][0])
        self.assertEqual(fixed.split('\n')[:3],['// The module entry.','module main;','import shared::answer;'])
        self.assertEqual(self.recheck(client,main,fixed,2),[])
        self.assertEqual(client.stop(),0)

    def test_code_action_imports_generic_names(self):
        app,library,files=self.packages()
        main=app/'src/main.cx'; lib=library/'src/lib.cx'
        lib.write_text(files[lib]+'pub struct Packet<T> { pub value: T; }\n'
                       'pub fn first<T: Copy>(x: T): T { return x; }\n')
        text=('module main;\nfn read(p: &Packet<i32>): i32 { return p.value; }\n'
              'fn main(): i32 { return first<i32>(42); }\n')
        main.write_text(text)
        client=self.client(folders=[self.root])
        client.open(main,text)
        diagnostics=client.diagnostics(main)['diagnostics']
        self.assertEqual([d['code'] for d in diagnostics],['E0100','E0100'])
        for name in ('Packet','first'):
            at=text.index(name)
            self.assertIn({'start':position(text,at,False),'end':position(text,at+len(name),False)},
                          [d['range'] for d in diagnostics])
        fixes=self.actions(client,main,text)
        self.assertEqual(set(fixes),{'Import shared::Packet','Import shared::first'})
        for name in ('Packet','first'):
            text=self.applied(text,fixes['Import shared::'+name][0])
        self.assertEqual(self.recheck(client,main,text,2),[])
        self.assertEqual(client.stop(),0)

    def test_code_action_imports_pub_symbol_and_makes_pub(self):
        app,library,files=self.packages()
        helper=app/'src/helper.cx'; main=app/'src/main.cx'
        client=self.client(folders=[self.root])
        # E0100: `answer` is pub in the `shared` dependency; the private `helper`s are not offered.
        text='module main;\nimport helper;\n\nfn main(): i32 {\n    return helper::twice() + answer();\n}\n'
        main.write_text(text)
        client.open(main,text)
        self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0100'])
        got=self.actions(client,main,text)
        self.assertEqual(list(got),['Import shared::answer'])
        fixed=self.applied(text,got['Import shared::answer'][0])
        self.assertEqual(fixed.split('\n')[:3],['module main;','import helper;','import shared::answer;'])
        self.assertEqual(self.recheck(client,main,fixed,2),[])
        unknown=fixed.replace('answer()','nothing_named_this()')
        self.assertEqual([d['message'] for d in self.recheck(client,main,unknown,3)],["unknown function 'nothing_named_this'"])
        self.assertEqual(self.actions(client,main,unknown),{})
        # E0111: the private `helper::helper` becomes `pub` in its own (open) file.
        private=fixed.replace('helper::twice()','helper::helper()')
        self.assertEqual([d['code'] for d in self.recheck(client,main,private,4)],['E0111'])
        client.open(helper,files[helper],version=5)
        got=self.actions(client,main,private)
        self.assertEqual(list(got),["Make 'helper' public"])
        change=got["Make 'helper' public"][0]
        self.assertEqual((uri_key(change['textDocument']['uri']),change['textDocument']['version']),
                         (uri_key(uri(helper)),5))
        made=self.applied(files[helper],change)
        self.assertIn('\npub fn helper(): i32 {',made)
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(helper),'version':6},
                                                'contentChanges':[{'text':made}]})
        self.assertEqual(errors(client.diagnostics(helper,6)),[])
        self.assertEqual(self.recheck(client,main,private,7),[])
        self.assertEqual(client.stop(),0)

    def test_code_action_from_name(self):
        # The comment keeps W0927 / W0924 (unused pick / second) and their quick fix out.
        text=('module main;\n\n// unused: second only makes the returned borrow ambiguous\n'
              'fn pick(first: &i32, second: &i32): &i32 {\n    return first;\n}\n\n'
              'fn main(): i32 {\n    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual([(d['code'], d['message']) for d in client.diagnostics(main)['diagnostics']],
                         [("E0212", "ambiguous returned borrow; specify 'from NAME'")])
        got=self.actions(client,main,text)
        self.assertEqual(sorted(got),["Return a borrow from 'first'","Return a borrow from 'second'"])
        fixed=self.applied(text,got["Return a borrow from 'first'"][0])
        self.assertIn('fn pick(first: &i32, second: &i32): &i32 from first {',fixed)
        self.assertEqual(self.recheck(client,main,fixed,2),[])
        self.assertEqual(self.actions(client,main,fixed),{})
        self.assertEqual(client.stop(),0)

    def test_from_name_edit_and_hint_skip_comments_before_body(self):
        # c-debt-batch1 (R3c.5b / R3c.6 slice 2 rows): a comment between the result type and
        # the body no longer puts ` from NAME` (edit or hint) after the comment.
        text=('module main;\n\nfn pick(first: &i32, second: &i32): &i32 // pick one\n{\n'
              '    return first;\n}\n\nfn main(): i32 {\n    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        client.diagnostics(main)
        got=self.actions(client,main,text)
        fixed=self.applied(text,got["Return a borrow from 'first'"][0])
        self.assertIn(': &i32 from first // pick one\n{',fixed)
        other=('module main;\n\nfn keep(value: &i32): &i32 /* k */ {\n    return value;\n}\n\n'
               'fn main(): i32 {\n    return 0;\n}\n')
        second=self.write('other.cx',other)
        client.open(second,other)
        self.assertEqual(errors(client.diagnostics(second)),[])
        self.assertIn(('from value',1,' /* k ',True,False),self.hints(client,second,other))
        # c-debt-batch2: two E0212 functions in one request share one text scan; each edit
        # still lands on its own signature.
        two=('module main;\n\nfn pick(first: &i32, second: &i32): &i32 /* a */ {\n    return first;\n}\n\n'
             'fn take(left: &i32, right: &i32): &i32 // b\n{\n    return left;\n}\n\n'
             'fn main(): i32 {\n    return 0;\n}\n')
        third=self.write('two.cx',two)
        client.open(third,two)
        client.diagnostics(third)
        got=self.actions(client,third,two)
        self.assertIn(': &i32 from first /* a */ {',self.applied(two,got["Return a borrow from 'first'"][0]))
        self.assertIn(': &i32 from left // b\n{',self.applied(two,got["Return a borrow from 'left'"][0]))
        self.assertEqual(client.stop(),0)

    def test_code_action_makes_pub_in_a_nested_module(self):
        # Review carry (D277): the E0111 module match accepts the `::` spelling of `a::b`.
        project=self.root/'nest'
        subprocess.run([str(TOOL),'new',str(project)],check=True,capture_output=True,timeout=60*SCALE)
        inner=project/'src/a/b.cx'; main=project/'src/main.cx'
        inner.parent.mkdir(parents=True)
        inner_text='module a::b;\n\npub fn visible(): i32 {\n    return 1;\n}\n\nfn hidden(): i32 {\n    return 2;\n}\n'
        text='module main;\nimport a::b;\n\nfn main(): i32 {\n    return b::hidden() + b::visible();\n}\n'
        inner.write_text(inner_text); main.write_text(text)
        client=self.client(folders=[self.root])
        client.open(main,text)
        client.open(inner,inner_text,version=3)
        self.assertEqual([d['message'] for d in client.diagnostics(main)['diagnostics']],
                         ["function 'b::hidden' is private to module a::b"])
        got=self.actions(client,main,text)
        self.assertEqual(list(got),["Make 'hidden' public"])
        made=self.applied(inner_text,got["Make 'hidden' public"][0])
        self.assertIn('\npub fn hidden(): i32 {',made)
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(inner),'version':4},
                                                'contentChanges':[{'text':made}]})
        self.assertEqual(self.recheck(client,main,text,2),[])
        # c-debt-batch2 (R3c.6 row): `pub` lands after a leading annotation, not before `@`.
        # Old: `pub @target::any(..) fn tagged`.
        tagged_inner=made+('\n@target::arch("x86_64") fn tagged(): i32 {\n'
                           '    return 3;\n}\n')
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(inner),'version':5},
                                                'contentChanges':[{'text':tagged_inner}]})
        tagged=text.replace('b::visible()','b::tagged()')
        self.assertEqual([d['code'] for d in self.recheck(client,main,tagged,3)],['E0111'])
        got=self.actions(client,main,tagged)
        fixed=self.applied(tagged_inner,got["Make 'tagged' public"][0])
        self.assertIn('\n@target::arch("x86_64") pub fn tagged(): i32 {',fixed)
        self.assertEqual(client.stop(),0)

    def test_code_action_return_stub(self):
        # D278: a zero-value `return` before the closing brace; no action for a type with no zero.
        for i,(result,value) in enumerate((('i32','0'),('f64','0.0'),('bool','false'),('i32?','null'))):
            with self.subTest(result=result):
                text=f'module main;\n\nfn half(x: i32): {result} {{\n    let y = x;\n}}\n\nfn main(): i32 {{\n    return 0;\n}}\n'
                main=self.write(f'r{i}/main.cx',text)
                client=self.client()
                client.open(main,text)
                self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0108'])
                got=self.actions(client,main,text)
                title=f"Add a 'return {value};' stub"
                self.assertEqual(list(got),[title])
                fixed=self.applied(text,got[title][0])
                self.assertIn(f'    let y = x;\n    return {value};\n}}',fixed)
                self.assertEqual(self.recheck(client,main,fixed,2),[])
                self.assertEqual(client.stop(),0)
        text='module main;\n\nstruct Holder {\n    n: i32;\n}\n\nfn make(): Holder {\n    let y = 1;\n}\n\nfn main(): i32 {\n    return 0;\n}\n'
        main=self.write('rs/main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0108'])
        self.assertEqual(self.actions(client,main,text),{})
        self.assertEqual(client.stop(),0)

    def test_code_action_duplicate_name_starts_rename(self):
        text='module main;\n\nfn main(): i32 {\n    let total = 1;\n    let total = 2;\n    return total;\n}\n'
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0101'])
        got=self.actions(client,main,text)
        self.assertEqual(got,{'Rename the duplicate name':{'title':'Rename the duplicate name',
                                                           'command':'editor.action.rename'}})
        self.assertEqual(client.stop(),0)

    def test_code_action_imports_module_for_unknown_alias(self):
        app,library,files=self.packages()
        main=app/'src/main.cx'
        text='module main;\nimport shared;\n\nfn main(): i32 {\n    return helper::twice() + shared::answer();\n}\n'
        main.write_text(text)
        client=self.client(folders=[self.root])
        client.open(main,text)
        self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0110'])
        got=self.actions(client,main,text)
        self.assertEqual(list(got),['Import helper'])
        fixed=self.applied(text,got['Import helper'][0])
        self.assertEqual(fixed.split('\n')[:3],['module main;','import shared;','import helper;'])
        self.assertEqual(self.recheck(client,main,fixed,2),[])
        self.assertEqual(client.stop(),0)

    def test_code_action_numeric_conversion(self):
        text=('module main;\n\nfn main(): i32 {\n    let wide: i64 = 7;\n    let a: i32 = wide;\n'
              '    let b: i32 = wide + 1;\n    return a + b;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        # A function stops at its first error: fix `a`, then `b` shows up.
        self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0102'])
        got=self.actions(client,main,text)
        self.assertEqual(list(got),["Convert to i32 with 'as'"])
        fixed=self.applied(text,got["Convert to i32 with 'as'"][0])
        self.assertIn('    let a: i32 = wide as i32;',fixed)
        self.assertEqual([d['code'] for d in self.recheck(client,main,fixed,2)],['E0102'])
        # A binary operand is not the whole expression: no action (decide-later, D278).
        self.assertEqual(self.actions(client,main,fixed),{})
        self.assertEqual(client.stop(),0)

    # ----- typeDefinition (R3d.3, D278) -----
    def test_type_definition(self):
        text=('module main;\n\nstruct Point {\n    x: i32;\n}\n\nenum Shape {\n    dot,\n}\n\n'
              'fn make(): Point {\n    return { x: 1 };\n}\n\n'
              'fn pick(shape: &Shape, count: i32): i32 {\n    return count;\n}\n\n'
              'fn main(): i32 {\n    let p = make();\n    let s: Shape = .dot;\n    let n = pick(&s, p.x);\n    return n;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        self.assertTrue(client.capabilities['typeDefinitionProvider'])
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        def target(needle,occurrence=0):
            index=-1
            for _ in range(occurrence+1): index=text.index(needle,index+1)
            got=client.result('textDocument/typeDefinition',{'textDocument':{'uri':uri(main)},
                                                             'position':position(text,index,False)})
            if not got: return None
            got=got[0] if isinstance(got,list) else got
            return got['range']['start']['line']
        point=text[:text.index('struct Point')].count('\n')
        shape=text[:text.index('enum Shape')].count('\n')
        self.assertEqual(target('p = make',0),point)        # a local of struct type
        self.assertEqual(target('make()',1),point)          # a function: its result type
        self.assertEqual(target('shape: &Shape'),shape)     # a parameter through a reference
        self.assertEqual(target('s: Shape'),shape)
        self.assertEqual(target('x: i32'),None)             # a field of a builtin type
        self.assertEqual(target('Point {\n    x'),point)     # a type name goes to its own declaration
        self.assertEqual(client.stop(),0)

    # ----- numeric conversion across a module path (R3d.4 carry) -----
    def test_code_action_numeric_conversion_qualified_name(self):
        self.write('wide.cx','module wide;\n\npub const WIDE: i64 = 7;\n')
        text=('module main;\nimport wide;\n\nfn main(): i32 {\n    let a: i32 = wide::WIDE;\n'
              '    return a;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual([d['code'] for d in client.diagnostics(main)['diagnostics']],['E0102'])
        got=self.actions(client,main,text)
        self.assertEqual(list(got),["Convert to i32 with 'as'"])
        fixed=self.applied(text,got["Convert to i32 with 'as'"][0])
        self.assertIn('    let a: i32 = wide::WIDE as i32;',fixed)
        self.assertEqual(client.stop(),0)

    # ----- systems hover (R3d.4, D262) -----
    def hover_at(self,client,path,text,needle,occurrence=0,inside=1):
        index=-1
        for _ in range(occurrence+1): index=text.index(needle,index+1)
        return client.result('textDocument/hover',{'textDocument':{'uri':uri(path)},
                                                   'position':position(text,index+inside,False)})

    def test_systems_hover_layout_const_new(self):
        text=('module main;\n\nstruct Mixed {\n    flag: i8;\n    big: i64;\n    small: i16;\n}\n\n'
              'enum Shape {\n    dot,\n    line { length: i32 },\n}\n\n'
              'const LIMIT: i32 = 255;\nconst RATIO: f64 = 0.5;\nconst READY: bool = true;\n'
              'const LETTER: char = \'a\';\n\n'
              'fn main(): i32 {\n    let m = new Mixed { flag: 1, big: 2, small: 3 };\n'
              '    let s: Shape = .dot;\n    return LIMIT;\n}\n')
        main=self.write('main.cx',text)
        client=self.client(options={'crux':{'target':'windows-x64'}})
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda *args,**kw: self.hover_at(client,main,text,*args,**kw)['contents']['value']
        # Padding between fields and at the tail, per gap (D262), for the configured target.
        block=value('Mixed {')
        self.assertIn('size 24, align 8 (windows-x64)',block)
        self.assertIn('- `flag`: offset 0, size 1, align 1',block)
        self.assertIn('- 7 bytes padding at 1',block)
        self.assertIn('- `big`: offset 8, size 8, align 8',block)
        self.assertIn('- `small`: offset 16, size 2, align 2',block)
        self.assertIn('- 6 bytes padding at 18',block)
        self.assertIn('size 8, align 4 (windows-x64)',value('Shape {'))  # tag + one i32 payload
        self.assertIn('value 255 (0xff)',value('LIMIT:'))
        self.assertIn('value 0.5',value('RATIO:'))
        self.assertIn('value true',value('READY:'))
        self.assertIn('value U+0061 (97)',value('LETTER:'))  # c-debt-batch1: char scalar
        self.assertIn('value 255 (0xff)',value('LIMIT;',inside=1))      # a use shows the value too
        site=self.hover_at(client,main,text,'new Mixed',inside=1)
        self.assertEqual(site['contents']['value'],'allocates own Mixed (24 bytes)')
        self.assertEqual(site['range']['end']['character']-site['range']['start']['character'],3)
        self.assertEqual(client.stop(),0)

    def test_literal_hover_char_and_text(self):
        # R2: char / byte literals show their scalar, text literals StringView + byte_len.
        text=('module main;\n\nfn main(): i32 {\n    let a = \'A\';\n    let e = \'\\u{1F600}\';\n'
              '    let b: u8 = b\'z\';\n    let s = "h\\u{e9}!";\n    let r = b"G\\xFF";\n'
              '    let x: u8 = b\'\\xFF\';\n    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda *args,**kw: self.hover_at(client,main,text,*args,**kw)['contents']['value']
        self.assertEqual(value("'A'",inside=1),"```crux\n'A': char\n```\n\nUnicode scalar U+0041 (65).")
        self.assertIn('U+1F600 (128512)',value("'\\u{",inside=1))
        self.assertIn("b'z': u8",value("b'z'",inside=2))
        self.assertIn('Byte value 122 (0x7A)',value("b'z'",inside=2))
        site=self.hover_at(client,main,text,'"h',inside=1)
        self.assertIn('": StringView',site['contents']['value'])
        self.assertNotIn('std::string::',site['contents']['value'])
        self.assertIn('byte_len 4 ',site['contents']['value'])  # h + 2-byte U+00E9 + !
        self.assertEqual(site['range']['end']['character']-site['range']['start']['character'],10)
        # R6a.9g: byte string + `\xNN` byte literal.
        self.assertEqual(value('b"G',inside=2),'```crux\nb"G\\xFF": Slice<u8>\n```\n\nlen 2 (bytes, static).')
        self.assertIn('Byte value 255 (0xFF)',value("b'\\xFF'",inside=2))
        self.assertEqual(client.stop(),0)

    def test_stringview_type_name_hover(self):
        # c-debt-batch9 (R2.C row): the `StringView` type name hovers (old: none); an alias
        # (`as Text`) names its target.
        text=('module main;\nimport std::string::StringView;\nimport std::string::StringView as Text;\n\n'
              'fn size(t: StringView): usize {\n    return t.byte_len();\n}\n\n'
              'fn main(): i32 {\n    let s: Text = "ab";\n    return size(s) as i32;\n}\n')
        main=self.write('sv.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda *args,**kw: self.hover_at(client,main,text,*args,**kw)['contents']['value']
        # StringView slice 3 (sv-std3): hover + definition come from the std source (the leaf's
        # `ref struct` and its `///` block above the lang-item annotation), not a builtin text.
        got=value('StringView)',inside=2)
        self.assertTrue(got.startswith(STRING_VIEW_HOVER),got)
        self.assertIn('size 16, align 8',got)
        self.assertIn('Read-only view of well-formed UTF-8 bytes',got)
        self.assertTrue(value('Text =',inside=1).startswith(STRING_VIEW_HOVER))
        for needle in ('StringView)','Text ='):
            with self.subTest(needle=needle):
                index=text.index(needle)+1
                found=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
                                    'position':position(text,index,False)})
                found=found[0] if isinstance(found,list) else found
                self.assertTrue(found['uri'].endswith('/std/string/view.cx'),found)
        self.assertEqual(client.stop(),0)

    def test_stringview_hover_skips_declared_names(self):
        # c-debt-batch10 (batch9 nit): the alias name an import declares is no type site (old:
        # showed the type hover); a field label spelled `StringView` resolves to the field
        # (pinned, already so on old).
        text=('module main;\nimport std::string::StringView;\nimport std::string::StringView as Text;\n\n'
              'struct Tag {\n    StringView: i32;\n}\n\n'
              'fn main(): i32 {\n    let t = Tag { StringView: 1 };\n    let s: Text = "ab";\n'
              '    return t.StringView + s.byte_len() as i32;\n}\n')
        main=self.write('svd.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        def value(*args,**kw):
            got=self.hover_at(client,main,text,*args,**kw)
            return got['contents']['value'] if got else ''
        # sv-std3: the import alias links like any symbol import (`import alias Text =`).
        self.assertTrue(value('Text;',inside=1).startswith('```crux\nimport alias Text =\nmodule std::string::view'))
        self.assertNotIn('Read-only view',value('StringView: i32',inside=2))
        self.assertNotIn('Read-only view',value('StringView: 1',inside=2))
        self.assertTrue(value('Text =',inside=1).startswith(STRING_VIEW_HOVER))
        self.assertEqual(client.stop(),0)

    def test_stringview_hover_on_full_path(self):
        # c-debt-batch10 (batch9 Left): the import path's last segment and a qualified
        # `std::string::StringView` type hover the type (old: none); `string` stays none.
        text=('module main;\nimport std::string::StringView;\n\n'
              'fn size(t: std::string::StringView): usize {\n    return t.byte_len();\n}\n\n'
              'fn main(): i32 {\n    return size("ab") as i32;\n}\n')
        main=self.write('svp.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        def value(*args,**kw):
            got=self.hover_at(client,main,text,*args,**kw)
            return got['contents']['value'] if got else ''
        self.assertTrue(value('StringView;',inside=2).startswith(STRING_VIEW_HOVER))
        self.assertTrue(value('StringView)',inside=2).startswith(STRING_VIEW_HOVER))
        self.assertNotIn('Read-only view',value('string::',inside=2))
        self.assertEqual(client.stop(),0)

    def test_stringview_full_path_without_import(self):
        # c-debt-batch11 pinned no hover for `std::string::StringView` with no std.string import;
        # the checker resolves that path anyway (spec section 5) and, since slice 2c, the leaf
        # auto-loads on the name, so StringView slice 3 (sv-std3) hovers it from source.
        text=('module main;\n\n'
              'fn size(t: std::string::StringView): usize {\n    return t.byte_len();\n}\n\n'
              'fn main(): i32 {\n    return 0;\n}\n')
        main=self.write('svn.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        got=self.hover_at(client,main,text,'StringView)',inside=2)
        self.assertTrue((got['contents']['value'] if got else '').startswith(STRING_VIEW_HOVER),got)
        self.assertEqual(client.stop(),0)

    def test_raw_text_hover_and_semantic_tokens(self):
        # D561: a raw literal hovers as StringView (first line + closing run), and gets one
        # `string` semantic token per line.
        text=('module main;\n\nfn main(): i32 {\n    let r = """a "q" \\n""";\n'
              '    let m = """\n        one\n        two\n        """;\n    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda *args,**kw: self.hover_at(client,main,text,*args,**kw)['contents']['value']
        self.assertIn('"""a "q" \\n""": StringView',value('"""a',inside=1))
        self.assertIn('byte_len 8 (UTF-8, static, raw).',value('"""a',inside=1))  # no escapes
        multi=value('"""\n',inside=1)
        self.assertIn('```crux\n"""...""": StringView',multi)
        self.assertIn('byte_len 7 ',multi)  # "one\ntwo": indentation + closing line stripped
        full=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})
        strings=[(line,word) for line,_,word,kind,_ in self.decoded(client,text,full['data'])
                 if kind=='string']
        self.assertEqual(strings,[(3,'"""a "q" \\n"""'),(4,'"""'),(5,'        one'),
                                  (6,'        two'),(7,'        """')])
        # c-debt-batch2: a raw `\` is a plain byte, so the 77-byte cut does not stop at it.
        # Old: the `\` at byte 76 read as an escape, so the cut dropped it.
        long='"""'+'a'*73+'\\'+'b'*20+'"""'
        other=f'module main;\n\nfn main(): i32 {{\n    let w = {long};\n    return 0;\n}}\n'
        second=self.write('other.cx',other)
        client.open(second,other)
        client.diagnostics(second)
        got=self.hover_at(client,second,other,'"""a',inside=1)['contents']['value']
        self.assertIn('"""'+'a'*73+'\\..."""',got)
        self.assertEqual(client.stop(),0)

    def test_interpolated_text_hover_and_tokens(self):
        # `$"` / `$"""` hover as StringView; a constant literal shows its folded value + byte_len
        # (c-lsp-interp). Literal parts are string tokens per line (`{{` stays text), holes are
        # code: a text literal inside one is its own string token, a nested `$"` splits too.
        text=('module main;\n\nfn main(): i32 {\n    let s = $"he{"ll"}o {{x}}";\n'
              '    let m = $"""\n        a{"b"}\n        """;\n'
              '    let n = $"x{$"y{"z"}"}";\n    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda *args,**kw: self.hover_at(client,main,text,*args,**kw)['contents']['value']
        single=value('$"he',inside=1)
        self.assertIn('$"he{"ll"}o {{x}}": StringView',single)
        self.assertIn('Interpolated text, folded: byte_len 9 (UTF-8, static).\n\n```crux\n"hello {x}"\n```',single)
        hole=value('"ll"',inside=1)
        self.assertIn('```crux\n"ll": StringView\n```',hole)
        self.assertIn('byte_len 2',hole)
        multi=value('$"""\n',inside=1)
        self.assertIn('```crux\n$"""...""": StringView',multi)
        self.assertIn('Interpolated text (raw), folded: byte_len 2',multi)
        self.assertIn('"ab"',multi)
        self.assertIn('folded: byte_len 3',value('$"x',inside=1))
        self.assertIn('"xyz"',value('$"x',inside=1))
        # The nested literal's operands went with the outer fold: type only.
        self.assertIn('$"y{"z"}": StringView',value('$"y',inside=1))
        self.assertIn('constant holes fold',value('$"y',inside=1))
        full=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})
        strings=[(line,word) for line,_,word,kind,_ in self.decoded(client,text,full['data'])
                 if kind=='string']
        self.assertEqual(strings,[(3,'$"he'),(3,'"ll"'),(3,'o {{x}}"'),
                                  (4,'$"""'),(5,'        a'),(5,'"b"'),(6,'        """'),
                                  (7,'$"x'),(7,'$"y'),(7,'"z"'),(7,'"'),(7,'"')])
        self.assertEqual(client.stop(),0)

    def test_builtin_type_and_keyword_hover(self):
        # c-lsp-interp: builtin types, the `*` of `T*` in a type slot and the keywords `unsafe` /
        # `&raw` / `never` hover with one short doc; a dereference star and a borrow of a name
        # `raw` (`&raw;`, `&raw as T`, `&raw else`) do not.
        text=('module main;\n\nunsafe fn poke(p: u8*, v: u8) {\n    unsafe { *p = v; }\n}\n\n'
              'fn stop(): never {\n    while (true) {\n    }\n}\n\n'
              'fn main(): i32 {\n    var x: i32 = 1;\n    let q: const i32* = &raw x;\n'
              '    let c: char = \'a\';\n    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        hover=lambda *args,**kw: (self.hover_at(client,main,text,*args,**kw) or {}).get('contents',{}).get('value','')
        self.assertIn('```crux\ni32\n```\n\nSigned 32-bit integer: 4 bytes, align 4; -2147483648 to 2147483647.',
                      hover('i32 {',inside=0))
        self.assertIn('One Unicode scalar value: 4 bytes',hover('char =',inside=0))
        self.assertIn('Unsigned 8-bit integer',hover('u8)',inside=0))
        self.assertIn('```crux\nu8*\n```\n\nRaw pointer to `u8`: 8 bytes, align 8',hover('u8*',inside=2))
        self.assertIn('```crux\nconst i32*\n```',hover('i32* =',inside=3))
        self.assertIn('the pointee is read-only',hover('i32* =',inside=3))
        self.assertEqual(hover('*p =',inside=0),'')
        self.assertIn('does not return',hover('never',inside=0))
        # c-unsafe-ed: the fn and block forms hover their own text (was one keyword line).
        self.assertIn('```crux\nunsafe fn\n```\n\nDeclares a contract',hover('unsafe fn',inside=0))
        self.assertIn('```crux\nunsafe { }\n```\n\nBlock: the caller vouches',hover('unsafe {',inside=0))
        self.assertIn('the place\'s address as a raw pointer',hover('raw x',inside=0))
        self.assertEqual(client.stop(),0)
        # `&raw;` / `&raw as T` / `&raw else` borrow a name `raw`: no keyword hover (D595).
        other=('module main;\n\nfn main(): i32 {\n    let raw = 1;\n    let r = &raw;\n'
               '    let a = &raw as &i32;\n    let e = &raw else 0;\n    return 0;\n}\n')
        path=self.write('other.cx',other)
        client=self.client()
        client.open(path,other)
        for needle in ('raw;','raw as','raw else'):
            value=self.hover_at(client,path,other,needle,inside=0)
            self.assertNotIn('Keyword',(value or {}).get('contents',{}).get('value',''),needle)
        self.assertEqual(client.stop(),0)

    def test_builtin_hover_optional_pointer_and_hole(self):
        # c-lsp-interp review nits: the `*` of `T*?` says optional, a builtin type inside a `$"`
        # hole hovers its doc (not the outer literal).
        text=('module main;\n\nfn f(p: u8*?): i32 { return 0; }\n\n'
              'const X: i64 = 2;\n\nfn main(): i32 {\n    let s = $"v={X as i32}";\n    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        hover=lambda *args,**kw: (self.hover_at(client,main,text,*args,**kw) or {}).get('contents',{}).get('value','')
        star=hover('*?',inside=0)
        self.assertIn('```crux\nu8*?\n```\n\nOptional raw pointer to `u8`',star)
        self.assertNotIn('never null',star)
        self.assertIn('```crux\ni32\n```\n\nSigned 32-bit integer',hover('i32}',inside=1))
        self.assertEqual(client.stop(),0)

    def test_interpolated_text_folded_in_global(self):
        # c-lsp-interp review SHOULD: folded_text seeds global initialisers too. Globals are
        # E0901 today (target.cpp: no storage), so the checker never folds one: the hover is the
        # literal's type only, no stale / wrong fold.
        text=('module main;\n\nlet greeting: StringView = $"he{"ll"}o";\n\n'
              'fn main(): i32 { return 0; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertIn('E0901',[d.get('code') for d in client.diagnostics(main)['diagnostics']])
        value=self.hover_at(client,main,text,'$"he',inside=1)['contents']['value']
        self.assertNotIn('folded: byte_len',value)
        self.assertEqual(client.stop(),0)

    def test_interpolated_hole_names_hover_definition_tokens(self):
        # A name in a hole resolves like code (hover, definition, variable token); a runtime
        # hole (E0901) hovers its literal as type only.
        text=('module main;\n\nfn main(): i32 {\n    let count = 3;\n'
              '    let s = $"n={count}!";\n    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertIn('E0901',[d.get('code') for d in client.diagnostics(main)['diagnostics']])
        hover=self.hover_at(client,main,text,'count}',inside=1)['contents']['value']
        self.assertIn('count: i32',hover)
        where=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
                                                        'position':position(text,text.index('count}')+1,False)})
        where=where[0] if isinstance(where,list) else where
        self.assertEqual(where['range']['start'],{'line':3,'character':8})
        literal=self.hover_at(client,main,text,'$"n=',inside=1)['contents']['value']
        self.assertIn('$"n={count}!": StringView',literal)
        self.assertNotIn('folded',literal)
        full=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})
        line4=[(word,kind) for line,_,word,kind,_ in self.decoded(client,text,full['data']) if line==4]
        # (`s` itself: the E0901 stops the check before its binding is recorded.)
        self.assertEqual(line4,[('$"n=','string'),('count','variable'),('!"','string')])
        self.assertEqual(client.stop(),0)

    def test_generic_parameter_hover_and_tokens(self):
        # D559: generics are parsed only (E0901), but the parameter names hover with their
        # bounds / const type and get typeParameter tokens.
        text=('module main;\n\nfn pick<T: Hash + Eq, const N: usize>(a: i32): i32 { return a; }\n'
              'fn main(): i32 { return 0; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        codes=[d.get('code') for d in client.diagnostics(main)['diagnostics']]
        self.assertEqual(codes,['E0102'])
        value=lambda *args,**kw: self.hover_at(client,main,text,*args,**kw)['contents']['value']
        first=value('T:',inside=0)
        self.assertIn('```crux\nT: Hash + Eq\n```',first)
        self.assertIn('Type parameter of `pick`',first)
        self.assertIn('Const parameter of `pick`',value('N:',inside=0))
        self.assertIn('const N: usize',value('N:',inside=0))
        full=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})
        params=[(word,mods) for _,_,word,kind,mods in self.decoded(client,text,full['data'])
                if kind=='typeParameter']
        self.assertEqual(params,[('T',['declaration']),('N',['declaration','readonly'])])
        self.assertEqual(client.stop(),0)

    def test_generic_parameter_uses_hover_and_tokens(self):
        # c3 slice 3 (D468): uses of a checked fn's type parameter (signature + body) hover like
        # the declaration and get typeParameter tokens; a member named like it does not.
        text=('module main;\n\nstruct S { T: i32; }\n// unused: only the uses of T matter\n'
              'fn id<T>(x: T, s: &S): T { let y: T = move x; let _n = s.T; return move y; }\n'
              'fn main(): i32 { return 0; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual([d.get('code') for d in client.diagnostics(main)['diagnostics']],[])
        value=lambda *args,**kw: self.hover_at(client,main,text,*args,**kw)['contents']['value']
        self.assertIn('Type parameter of `id`.',value('T = move',inside=0))
        self.assertNotIn('E0901',value('T = move',inside=0))
        full=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})
        params=[(word,mods) for _,_,word,kind,mods in self.decoded(client,text,full['data'])
                if kind=='typeParameter']
        self.assertEqual(params,[('T',['declaration']),('T',[]),('T',[]),('T',[])])
        self.assertEqual(client.stop(),0)

    def test_generic_type_parameters_and_instances(self):
        # c-generic-editors: a generic struct / enum's parameters are checked (c5, D471): the
        # declaration and its uses in the body hover + get typeParameter tokens; an instance
        # type `Pair<u8, u64>` hovers with its arguments and layout.
        text=('module main;\n\nstruct Pair<A, B> { a: A; b: B; }\n'
              'enum Opt<T> { some { v: T }, none }\n'
              'fn first(p: Pair<u8, u64>): u8 { return p.a; }\n'
              'fn main(): i32 { let p = Pair<u8, u64> { a: 3, b: 4 }; let o: Opt<u8> = .none;'
              ' return first(p) as i32; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda *args,**kw: (self.hover_at(client,main,text,*args,**kw) or {}).get('contents',{}).get('value','')
        decl=value('A, B>',inside=0)
        self.assertIn('Type parameter of `Pair`.',decl)
        self.assertNotIn('E0901',decl)
        self.assertIn('Type parameter of `Pair`.',value('A; b',inside=0))
        self.assertIn('Type parameter of `Opt`.',value('T }',inside=0))
        instance=value('Pair<u8, u64>)',inside=1)
        self.assertIn('```crux\nmodule main\nstruct Pair<u8, u64>\n```',instance)
        self.assertIn('Instance `Pair<u8, u64>`: size 16, align 8',instance)
        self.assertIn('Instance `Pair<u8, u64>`: size 16',value('Pair<u8, u64> {',inside=1))
        self.assertIn('Instance `Opt<u8>`',value('Opt<u8> =',inside=1))
        self.assertNotIn('Instance',value('Pair<A',inside=1))
        full=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})
        params=[(line,word,mods) for line,_,word,kind,mods in self.decoded(client,text,full['data'])
                if kind=='typeParameter']
        self.assertEqual(params,[(2,'A',['declaration']),(2,'B',['declaration']),(2,'A',[]),(2,'B',[]),
                                 (3,'T',['declaration']),(3,'T',[])])
        self.assertEqual(client.stop(),0)

    def test_generic_alias_params_and_array_instance(self):
        # c-fmt-generics: a generic alias's parameters are checked (c5 slice 2, D474): hover says
        # so and uses up to its `;` get typeParameter tokens; an array arg `u8[4]` (no `;` in type
        # syntax) finds its instance; a struct's params stop at its closing `}` (real scope end).
        text=('module main;\n\nstruct Pair<A, B> { a: A; b: B; }\n'
              'type Twin<T> = Pair<T, T>;\n'
              'fn first(p: Pair<u8[4], u32>): u8 { return p.a[0]; }\n'
              'fn main(): i32 { let t: Twin<u8> = Pair<u8, u8> { a: 1, b: 2 };'
              ' let p = Pair<u8[4], u32> { a: [1, 2, 3, 4], b: 5 }; return first(p) as i32; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda *args,**kw: (self.hover_at(client,main,text,*args,**kw) or {}).get('contents',{}).get('value','')
        decl=value('T> =',inside=0)
        self.assertIn('Type parameter of `Twin`.',decl)
        self.assertNotIn('E0901',decl)
        self.assertIn('Type parameter of `Twin`.',value('T, T>',inside=0))
        array=value('Pair<u8[4], u32>)',inside=1)
        self.assertIn('struct Pair<u8[4], u32>',array)
        self.assertIn('Instance `Pair<u8[4], u32>`: size 8, align 4',array)
        full=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})
        params=[(line,word,mods) for line,_,word,kind,mods in self.decoded(client,text,full['data'])
                if kind=='typeParameter']
        self.assertEqual(params,[(2,'A',['declaration']),(2,'B',['declaration']),(2,'A',[]),(2,'B',[]),
                                 (3,'T',['declaration']),(3,'T',[]),(3,'T',[])])
        self.assertEqual(client.stop(),0)

    def test_projection_hover_and_generic_param_definition(self):
        # c-fmt-generics2: `T.Item` hovers the projection, its bound interface and the type each
        # impl resolves it to; go-to-def on a generic param use (fn / struct / enum / alias)
        # lands on the param's declaration.
        text=('module main;\n\ninterface Source { type Item; fn get(self: &Self): Self.Item; }\n'
              'struct Bytes impl Source { v: u8; }\n'
              'type Bytes.Item = u8;\n'
              'fn Bytes.get(self: &Bytes): u8 { return self.v; }\n'
              'fn pull<T: Source>(s: &T): T.Item { return s.get(); }\n'
              'struct Pair<A, B> { a: A; b: B; }\n'
              'enum Opt<E> { some { v: E }, none }\n'
              'type Twin<W> = Pair<W, W>;\n'
              'fn second(p: Pair<Opt<u8>, u32>): u32 { return p.b; }\n'
              'fn main(): i32 { let b = Bytes { v: 7 }; return pull(&b) as i32; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda *args,**kw: (self.hover_at(client,main,text,*args,**kw) or {}).get('contents',{}).get('value','')
        item=value('Item {',inside=0)
        self.assertIn('```crux\nT.Item\n```',item)
        self.assertIn('declared by bound `Source`',item)
        self.assertIn('- `Bytes`: `u8`',item)
        self.assertIn('Type parameter of `pull`.',value('T.Item',inside=0))
        # A nominal arg is keyed qualified, written bare: the instance (and its layout) is found.
        self.assertIn('Instance `Pair<Opt<u8>, u32>`: size',value('Pair<Opt',inside=1))
        def definition(needle,declared,inside=0):
            at=text.index(needle)+inside
            got=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
                                                         'position':position(text,at,False)})
            self.assertIsNotNone(got,needle)
            self.assertEqual(got['range']['start'],position(text,text.index(declared),False),needle)
        definition('T.Item','T: Source')
        definition('&T)','T: Source',1)
        definition('A; b','A, B>')
        definition('B; }','B> {')
        definition('E }','E> {')
        definition('W, W>','W> =')
        definition('Item {','Item;') # c-generic-methods: the bound's `type Item;`
        self.assertEqual(client.stop(),0)

    def test_projection_unknown_name_definition_and_qualified_instances(self):
        # c-generic-methods (c-fmt-generics2 review nits): `T.Itme` (no bound declares it) hovers
        # as unknown; go-to-def on `Item` of `T.Item` lands on the bound's `type Item;`; instance
        # keys compare qualified, so `util::Opt<u8>` and `Opt<u8>` args find their own instance.
        self.write('util.cx','module util;\npub enum Opt<E> { some { v: E }, none }\n')
        text=('module main;\nimport util;\n\ninterface Source { type Item; fn get(self: &Self): Self.Item; }\n'
              'fn pull<T: Source>(s: &T): T.Item { return s.get(); }\n'
              'fn typo<T: Source>(s: &T): T.Itme { return s.get(); }\n'
              'struct Pair<A, B> { a: A; b: B; }\n'
              'enum Opt<E> { some { v: E, w: u64 }, none }\n'
              'fn far(p: Pair<util::Opt<u8>, u8>): u8 { return p.b; }\n'
              'fn near(p: Pair<Opt<u8>, u8>): u8 { return p.b; }\n'
              'fn main(): i32 { return 0; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        value=lambda *args,**kw: (self.hover_at(client,main,text,*args,**kw) or {}).get('contents',{}).get('value','')
        typo=value('Itme {',inside=0)
        self.assertIn('Unknown associated type `Itme`',typo)
        self.assertNotIn('declared by bound',typo)
        far=value('Pair<util',inside=1)
        near=value('Pair<Opt',inside=1)
        self.assertIn('Instance `Pair<util::Opt<u8>, u8>`: size',far)
        self.assertIn('Instance `Pair<Opt<u8>, u8>`: size',near)
        self.assertNotEqual(far.split('Instance')[1],near.split('Instance')[1].replace('Pair<Opt','Pair<util::Opt'))
        at=text.index('Item {')
        got=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
                                                     'position':position(text,at,False)})
        self.assertIsNotNone(got)
        self.assertEqual(got['range']['start'],position(text,text.index('Item;'),False))
        self.assertIsNone(client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
            'position':position(text,text.index('Itme {'),False)}))
        self.assertEqual(client.stop(),0)

    def test_generic_dtor_note_keeps_nested_bound(self):
        # c-debt-batch2 (c-raw-mem-ed4 row): the owner note's parameter list ends at the `>`
        # matching its `<`, not at a nested bound's `>`. Old: `Wrap<T: Show<u8>`.
        text=('module main;\n\ninterface Show { }\nstruct Wrap<T: Show<u8>> { item: T; }\n'
              'drop fn Wrap(self: &mut Self) { }\n\nfn main(): i32 {\n    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        client.diagnostics(main)
        got=(self.hover_at(client,main,text,'Wrap(self') or {}).get('contents',{}).get('value','')
        self.assertIn('Destructor of generic `Wrap<T: Show<u8>>`',got)
        # c-debt-batch3: a `>` inside a comment in the list is no closer (parser tokens).
        # Old: `Wrap<T /* a >`.
        commented=text.replace('Wrap<T: Show<u8>>','Wrap<T /* a > b */>')
        self.assertEqual(self.recheck(client,main,commented,2),[])
        got=(self.hover_at(client,main,commented,'Wrap(self') or {}).get('contents',{}).get('value','')
        self.assertIn('Destructor of generic `Wrap<T /* a > b */>`',got)
        # is1-c3 (c-debt-batch3 nit): `>=` / `>>=` tokens compare, they close nothing.
        # Old: `Wrap<T, N: usize = 2 >`.
        compared=text.replace('Wrap<T: Show<u8>>','Wrap<T, N: usize = 2 >= 1>')
        self.recheck(client,main,compared,3)
        got=(self.hover_at(client,main,compared,'Wrap(self') or {}).get('contents',{}).get('value','')
        self.assertIn('Destructor of generic `Wrap<T, N: usize = 2 >= 1>`',got)
        self.assertEqual(client.stop(),0)

    def test_generic_dtor_self_and_alias_call_navigation(self):
        # c-raw-mem-ed4 (D480, D482, D483): `drop fn Holder(..)` hovers its per-instance note,
        # goes to the struct and nests under it as `drop`; `Self` in a method hovers the
        # parametric instance and goes to the owner (`Self.make` to the method too);
        # `Twin<u8>.make()` goes to the alias and the target's method. Old: no hover / link.
        text=('module main;\n\nstruct Holder<T> { item: T; n: i32; }\n'
              'drop fn Holder(self: &mut Self) { }\n'
              'struct Pair<A, B> { a: A; b: B; n: i32; }\ntype Twin<T> = Pair<T, T>;\n'
              'fn Pair.make(a: A, b: B): Self { let p: Self = Self { a: move a, b: move b, n: 1 }; return move p; }\n'
              'fn Pair.twice(a: A, b: B): i32 { let p = Self.make(move a, move b); return p.n * 2; }\n'
              'fn main(): i32 { let h = Holder<u8> { item: 1, n: 2 }; let t = Twin<u8>.make(3, 4);'
              ' return h.n + (t.b as i32); }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda *args,**kw: (self.hover_at(client,main,text,*args,**kw) or {}).get('contents',{}).get('value','')
        def definition(needle,declared):
            got=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
                'position':position(text,text.index(needle)+1,False)})
            self.assertIsNotNone(got,needle)
            self.assertEqual(got['range']['start']['line'],position(text,text.index(declared),False)['line'],needle)
        self.assertIn('Destructor of generic `Holder<T>`: runs per instance',value('Holder(self'))
        definition('Holder(self','struct Holder')
        self.assertIn('`Self` here is `Holder<T>`',value('Self) {'))
        self.assertIn('`Self` here is `Pair<A, B>`',value('Self = Self'))
        self.assertIn('`Self` here is `Pair<A, B>`',value('Self.make'))
        definition('Self {','struct Pair')
        definition('Self.make','struct Pair')
        definition('make(move','fn Pair.make')
        definition('Twin<u8>.make','type Twin')
        definition('make(3','fn Pair.make')
        symbols=client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(main)}})
        tree={s['name']:[c['name'] for c in s.get('children',[])] for s in symbols[0]['children']}
        self.assertEqual(tree.get('Holder'),['item','n','drop'],tree)
        self.assertEqual(client.stop(),0)

    def test_c5_slice7_const_params_literal_inference_enum_dtors(self):
        # c-c5g-ed (D484-D486, D-C101): const params hover `const N: usize`, instances of a
        # const-generic type hover their layout, an inferred literal hovers its instance, and
        # `drop fn Opt(..)` on an enum hovers / nests like a struct dtor.
        text=('module main;\n\nstruct Buf<T, const N: usize> { items: T[N]; len: u8; }\n'
              'struct Pair<A, B> { a: A; b: B; }\n'
              'enum Res { open { id: i32 }, closed }\n'
              'drop fn Res(self: &mut Res) { }\n'
              'enum Opt<T> { some { v: T }, none }\n'
              'drop fn Opt(self: &mut Self) { }\n'
              'fn main(): i32 { let b = Buf<u8, 4> { items: [1, 2, 3, 4], len: 4 };\n'
              '    let p = Pair { a: 1 as u8, b: 2 };\n'
              '    let r = Res.closed; let o = Opt<u8>.none;\n'
              '    return (b.len as i32) + (p.a as i32);\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda *args,**kw: (self.hover_at(client,main,text,*args,**kw) or {}).get('contents',{}).get('value','')
        # Old: `N` hovered "Not checked yet (E0901)", its `T[N]` use nothing.
        self.assertIn('const N: usize\n```\n\nConst parameter of `Buf`.',value('N: usize',inside=0))
        self.assertNotIn('E0901',value('N: usize',inside=0))
        self.assertIn('const N: usize',value('N]',inside=0))
        self.assertIn('Type parameter of `Buf`.',value('T[N]',inside=0))
        self.assertIn('struct Buf<u8, 4>',value('Buf<u8, 4>'))
        self.assertIn('Instance `Buf<u8, 4>`: size 5, align 1',value('Buf<u8, 4>'))
        # Old: the bare literal hovered `struct Pair`.
        self.assertIn('struct Pair<u8, i32>\n```',value('Pair { a: 1 as'))
        self.assertIn('let p: main::Pair<u8, i32>',value('p = Pair'))
        self.assertIn('Destructor of `Res`.',value('Res(self'))
        self.assertIn('Destructor of generic `Opt<T>`: runs per instance',value('Opt(self'))
        self.assertIn('`Self` here is `Opt<T>`',value('Self) {'))
        # Old: enum destructors had no symbol (struct ones nest as `drop`, D-C100).
        symbols=client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(main)}})
        tree={s['name']:[c['name'] for c in s.get('children',[])] for s in symbols[0]['children']}
        self.assertEqual(tree.get('Res'),['open','closed','drop'],tree)
        self.assertEqual(tree.get('Opt'),['some','none','drop'],tree)
        tokens=client.result('textDocument/semanticTokens/full',{'textDocument':{'uri':uri(main)}})
        self.assertTrue(tokens and tokens.get('data'))
        self.assertEqual(client.stop(),0)

    def test_unsafe_safety_hint_block_comment_and_expression_block(self):
        # c-debt-batch4 (D-C109): a `/* SAFETY: */` block comment right above counts, and so
        # do the comment lines above the line of an expression block (`let v = unsafe {`).
        text=('module main;\n\n'
              'fn main(): i32 {\n    var a: i32 = 1;\n'
              '    /* SAFETY: block\n       comment. */\n    unsafe {\n    }\n'
              '    // SAFETY: line above the let.\n    let v = unsafe { a };\n'
              '    let w = unsafe { a };\n'
              # c-debt-batch5 (batch4 review nit): a `/*` inside the comment is no opener (old:
              # rfind took `src/*.c` -> "No SAFETY"), and a text ending in `*/` is no comment.
              '    /* SAFETY: p is valid,\n       see src/*.c */\n    unsafe {\n    }\n'
              '    let s = "/* SAFETY: */";\n    unsafe {\n    }\n'
              # c-fmt-newline nit: a block comment closing on the block's own line counts
              # (old: the prefix scan stopped at line start, left it open -> "No SAFETY").
              '    /* SAFETY: closes on\n     */ unsafe {\n    }\n'
              # is1-c4 review nit: a one-line `/* SAFETY: .. */ unsafe {` starting its line
              # counts (old scan stopped at line start, missed it); code before it does not.
              '    /* SAFETY: one line */ unsafe {\n    }\n'
              '    a = 2; /* SAFETY: after code */ unsafe {\n    }\n'
              '    return v + w;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        client.diagnostics(main)
        hover=lambda *args,**kw: (self.hover_at(client,main,text,*args,**kw) or {}).get('contents',{}).get('value','')
        self.assertIn('Its `// SAFETY:` comment says why they hold.',hover('unsafe {',inside=0))
        self.assertIn('Its `// SAFETY:` comment says why they hold.',hover('unsafe {',occurrence=1,inside=0))
        self.assertIn('No `// SAFETY:` comment above it',hover('unsafe {',occurrence=2,inside=0))
        self.assertIn('Its `// SAFETY:` comment says why they hold.',hover('unsafe {',occurrence=3,inside=0))
        self.assertIn('No `// SAFETY:` comment above it',hover('unsafe {',occurrence=4,inside=0))
        self.assertIn('Its `// SAFETY:` comment says why they hold.',hover('unsafe {',occurrence=5,inside=0))
        self.assertIn('Its `// SAFETY:` comment says why they hold.',hover('unsafe {',occurrence=6,inside=0))
        self.assertIn('No `// SAFETY:` comment above it',hover('unsafe {',occurrence=7,inside=0))
        self.assertEqual(client.stop(),0)

    def test_unsafe_block_safety_hint_and_from_utf8_unchecked_hover(self):
        # c-unsafe-ed (H2.5 ch. 14): an `unsafe { }` hover says whether a `// SAFETY:` comment
        # sits right above it; `StringView.from_utf8_unchecked` (any alias) hovers its contract.
        self.write('docs/manual/13-diagnostics.md','# stub\n')
        text=('module main;\nimport std::string::StringView as Text;\n\n'
              'fn main(): i32 {\n    var bytes: u8[2] = [72, 105];\n    let view = bytes[0..2];\n'
              '    // SAFETY: "Hi" is ASCII.\n    // (two comment lines)\n'
              '    unsafe {\n        let n = Text.from_utf8_unchecked(view).byte_len();\n'
              '        if (n != 2) { return 1; }\n    }\n\n'
              '    unsafe {\n    }\n    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        hover=lambda *args,**kw: (self.hover_at(client,main,text,*args,**kw) or {}).get('contents',{}).get('value','')
        self.assertIn('Its `// SAFETY:` comment says why they hold.',hover('unsafe {',inside=0))
        self.assertIn('No `// SAFETY:` comment above it',hover('unsafe {',occurrence=1,inside=0))
        got=hover('from_utf8_unchecked')
        self.assertIn('unsafe fn StringView.from_utf8_unchecked(bytes: Slice<u8>): StringView',got)
        self.assertIn('Contract: `bytes` is well-formed UTF-8',got)
        self.assertIn('14-unsafe-raw-memory.md#views-from-raw-parts',got)
        # D-C103 nit: a `/// SAFETY:` doc comment is not the SAFETY comment; a receiver that is
        # not StringView (a plain value) gets no contract hover.
        other=('module main;\n\nfn main(): i32 {\n    var bytes: u8[2] = [72, 105];\n'
               '    /// SAFETY: doc comment only.\n    unsafe {\n'
               '        let n = bytes.from_utf8_unchecked(bytes);\n    }\n    return 0;\n}\n')
        second=self.write('other.cx',other)
        client.open(second,other)
        client.diagnostics(second)
        self.assertIn('No `// SAFETY:` comment above it',
                      (self.hover_at(client,second,other,'unsafe {',inside=0) or {}).get('contents',{}).get('value',''))
        self.assertNotIn('Contract:',
                         (self.hover_at(client,second,other,'from_utf8_unchecked') or {}).get('contents',{}).get('value',''))
        # c-debt-batch1 (is1-c12 nits): `////` is a plain comment, so it can be the SAFETY
        # comment; a `::` path receiver is E0110 in the checker, so it gets no contract hover.
        third=('module main;\n\nfn main(): i32 {\n    var bytes: u8[2] = [72, 105];\n'
               '    let view = bytes[0..2];\n'
               '    //// SAFETY: plain comment.\n    unsafe {\n'
               '        let n = std::string::StringView.from_utf8_unchecked(view);\n'
               '    }\n    return 0;\n}\n')
        path3=self.write('third.cx',third)
        client.open(path3,third)
        client.diagnostics(path3)
        self.assertIn('Its `// SAFETY:` comment says why they hold.',
                      (self.hover_at(client,path3,third,'unsafe {',inside=0) or {}).get('contents',{}).get('value',''))
        self.assertNotIn('Contract:',
                         (self.hover_at(client,path3,third,'from_utf8_unchecked') or {}).get('contents',{}).get('value',''))
        # c-debt-batch2: a member receiver (`x.StringView`) is not the builtin either.
        fourth=('module main;\nimport std::string::StringView;\n\nfn main(): i32 {\n'
                '    var bytes: u8[2] = [72, 105];\n    let view = bytes[0..2];\n'
                '    // SAFETY: test.\n    unsafe {\n'
                '        let n = bytes.StringView.from_utf8_unchecked(view);\n'
                '    }\n    return 0;\n}\n')
        path4=self.write('fourth.cx',fourth)
        client.open(path4,fourth)
        client.diagnostics(path4)
        self.assertNotIn('Contract:',
                         (self.hover_at(client,path4,fourth,'from_utf8_unchecked') or {}).get('contents',{}).get('value',''))
        self.assertEqual(client.stop(),0)

    def test_unsafe_block_snippet_completion(self):
        # c-unsafe-ed: a snippet client gets `unsafe { }` with its `// SAFETY:` comment line.
        for snippets in (True,False):
            client,path=self.completion_client(snippets=snippets)
            items=self.complete(client,path,'    uns|')['items']
            found=[i for i in items if i['label']=='unsafe { }']
            self.assertIn('unsafe',[i['label'] for i in items])
            if snippets:
                self.assertEqual(len(found),1,items)
                self.assertEqual(found[0]['insertTextFormat'],2)
                self.assertTrue(found[0]['insertText'].startswith('// SAFETY: ${1:'),found[0])
                self.assertIn('\nunsafe {\n\t$0\n}',found[0]['insertText'])
            else:
                self.assertEqual(found,[])
            self.assertEqual(client.stop(),0)

    def test_inferred_literal_hover_nested_instance_args(self):
        # c-unsafe-ed (c-c5g-ed review nit): the inferred literal's hover comes from the
        # instance's args, so a nested generic arg shows whole.
        text=('module main;\n\nstruct Holder<T> { v: T; }\nstruct Pair<A, B> { a: A; b: B; }\n'
              'fn main(): i32 {\n    let h = Holder<u8> { v: 1 };\n'
              '    let p = Pair { a: move h, b: 2 };\n    return p.b;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        shown=(self.hover_at(client,main,text,'Pair { a:') or {}).get('contents',{}).get('value','')
        self.assertIn('struct Pair<main::Holder<u8>, i32>\n```',shown)
        self.assertEqual(client.stop(),0)

    def test_generic_type_methods_navigation(self):
        # c-generic-methods (c5 slice 3, D476): methods on generic types hover with the instance's
        # args at the call site, go to `fn Pair.m`, complete after `p.` and nest under `Pair`.
        text=('module main;\n\nstruct Pair<A, B> { a: A; b: B; }\n'
              'fn Pair.swap(self: Self, x: B): Pair<B, A> { return Pair<B, A> { a: move x, b: move self.a }; }\n'
              'fn Pair.make(a: A, b: B): Pair<A, B> { return Pair<A, B> { a: move a, b: move b }; }\n'
              'fn main(): i32 {\n    let p = Pair<u8, u64>.make(1, 2);\n'
              '    let q = p.swap(3);\n    return q.b as i32;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda *args,**kw: (self.hover_at(client,main,text,*args,**kw) or {}).get('contents',{}).get('value','')
        def definition(needle,declared):
            got=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
                'position':position(text,text.index(needle)+1,False)})
            self.assertIsNotNone(got,needle)
            self.assertEqual(got['range']['start']['line'],position(text,text.index(declared),False)['line'],needle)
        definition('swap(3','fn Pair.swap')
        definition('make(1','fn Pair.make')
        symbols=client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(main)}})
        tree={s['name']:[c['name'] for c in s.get('children',[])] for s in symbols[0]['children']} \
            if symbols and symbols[0]['name']=='main' and 'children' in symbols[0] else \
            {s['name']:[c['name'] for c in s.get('children',[])] for s in symbols}
        self.assertIn('swap',tree.get('Pair',[]),tree)
        self.assertIn('make',tree.get('Pair',[]),tree)
        swap=value('swap(3')
        self.assertIn('fn Pair.swap(self: main::Pair<A, B>, x: B): main::Pair<B, A>',swap)
        self.assertIn('At this call: `Pair<u8, u64>.swap(self: main::Pair<u8, u64>, x: u64): '
                      'main::Pair<u64, u8>`',swap)
        make=value('make(1')
        self.assertIn('At this call: `Pair<u8, u64>.make(a: u8, b: u64): main::Pair<u8, u64>`',make)
        self.assertNotIn('At this call',value('Pair.make(a',inside=6))   # the declaration itself
        edited=text.replace('p.swap(3);','p.;')
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(main),'version':2},
                                                'contentChanges':[{'text':edited}]})
        got=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
            'position':position(edited,edited.index('p.;')+2,False)})
        labels={i['label'] for i in got['items']}
        self.assertTrue({'a','b','swap'}<=labels,labels)
        self.assertEqual(client.stop(),0)

    def test_generic_method_own_params_and_imported_bound(self):
        # c-static-assert-ed (c-generic-methods review nits): `fn Pair.map<U>` keeps its "At this
        # call" line (name lookup strips `<U>`); `T.Item` with an imported bound hovers the bound
        # and goes to its `type Item;` in the other file (was units[0] only -> null).
        src=self.write('src.cx','module src;\npub interface Source { type Item; fn get(self: &Self): Self.Item; }\n')
        text=('module main;\nimport src;\n\nstruct Pair<A, B> { a: A; b: B; }\n'
              'fn Pair.map<U>(self: Self, u: U): U { return move u; }\n'
              'fn pull<T: src::Source>(s: &T): T.Item { return s.get(); }\n'
              'fn main(): i32 {\n    let p = Pair<u8, u64> { a: 1, b: 2 };\n'
              '    let n: i32 = 3;\n    return p.map(n);\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda *args,**kw: (self.hover_at(client,main,text,*args,**kw) or {}).get('contents',{}).get('value','')
        mapped=value('map(n')
        self.assertIn('At this call: `Pair<u8, u64>.map(self: main::Pair<u8, u64>, u: U): U`',mapped)
        self.assertIn('declared by bound `Source`',value('Item {',inside=0))
        got=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
            'position':position(text,text.index('Item {'),False)})
        self.assertIsNotNone(got)
        self.assertEqual(got['uri'],uri(src))
        self.assertEqual(client.stop(),0)

    def test_projection_bound_nested_module_and_interface_identity(self):
        # c-static-assert-ed review nits: a `geo::Show` bound (alias of nested `shapes::geometry`)
        # declares `T.Item` (was a `module.name + "."` compare); "Per impl" lists impls of that interface
        # only, not of a same-named `Show` in another module (was a last-segment compare).
        geo=self.write('shapes/geometry.cx','module shapes::geometry;\npub interface Show { type Item; fn get(self: &Self): Self.Item; }\n'
                   'pub struct Holder impl Show { pub v: i32; }\n'
                   'type Holder.Item = i32;\n'
                   'pub fn Holder.get(self: &Holder): i32 { return self.v; }\n')
        self.write('other.cx','module other;\npub interface Show { type Item; fn get(self: &Self): Self.Item; }\n'
                   'pub struct Thing impl Show { pub v: u8; }\n'
                   'type Thing.Item = u8;\n'
                   'pub fn Thing.get(self: &Thing): u8 { return self.v; }\n')
        text=('module main;\nimport shapes::geometry as geo;\nimport other;\n\n'
              'fn pull<T: geo::Show>(s: &T): T.Item { return s.get(); }\n'
              'fn main(): i32 { return 0; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        item=(self.hover_at(client,main,text,'Item {',inside=0) or {}).get('contents',{}).get('value','')
        self.assertIn('declared by bound `Show`',item)
        self.assertIn('- `Holder`: `i32`',item)
        self.assertNotIn('Thing',item)
        got=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
            'position':position(text,text.index('Item {'),False)})
        self.assertIsNotNone(got)
        self.assertEqual(got['uri'],uri(geo))
        self.assertEqual(client.stop(),0)

    def test_layout_query_hover_and_static_assert_symbols(self):
        # c-static-assert-ed3: size_of / align_of / offset_of hover the folded usize for the
        # target; static_assert hovers that it held; module static_asserts are outline items.
        text=('module main;\nimport std::memory;\n\nstruct Pair {\n    a: u8;\n    b: u32;\n}\n\n'
              'struct Outer {\n    p: Pair;\n    c: u64;\n}\n\n'
              'static_assert(memory::size_of<Pair>() == 8, "pair size");\n\n'
              'fn sz<T>(): usize {\n    return memory::size_of<T>();\n}\n\n'
              'fn main(): i32 {\n    let n = memory::align_of<Outer>();\n'
              '    let o = memory::offset_of<Outer>(.p.b);\n'
              '    static_assert(memory::offset_of<Outer>(.c) == 8, "c offset");\n'
              '    return (n + o + sz<Pair>()) as i32;\n}\n')
        main=self.write('main.cx',text)
        client=self.client(options={'crux':{'target':'windows-x64'}})
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda needle,occurrence=0:(self.hover_at(client,main,text,needle,occurrence=occurrence) or {}).get('contents',{}).get('value','')
        size=value('size_of<Pair>')
        self.assertIn('memory::size_of<Pair>()',size)
        self.assertIn('**8**',size)
        self.assertIn("windows-x64",size)
        self.assertIn('**8**',value('align_of<Outer>'))
        self.assertIn('**4**',value('offset_of<Outer>(.p.b)'))
        self.assertIn('per instance',value('size_of<T>'))
        held=value('static_assert(memory::size_of')
        self.assertIn('condition holds',held)
        self.assertIn('condition holds',value('static_assert(memory::offset_of'))
        # c-raw-mem-ed4: a block static_assert keeps its folded condition, so the query inside
        # hovers its value too (old: cleared to `true`, no hover).
        self.assertIn('**8**',value('offset_of<Outer>(.c)'))
        symbols=client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(main)}})
        items=[(s['name'],s.get('detail')) for s in symbols[0]['children']]
        self.assertIn(('static_assert','"pair size"'),items)
        self.assertEqual(client.stop(),0)

    def test_offset_of_path_and_generic_impl_definition(self):
        # c-static-assert-ed4: each `.f` of an offset_of path goes to its field; a method call on
        # a generic struct instance (`b.score()`, `struct Holder<T> impl Score`) goes to `fn Holder.score`.
        text=('module main;\nimport std::memory;\n\n'
              'interface Score { fn score(self: &Self): i32; }\n'
              'struct Pair {\n    a: u8;\n    b: u32;\n}\n\n'
              'struct Outer {\n    p: Pair;\n    c: u64;\n}\n\n'
              'struct Holder<T> impl Score { item: T; n: i32; }\n'
              'fn Holder.score(self: &Self): i32 { return self.n; }\n\n'
              'static_assert(memory::offset_of<Outer>(.c) == 8, "c offset");\n\n'
              'fn total<T: Score>(x: &T): i32 { return x.score(); }\n'
              'fn main(): i32 {\n    let o = memory::offset_of<Outer>(.p.b);\n'
              '    let bx = Holder<u8> { item: 1, n: 2 };\n'
              '    return (o as i32) + bx.score() + total(&bx);\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        def target(needle,inside=1):
            got=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
                'position':position(text,text.index(needle)+inside,False)})
            self.assertIsNotNone(got,needle)
            self.assertEqual(got['uri'],uri(main))
            return got['range']['start']
        self.assertEqual(target('p.b)',0),position(text,text.index('p: Pair'),False))
        self.assertEqual(target('b)',0),position(text,text.index('b: u32'),False))
        self.assertEqual(target('c) ==',0),position(text,text.index('c: u64'),False))
        self.assertEqual(target('score() +'),position(text,text.index('score(self: &Self): i32 { return'),False))
        # A bound call `x.score()` on `T: Score`: the requirement first, then each impl method.
        got=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
            'position':position(text,text.index('score(); }')+1,False)})
        self.assertEqual([g['range']['start'] for g in got],
                         [position(text,text.index('score(self: &Self): i32; }'),False),
                          position(text,text.index('score(self: &Self): i32 { return'),False)])
        hover=self.hover_at(client,main,text,'score(); }')['contents']['value']
        self.assertIn('fn score',hover)
        self.assertEqual(client.stop(),0)

    def test_static_interface_call_hover_and_definition(self):
        # R4-1 slice 3: `T.make(..)` / `T.Maker.make(..)` on a type param hover the requirement
        # and go to it, then the impl (old: no symbol there, the static call was not indexed).
        text=('module main;\n\n'
              'interface Maker { fn make(v: i32): Self; fn get(self: &Self): i32; }\n'
              'struct S impl Maker { x: i32; }\n'
              'fn S.make(v: i32): S { return S { x: v }; }\n'
              'fn S.get(self: &S): i32 { return self.x; }\n\n'
              'fn build<T: Maker>(): i32 { return T.make(1).get() + T.Maker.make(2).get(); }\n'
              'fn main(): i32 { return build<S>(); }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        for needle in ('make(1)','make(2)'):
            got=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
                'position':position(text,text.index(needle)+1,False)})
            self.assertIsNotNone(got,needle)
            starts=[g['range']['start'] for g in (got if isinstance(got,list) else [got])]
            self.assertEqual(starts[0],position(text,text.index('make(v: i32): Self'),False),needle)
            self.assertIn(position(text,text.index('make(v: i32): S {'),False),starts,needle)
            hover=self.hover_at(client,main,text,needle)['contents']['value']
            self.assertIn('fn make(v: i32): Self',hover,needle)
        self.assertEqual(client.stop(),0)

    def test_memory_byte_operation_hovers(self):
        # c-static-assert-ed4: H2.3b `memory::bitcast` / `transmute` / `bytes_of` / `bytes_of_mut` /
        # `zeroed` / `read_from` hover their signature + rule (none before: no symbol there).
        text=('module main;\nimport std::memory;\n\n'
              'fn main(): i32 {\n    var w: u32 = memory::bitcast<u32>(1.0 as f32);\n'
              '    var f: f32 = 0.0;\n    unsafe {\n        f = memory::transmute<f32>(w);\n    }\n'
              '    let z = memory::zeroed<u64>();\n'
              '    let b = memory::bytes_of(&z);\n'
              '    let r = memory::read_from<u16>(b, 1);\n'
              '    let m = memory::bytes_of_mut(&mut w);\n'
              '    return r as i32;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda needle:(self.hover_at(client,main,text,needle) or {}).get('contents',{}).get('value','')
        self.assertIn('memory::bitcast<U>(v: T): U',value('bitcast<'))
        self.assertIn('E0830',value('transmute<'))
        self.assertIn('all-zero',value('zeroed<'))
        self.assertIn('Slice<u8>',value('bytes_of(&z'))
        self.assertIn('SliceMut<u8>',value('bytes_of_mut('))
        self.assertIn('P0006',value('read_from<'))
        self.assertEqual(client.stop(),0)

    def test_byte_operation_hover_follows_renamed_reexports(self):
        self.write('facade.cx', 'module facade;\n'
                   'pub import std::memory::transmute as bitcast;\n'
                   'pub import std::memory::transmute as cast;\n'
                   'pub import std::memory::bitcast as transmute;\n'
                   'pub import ordinary::custom as zeroed;\n')
        self.write('ordinary.cx', 'module ordinary;\n'
                   '/// Ordinary implementation.\npub fn custom(v: i32): i32 { return v; }')
        text = ('module main;\nimport facade;\nfn main(): i32 {\n'
                '    unsafe {\n'
                '        let a = facade::bitcast<u32>(1.0 as f32);\n'
                '        let b = facade::cast<u32>(1.0 as f32);\n'
                '    }\n'
                '    let c = facade::transmute<u32>(1.0 as f32);\n'
                '    return facade::zeroed(1);\n}\n')
        main = self.write('main.cx', text)
        client = self.client()
        client.open(main, text)
        self.assertEqual(errors(client.diagnostics(main)), [])
        def hover(needle):
            value = self.hover_at(client, main, text, needle, inside=len('facade::') + 1)
            return (value or {}).get('contents', {}).get('value', '')
        for needle in ('facade::bitcast<', 'facade::cast<'):
            detail = hover(needle)
            self.assertIn('memory::transmute<U>', detail)
            self.assertIn('E0830', detail)
            self.assertNotIn('E0832', detail)
        detail = hover('facade::transmute<')
        self.assertIn('memory::bitcast<U>', detail)
        self.assertIn('E0832', detail)
        self.assertNotIn('E0830', detail)
        detail = hover('facade::zeroed(')
        self.assertIn('Ordinary implementation.', detail)
        self.assertNotIn('all-zero', detail)
        self.assertEqual(client.stop(), 0)

    def test_user_memory_module_keeps_own_hover(self):
        # c-raw-mem-ed (ed4 nit): `memory::bitcast` of a user module bound as `memory` hovers
        # the user function, not the std::memory byte-operation doc (old: std doc).
        self.write('memory.cx','module memory;\n/// Own bitcast.\npub fn bitcast(v: i32): i32 { return v; }\n')
        text='module main;\nimport memory;\n\nfn main(): i32 {\n    return memory::bitcast(1);\n}\n'
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=(self.hover_at(client,main,text,'bitcast(1') or {}).get('contents',{}).get('value','')
        self.assertNotIn('Plain',value)
        self.assertIn('fn bitcast(v: i32): i32',value)
        # Unresolved `memory::` (std::memory not imported): no std doc (old: std doc); an alias
        # of std::memory gets it (old: none).
        text='module main;\nimport std::memory as mem;\n\nfn main(): i32 {\n    let a = memory::bitcast<u32>(1.0 as f32);\n    let b = mem::bitcast<u32>(1.0 as f32);\n    return 0;\n}\n'
        client.open(main,text)
        client.diagnostics(main)
        value=lambda needle:(self.hover_at(client,main,text,needle) or {}).get('contents',{}).get('value','')
        self.assertNotIn('Plain',value('bitcast<u32>(1.0 as f32);\n    let b'))
        self.assertIn('E0832',value('bitcast<u32>(1.0 as f32);\n    return'))
        self.assertEqual(client.stop(),0)

    def test_plain_bound_and_uninit_hovers(self):
        # c-raw-mem-ed: `T: Plain` hovers the Plain rule (old: nothing, a builtin bound); the
        # std::memory Uninit<T> methods hover their std docs (unsafe assume_init).
        text=('module main;\nimport std::memory;\n\n'
              'fn zero<T: Plain>(): T { return memory::zeroed<T>(); }\n'
              'fn main(): i32 {\n    var u = memory::Uninit<u32>.new();\n'
              '    u.write(7);\n    let p = u.as_mut_ptr();\n'
              '    var v: u32 = 0;\n    unsafe {\n        v = u.assume_init();\n    }\n'
              '    return (v as i32) + (zero<u8>() as i32);\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda needle:(self.hover_at(client,main,text,needle) or {}).get('contents',{}).get('value','')
        plain=value('Plain>')
        self.assertIn('padding',plain)
        self.assertIn('E0832',plain)
        self.assertIn('nothing is stored',value('new()'))
        self.assertIn('without dropping',value('write(7)'))
        self.assertIn('writable pointer',value('as_mut_ptr()'))
        self.assertIn('Unsafe',value('assume_init()'))
        self.assertEqual(client.stop(),0)

    def test_memory_names_complete(self):
        # c-debt-batch11 (h2-3b-plain / h2-3c-uninit editor rows): `memory::` completes the
        # std::memory items (`Uninit`) and `Uninit<u32>.` its `new` constructor.
        text=('module main;\nimport std::memory;\n\n'
              'fn main(): i32 {\n    let q = memory::Un;\n'
              '    var u = memory::Uninit<u32>.new();\n    u.write(1);\n    return 0;\n}\n')
        main=self.write('mem.cx',text)
        client=self.client()
        client.open(main,text)
        client.diagnostics(main)
        def labels(needle,inside):
            offset=text.index(needle)+inside
            got=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                          'position':position(text,offset,False)})
            return {i['label'] for i in got['items']}
        names=labels('memory::Un;',len('memory::'))
        self.assertTrue({'Uninit','zeroed','bitcast'}<=names,sorted(names))
        self.assertIn('new',labels('Uninit<u32>.new',len('Uninit<u32>.')))
        self.assertEqual(client.stop(),0)

    def test_full_memory_path_and_plain_bound_slot(self):
        # c-raw-mem-ed review nits: `std::memory::bitcast` hovers the byte-op doc like
        # `memory::bitcast` (old: none); `Plain` hovers the builtin rule only in a generic bound
        # slot (`<U, T: Copy + Plain>`), a user `struct Plain` in `x: Plain` keeps its own hover.
        text=('module main;\nimport std::memory;\n\n'
              'fn pick<U, T: Copy + Plain>(u: U, t: T): T { return t; }\n'
              'fn main(): i32 {\n    let w = std::memory::bitcast<u32>(1.0 as f32);\n'
              '    return pick(1, w) as i32;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda needle:(self.hover_at(client,main,text,needle) or {}).get('contents',{}).get('value','')
        self.assertIn('E0832',value('bitcast<u32>'))
        self.assertIn('padding',value('Plain>'))
        text=('module main;\n\n/// Own plain.\nstruct Plain { n: i32; }\n\n'
              'fn read(a: i32, x: Plain): i32 { return a + x.n; }\n'
              'fn main(): i32 {\n    return read(1, Plain { n: 2 });\n}\n')
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        user=value('Plain): i32')
        self.assertIn('Own plain',user)
        self.assertNotIn('E0832',user)
        self.assertEqual(client.stop(),0)

    def test_uninit_type_hover_in_expression(self):
        # c-raw-mem-ed2: `memory::Uninit<u32>` in expression form (`.new()` call) hovers the
        # std struct doc and goes to its declaration (old: nothing recorded there).
        text=('module main;\nimport std::memory;\n\n'
              'fn main(): i32 {\n    var u = memory::Uninit<u32>.new();\n    u.write(7);\n'
              '    var v: u32 = 0;\n    unsafe {\n        v = u.assume_init();\n    }\n'
              '    return v as i32;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        hover=(self.hover_at(client,main,text,'Uninit<u32>') or {}).get('contents',{}).get('value','')
        self.assertIn('struct Uninit',hover)
        self.assertIn('never dropped',hover)
        got=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
            'position':position(text,text.index('Uninit<u32>')+1,False)})
        self.assertIsNotNone(got)
        got=got[0] if isinstance(got,list) else got
        # R5.3d slice 2: Uninit is defined in the leaf std/memory/core.cx (facade re-export).
        self.assertTrue(got['uri'].endswith('memory/core.cx'),got['uri'])
        self.assertEqual(client.stop(),0)

    def test_memory_module_completion(self):
        # The facade re-exports layout queries, byte operations and raw copies alongside Uninit.
        text='module main;\nimport std::memory;\n\nfn main(): i32 {\n    let r = memory::;\n    return 0;\n}\n'
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        client.diagnostics(main)
        result=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
            'position':position(text,text.index('memory::;')+8,False)})
        items={i['label']:i for i in result['items']}
        # Every public builtin declaration should appear exactly once.
        ops=('size_of','align_of','offset_of','bitcast','transmute','bytes_of','bytes_of_mut',
             'zeroed','c_zeroed','read_from','forget','copy','copy_nonoverlapping','set_bytes',
             'with_exposed_provenance','without_provenance',
             'alloc','free','realloc')
        for label in ('Uninit',)+ops:
            self.assertIn(label,items)
        self.assertEqual(sum(1 for i in result['items'] if i['label'] in ops),len(ops))
        self.assertIn('Slice<u8>',items['bytes_of'].get('detail',''))
        self.assertNotIn('main',items)
        self.assertEqual(client.stop(),0)

    def test_atomic_completion(self):
        # H4.2b: `a.` on an Atomic<T> lists the compiler-provided ops (and `_explicit` forms with
        # their MemoryOrder parameters) from the checker's table; `atomic::` lists the fences.
        # T through an alias (`Flag` = bool) filters like bool; a generic T lists every op.
        text=('module main;\nimport std::atomic;\nimport std::atomic::Atomic;\n\ntype Flag = bool;\n\n'
              'fn peek<T: Copy>(g: &Atomic<T>): T {\n    return g.load();\n}\n\n'
              'fn main(): i32 {\n    let a = Atomic<u32>.new(1);\n    let b = Atomic<bool>.new(false);\n'
              '    let c = Atomic<Flag>.new(true);\n'
              '    var x: i32 = 1;\n    let p = Atomic<i32*>.new(&raw mut x);\n'
              '    return a.load() as i32;\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        def complete(fragment):
            edited=text.replace('    return a.','    let r = %s;\n    return a.'%fragment)
            client.version=getattr(client,'version',1)+1
            client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                    'contentChanges':[{'text':edited}]})
            at=edited.index('let r = %s'%fragment)+8+len(fragment)
            items=client.result('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                           'position':position(edited,at,False)})['items']
            return {i['label']:i.get('detail') or '' for i in items}
        listed=complete('a.')
        for label in ('load','store_explicit','fetch_add_wrapping','compare_exchange_weak',
                      'get_mut','into_inner'):
            self.assertIn(label,listed)
        self.assertIn('order: MemoryOrder',listed['load_explicit'])
        self.assertIn('failure: MemoryOrder',listed['compare_exchange_explicit'])
        self.assertEqual(listed['fetch_min_explicit'],
                         'fn fetch_min_explicit(self: &Self, value: T, order: MemoryOrder): T')
        # Only the ops T has (checker rule D-H4.5): bool = and / or / xor, pointer = none.
        listed=complete('b.')
        for label in ('load','swap','fetch_or','fetch_xor_explicit','compare_exchange'):
            self.assertIn(label,listed)
        for label in ('fetch_add_wrapping','fetch_nand','fetch_min_explicit','fetch_max'):
            self.assertNotIn(label,listed)
        listed=complete('p.')
        for label in ('load','store_explicit','swap','compare_exchange_weak'):
            self.assertIn(label,listed)
        for label in ('fetch_and','fetch_add_wrapping','fetch_sub_wrapping_explicit','fetch_min'):
            self.assertNotIn(label,listed)
        listed=complete('c.')
        for label in ('load','swap','fetch_or','fetch_xor_explicit'):
            self.assertIn(label,listed)
        for label in ('fetch_add_wrapping','fetch_nand','fetch_max'):
            self.assertNotIn(label,listed)
        def complete_generic(fragment):
            edited=text.replace('    return g.load();','    let r = %s;\n    return g.load();'%fragment)
            client.version=getattr(client,'version',1)+1
            client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':client.version},
                                                    'contentChanges':[{'text':edited}]})
            at=edited.index('let r = %s'%fragment)+8+len(fragment)
            items=client.result('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                           'position':position(edited,at,False)})['items']
            return {i['label'] for i in items}
        listed=complete_generic('g.')
        for label in ('load','swap','fetch_or','fetch_add_wrapping','fetch_max_explicit'):
            self.assertIn(label,listed)
        listed=complete('atomic::')
        for label in ('fence','compiler_fence','MemoryOrder'):
            self.assertIn(label,listed)
        # Standard declarations show the same qualified detail as other functions.
        for label in ('fence', 'compiler_fence'):
            self.assertEqual(listed[label], f'pub fn {label}(order: std::atomic::MemoryOrder)')
        self.assertEqual(client.stop(),0)

    def test_atomic_fence_import_definition(self):
        text = ('module main;\nimport std::atomic::fence as sync;\n'
                'fn main() { sync(.acquire); }\n')
        path = self.write('main.cx', text)
        client = self.client()
        client.open(path, text)
        self.assertEqual(errors(client.diagnostics(path)), [])
        found = client.result('textDocument/definition', {'textDocument': {'uri': uri(path)},
                              'position': position(text, text.index('fence') + 1, False)})
        self.assertTrue(found)
        target = found[0] if isinstance(found, list) else found
        self.assertTrue(target['uri'].endswith('std/atomic.cx'), target)
        self.assertEqual(client.stop(), 0)

    def test_memory_completion(self):
        # A recheck after editing must still offer each builtin once, including c_zeroed.
        text=('module main;\nimport std::memory;\n\n'
              'fn main(): i32 {\n    return 0;\n}\n')
        path=self.write('main.cx',text)
        client=self.client()
        client.open(path,text)
        self.assertEqual(errors(client.diagnostics(path)),[])
        edited=text.replace('    return 0;','    let r = memory::;\n    return 0;')
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(path),'version':2},
                                                'contentChanges':[{'text':edited}]})
        at=edited.index('memory::;')+len('memory::')
        items=client.result('textDocument/completion',{'textDocument':{'uri':uri(path)},
                                                       'position':position(edited,at,False)})['items']
        listed={i['label']:i.get('detail') or '' for i in items}
        for label in ('zeroed','c_zeroed','size_of','alloc'):
            self.assertIn(label,listed)
        self.assertEqual([i['label'] for i in items].count('c_zeroed'),1)
        self.assertEqual(client.stop(),0)

    def test_plain_failure_reason_diagnostic(self):
        # c-raw-mem-ed3 (D-C99): the E0832 diagnostic (shown on hover by editors) names why
        # the instance is not Plain: here the padding gap of `Pad` at its bound use.
        text=('module main;\nimport std::memory;\n\nstruct Pad {\n    a: u8;\n    b: u32;\n}\n\n'
              'fn z<T: Plain>(): T { return memory::zeroed<T>(); }\n\n'
              'fn main(): i32 {\n    let p = z<Pad>();\n    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        found=[d for d in errors(client.diagnostics(main)) if d.get('code')=='E0832']
        self.assertEqual(len(found),1)
        self.assertIn('padding at offset 1 (3 bytes before field `b`)',found[0]['message'])
        self.assertEqual(client.stop(),0)

    def test_requirement_definition_legacy_impl_rejected(self):
        # IS1 A5 (was _lists_every_impl, twin: _is1_forms below): a legacy `impl I for T` block
        # is one E0003 per block (SA.11: parse error + note); a requirement still takes no default
        # body (E0003 on `{`).
        text=('module main;\n\n'
              'interface Label { fn label(self: &Self): i32; }\n'
              'struct A { n: i32; }\nstruct B { n: i32; }\n'
              'impl Label for A { fn label(self: &Self): i32 { return self.n; } }\n'
              'impl Label for B { fn label(self: &Self): i32 { return 2; } }\n\n'
              'fn main(): i32 {\n    return 0;\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual([d.get('code') for d in errors(client.diagnostics(main))],['E0003','E0003'])
        bad=text.replace('i32; }','i32 { return 1; } }',1)
        client.open(main,bad)
        self.assertEqual([d.get('code') for d in errors(client.diagnostics(main))][:1],['E0003'])
        self.assertEqual(client.stop(),0)

    def test_requirement_definition_lists_every_impl_is1_forms(self):
        # IS1 C3: new-form twin of the test above. A requirement (its name, a bound call) goes
        # to itself + every `fn T.m` meeting it: list conformance (conformance_methods),
        # statement on a primitive (`fn u32.label`) and a foreign receiver (`fn q::Sq.label`).
        self.write('q.cx','module q;\npub struct Sq { pub n: i32; }\n')
        text=('module main;\nimport q;\n\n'
              'interface Label { fn label(self: &Self): i32; }\n'
              'struct A impl Label { n: i32; }\n'
              'fn A.label(self: &Self): i32 { return self.n; }\n'
              'u32 impl Label;\n'
              'fn u32.label(self: &u32): i32 { return 3; }\n'
              'q::Sq impl Label;\n'
              'fn q::Sq.label(self: &q::Sq): i32 { return self.n; }\n\n'
              'fn read<T: Label>(x: &T): i32 { return x.label(); }\n'
              'fn main(): i32 {\n    let a = A { n: 2 };\n    return read(&a);\n}\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        expected=[position(text,text.index('label(self: &Self): i32;'),False),
                  position(text,text.index('label(self: &Self): i32 { return self.n'),False),
                  position(text,text.index('label(self: &u32)'),False),
                  position(text,text.index('label(self: &q::Sq)'),False)]
        for needle in ('label(); }','label(self: &Self): i32;'):
            with self.subTest(needle=needle):
                got=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},
                    'position':position(text,text.index(needle)+1,False)})
                self.assertEqual(sorted(tuple(g['range']['start'].values()) for g in got),
                                 sorted(tuple(p.values()) for p in expected))
        got=(self.hover_at(client,main,text,'label(self: &Self): i32;') or {}).get('contents',{}).get('value','')
        self.assertIn('Requirement `label` of interface `Label`, met by 3 methods.',got)
        for needle in ('label(self: &Self): i32 {','label(self: &u32)','label(self: &q::Sq)'):
            with self.subTest(needle=needle):
                got=(self.hover_at(client,main,text,needle) or {}).get('contents',{}).get('value','')
                self.assertIn('Satisfies `Label.label`.',got)
        # Find-references from the requirement: every method meeting it (+ the declaration
        # when asked); from a bound call: its other uses and the methods.
        for needle,declaration in (('label(self: &Self): i32;',False),('label(self: &Self): i32;',True),('label(); }',True)):
            with self.subTest(needle=needle,declaration=declaration):
                got=client.result('textDocument/references',{'textDocument':{'uri':uri(main)},
                    'position':position(text,text.index(needle)+1,False),'context':{'includeDeclaration':declaration}})
                starts={tuple(g['range']['start'].values()) for g in got}
                want={tuple(p.values()) for p in expected[1:]}
                if declaration: want.add(tuple(expected[0].values()))
                self.assertTrue(want<=starts,(want,starts))
        self.assertEqual(client.stop(),0)

    def test_is1_conformance_items_hover_and_definition(self):
        # IS1 C3: a list item (`struct Holder<T> impl Show`), a statement's interface
        # (`u32 impl Show;`) and `type T.Name` / `type T.I.Name` names hover and go to the
        # interface (its `type Item;`); a `T.Item` projection lists the list-form types too.
        text=('module main;\n\n'
              'interface Show { type Item; fn get(self: &Self): Self.Item; }\n'
              'struct Holder<T> impl Show { v: i32; }\n'
              'type Holder.Item = i32;\n'
              'fn Holder.get(self: &Self): i32 { return self.v; }\n'
              'u32 impl Show;\n'
              'type u32.Show.Item = u8;\n'
              'fn u32.get(self: &u32): u8 { return 1; }\n\n'
              'fn pull<T: Show>(s: &T): T.Item { return s.get(); }\n'
              'fn main(): i32 { return 0; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        definition=lambda needle,inside=1: client.result('textDocument/definition',
            {'textDocument':{'uri':uri(main)},'position':position(text,text.index(needle)+inside,False)})
        interface=position(text,text.index('Show {'),False)
        for needle,form in (('Show { v','declaration list'),('Show;','statement')):
            with self.subTest(needle=needle):
                got=(self.hover_at(client,main,text,needle) or {}).get('contents',{}).get('value','')
                self.assertIn('interface Show',got)
                self.assertIn('Requires `type Item`, `fn get`.',got)
                self.assertIn(f'conforms to `Show` ({form}).',got)
                self.assertEqual(definition(needle)['range']['start'],interface)
        item=position(text,text.index('Item; fn get'),False)
        # The head as spelled (is1-c3 review): no internal `main.` prefix, `.Show` qualifier kept.
        for needle,shown in (('Item = i32','type Holder.Item = i32\n'),('Item = u8','type u32.Show.Item = u8\n')):
            with self.subTest(needle=needle):
                got=(self.hover_at(client,main,text,needle) or {}).get('contents',{}).get('value','')
                self.assertIn('```crux\n'+shown,got)
                self.assertIn('for `Show`.',got)
                self.assertEqual(definition(needle)['range']['start'],item)
        projection=(self.hover_at(client,main,text,'Item {',inside=0) or {}).get('contents',{}).get('value','')
        self.assertIn('declared by bound `Show`',projection)
        self.assertIn(': `i32`',projection)
        self.assertIn('- `u32`: `u8`',projection)
        # Outline: the statement (named by its line) and both associated definitions.
        outline=client.result('textDocument/documentSymbol',{'textDocument':{'uri':uri(main)}})
        names={(s['name'],s['kind']) for s in outline[0]['children']}
        self.assertTrue({('u32 impl Show',11),('Holder.Item',26),('u32.Item',26)}<=names,names)
        # Root recheck: dropping the statement + its defs drops them from the projection.
        fewer=text.replace('u32 impl Show;\n','').replace('type u32.Show.Item = u8;\n','')
        fewer=fewer.replace('fn u32.get(self: &u32): u8 { return 1; }\n','')
        self.assertEqual(self.recheck(client,main,fewer,2),[])
        projection=(self.hover_at(client,main,fewer,'Item {',inside=0) or {}).get('contents',{}).get('value','')
        self.assertIn(': `i32`',projection)
        self.assertNotIn('u32',projection)
        self.assertEqual(client.stop(),0)

    def test_is1_completion_conformance_lists_and_methods(self):
        # IS1 C3: after `impl` (list, statement, after a comma) the editor offers the
        # interfaces in scope (`geo::Shape` through a whole-module import) and `unsafe`; after
        # `fn S.` the unmet requirements of S's conformances first, then S's methods.
        self.write('shapes/geometry.cx','module shapes::geometry;\n'
                   'pub interface Shape { fn area(self: &Self): i32; }\ninterface Hidden { }\n')
        base=('module main;\nimport shapes::geometry as geo;\n\n'
              'interface Label { fn label(self: &Self): i32; fn tag(self: &Self): i32; }\n'
              'interface Named { fn name(self: &Self): i32; }\n'
              'struct A impl Label, Named { n: i32; }\n'
              'fn A.label(self: &Self): i32 { return self.n; }\n'
              'fn A.tag(self: &Self): i32 { return 1; }\n'
              'fn A.extra(self: &Self): i32 { return 2; }\n'
              '//SLOT\n'
              'fn main(): i32 { return 0; }\n')
        main=self.write('main.cx',base)
        client=self.client()
        client.open(main,base)
        client.diagnostics(main)
        version=1
        def complete(fragment):
            nonlocal version
            text=base.replace('//SLOT',fragment.replace('|',''))
            offset=base.index('//SLOT')+fragment.index('|')
            version+=1
            client.notify('textDocument/didChange',{'textDocument':{'uri':uri(main),'version':version},
                                                    'contentChanges':[{'text':text}]})
            got=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                         'position':position(text,offset,False)})
            return [(i['label'],i['sortText'][0]) for i in sorted(got['items'],key=lambda i:i['sortText'])]
        for fragment in ('struct B impl |','u32 impl |','struct B impl Label, |','enum E impl unsafe |'):
            with self.subTest(fragment=fragment):
                labels=[label for label,_ in complete(fragment)]
                self.assertIn('Label',labels)
                self.assertIn('Named',labels)
                self.assertIn('geo::Shape',labels)
                self.assertNotIn('geo::Hidden',labels)
                self.assertIn('unsafe',labels)
        got=complete('fn A.|')
        self.assertEqual(got[0],('name','0'))   # unmet requirement of Named first
        self.assertEqual({label for label,_ in got[1:]},{'label','tag','extra'})
        self.assertNotIn(('label','0'),got)
        self.assertEqual(client.stop(),0)

    def test_is1_missing_requirement_quick_fix_adds_stub(self):
        # IS1 C3: E0412 "missing method" on a list item offers `fn T.m` from the requirement's
        # signature (Self -> T, `Self.Name` kept), placed after the declaration; applying it
        # clears the error.
        text=('module main;\n\n'
              'interface Draw { type Item; fn draw(self: &Self, other: &Self); fn get(self: &Self): Self.Item; }\n'
              'struct Pad impl Draw {\n    n: i32;\n}\n'
              'type Pad.Item = i32;\n'
              'fn Pad.get(self: &Self): i32 { return self.n; }\n'
              'fn main(): i32 { return 0; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual([d.get('code') for d in errors(client.diagnostics(main))],['E0412'])
        got=self.actions(client,main,text)
        self.assertIn('Add `fn Pad.draw` stub',got)
        fixed=self.applied(text,got['Add `fn Pad.draw` stub'][0])
        self.assertIn('struct Pad impl Draw {\n    n: i32;\n}\n\nfn Pad.draw(self: &Pad, other: &Pad) {\n}\n',fixed)
        self.assertEqual(self.recheck(client,main,fixed,2),[])
        # `Self.Item` stays (it resolves inside `fn T.m`).
        missing=fixed.replace('fn Pad.get(self: &Self): i32 { return self.n; }\n','')
        self.assertEqual([d.get('code') for d in self.recheck(client,main,missing,3)],['E0412'])
        got=self.actions(client,main,missing)
        self.assertIn('fn Pad.get(self: &Pad): Self.Item {\n}',self.applied(missing,got['Add `fn Pad.get` stub'][0]))
        self.assertEqual(client.stop(),0)

    def test_is1_missing_requirement_quick_fix_on_statement(self):
        # c-debt-batch6 (IS1 C3 row): a statement `u32 impl Hash;` missing a method gets the
        # same stub (old: its message has no "define `fn ..`" hint -> no action), placed after
        # the statement; applying it clears the error.
        text=('module main;\n\n'
              'interface Hash { fn hash(self: &Self): u64; }\n'
              'u32 impl Hash;\n'
              'fn main(): i32 { return 0; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual([d.get('code') for d in errors(client.diagnostics(main))],['E0412'])
        got=self.actions(client,main,text)
        self.assertIn('Add `fn u32.hash` stub',got)
        fixed=self.applied(text,got['Add `fn u32.hash` stub'][0])
        self.assertIn('u32 impl Hash;\n\nfn u32.hash(self: &u32): u64 {\n}\n',fixed)
        # The stub body is empty (a `u64` result still needs a return); E0412 is gone.
        self.assertNotIn('E0412',[d.get('code') for d in self.recheck(client,main,fixed,2)])
        self.assertEqual(client.stop(),0)

    def test_is1_missing_requirement_stub_skips_compound_statement_targets(self):
        # c-debt-batch7 (is1-c4b nit): the statement stub's owner was the target text verbatim,
        # so `[4]u8 impl Hash;` (parser recovers to a `u8` statement after E0003) offered
        # `fn u8.hash`. Only a plain or `::` path target that starts its line gets a stub.
        for target,stub in (('[4]u8',None),('?u8',None),('&u8',None),('Holder<u8>',None),
                            ('u32','Add `fn u32.hash` stub')):
            with self.subTest(target=target):
                text=('module main;\n\n'
                      'struct Holder<T> { v: T; }\n'
                      'interface Hash { fn hash(self: &Self): u64; }\n'
                      +target+' impl Hash;\n'
                      'fn main(): i32 { return 0; }\n')
                main=self.write('main.cx',text)
                client=self.client()
                client.open(main,text)
                codes=[d.get('code') for d in errors(client.diagnostics(main))]
                got=self.actions(client,main,text)
                stubs=[t for t in got if t.startswith('Add `fn ') and t.endswith(' stub')]
                self.assertEqual(stubs,[stub] if stub else [],codes)
                self.assertEqual(client.stop(),0)

    def test_is1_missing_requirement_stub_statement_after_code_and_path_target(self):
        # c-debt-batch8 (c-debt-batch7 nits): a statement sharing its line with an earlier item
        # (`interface Hash {..} u32 impl Hash;`) got no stub (old rule: target starts its line);
        # an `a::B` path target keeps its `::` with blanks dropped.
        self.write('a.cx','module a;\npub struct B { v: u8; }\n')
        for line,stub in (('interface Hash { fn hash(self: &Self): u64; } u32 impl Hash;',
                           'Add `fn u32.hash` stub'),
                          ('interface Hash { fn hash(self: &Self): u64; }\na :: B impl Hash;',
                           'Add `fn a::B.hash` stub')):
            with self.subTest(line=line):
                text=('module main;\nimport a;\n\n'+line+'\n'
                      'fn main(): i32 { return 0; }\n')
                main=self.write('main.cx',text)
                client=self.client()
                client.open(main,text)
                codes=[d.get('code') for d in errors(client.diagnostics(main))]
                got=self.actions(client,main,text)
                stubs=[t for t in got if t.startswith('Add `fn ') and t.endswith(' stub')]
                self.assertEqual(stubs,[stub],codes)
                self.assertEqual(client.stop(),0)

    def test_is1_c3_review_type_args_in_conformance_lists(self):
        # is1-c3 review: `T` in `struct Wrap<T> impl Into<T>` hovers / goes to Wrap's `T` (the
        # interface site covers the path only); the E0412 stub for a requirement named `f`
        # lands after `fn` and substitutes the interface's arguments; completion inside an
        # open `<` of a list item is no interface slot.
        text=('module main;\n\n'
              'interface Into<T> { fn f(self: &Self): T; }\n'
              'interface Tag<T> { }\n'
              'struct Wrap<T> impl Tag<T> { v: T; }\n'
              'struct Pad impl Into<u8> { n: u8; }\n'
              'fn main(): i32 { return 0; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        # is1-a5: Wrap's `T` is in scope in its list item's arguments (was E0100).
        self.assertEqual(sorted(d.get('code') for d in errors(client.diagnostics(main))),['E0412'])
        at=text.index('Tag<T> {',text.index('struct Wrap'))+4
        got=client.result('textDocument/definition',{'textDocument':{'uri':uri(main)},'position':position(text,at,False)})
        got=got[0] if isinstance(got,list) else got
        self.assertEqual(got['range']['start'],position(text,text.index('T> impl'),False))
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(main)},'position':position(text,at,False)})
        self.assertNotIn('interface Tag',(hover or {}).get('contents',{}).get('value',''))
        # The interface path itself still hovers the interface.
        hover=client.result('textDocument/hover',{'textDocument':{'uri':uri(main)},'position':position(text,at-3,False)})
        self.assertIn('interface Tag',(hover or {}).get('contents',{}).get('value',''))
        actions=self.actions(client,main,text)
        self.assertIn('Add `fn Pad.f` stub',actions)
        fixed=self.applied(text,actions['Add `fn Pad.f` stub'][0])
        self.assertIn('struct Pad impl Into<u8> { n: u8; }\n\nfn Pad.f(self: &Pad): u8 {\n}\n',fixed)
        slot=text.replace('fn main','struct B impl Into<u8, \nfn main')
        offset=slot.index('Into<u8, ')+9
        client.notify('textDocument/didChange',{'textDocument':{'uri':uri(main),'version':2},
                                                'contentChanges':[{'text':slot}]})
        got=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                     'position':position(slot,offset,False)})
        self.assertNotIn('Tag',[i['label'] for i in (got or {}).get('items',[])])
        self.assertEqual(client.stop(),0)

    def test_is1_c3b_stub_generic_named_like_struct(self):
        # is1-c3b review nits: a struct named like the interface parameter keeps its name
        # (substitution before `owner.`), and a parameter named like the generic keeps its
        # name (type positions only). An `unsafe I<A>` item never reaches E0412 today (E0102
        # first, D703), so its c.span match has no LSP test.
        text=('module main;\n\n'
              'interface Into<T> { fn f(self: &Self, T: T): T; }\n'
              'struct T impl Into<u8> { n: u8; }\n'
              'struct Pad impl Into<i64> { n: u8; }\n'
              'fn main(): i32 { return 0; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertIn('E0412',[d.get('code') for d in errors(client.diagnostics(main))])
        got=self.actions(client,main,text)
        self.assertIn('Add `fn T.f` stub',got)
        self.assertIn('struct T impl Into<u8> { n: u8; }\n\nfn T.f(self: &T, T: u8): u8 {\n}\n',
                      self.applied(text,got['Add `fn T.f` stub'][0]))
        self.assertIn('Add `fn Pad.f` stub',got)
        self.assertIn('fn Pad.f(self: &Pad, T: i64): i64 {\n}\n',
                      self.applied(text,got['Add `fn Pad.f` stub'][0]))
        self.assertEqual(client.stop(),0)

    def test_stub_keeps_member_named_like_generic(self):
        # c-debt-batch4 review nit: types_only skips a word after `.`, so an associated type
        # named like the interface parameter (`Self.T`) stays a projection. Old (no skip):
        # `v: Self.i64`.
        text=('module main;\n\n'
              'interface Into<T> { type T; fn f(self: &Self, v: Self.T): T; }\n'
              'struct Pad impl Into<i64> { n: u8; }\ntype Pad.T = u8;\n'
              'fn main(): i32 { return 0; }\n')
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertIn('E0412',[d.get('code') for d in errors(client.diagnostics(main))])
        got=self.actions(client,main,text)
        self.assertIn('fn Pad.f(self: &Pad, v: Self.T): i64 {\n}\n',
                      self.applied(text,got['Add `fn Pad.f` stub'][0]))
        self.assertEqual(client.stop(),0)

    def test_static_assert_hover_cut_failing_and_focused_probe(self):
        # c-static-assert-ed4 (ed3 review nits): the snippet cut never splits a UTF-8 scalar; a
        # failing / non-constant assertion hovers its E0835 only (no "holds"); a focused probe
        # recheck (D270) skips module assertions and still answers.
        message='a'*31+'é'*30
        text=('module main;\nimport std::memory;\n\nstruct Pair {\n    a: u8;\n    b: u32;\n}\n\n'
              'static_assert(memory::size_of<Pair>() == 8, "'+message+'");\n'
              'static_assert(memory::size_of<Pair>() == 4, "pair is small");\n\n'
              'fn other(n: i32): i32 {\n    static_assert(n == 1, "n fixed");\n    return n;\n}\n\n'
              'fn main(): i32 {\n    let total = 1;\n    return total;\n}\n')
        main=self.write('main.cx',text)
        client=self.client(options={'crux':{'target':'windows-x64','testing':True}})
        client.open(main,text)
        codes=sorted(d.get('code') for d in errors(client.diagnostics(main)))
        self.assertEqual(codes,['E0835','E0835'])
        value=lambda needle:(self.hover_at(client,main,text,needle) or {}).get('contents',{}).get('value','')
        cut=value('static_assert(memory::size_of<Pair>() == 8')
        self.assertIn('"'+'a'*31+'...',cut)
        self.assertIn('condition holds',cut)
        # The keyword of a failing assertion has no "holds" note; its condition hovers E0835.
        self.assertNotIn('holds',value('static_assert(memory::size_of<Pair>() == 4'))
        failing=value('== 4')
        self.assertNotIn('holds',failing)
        self.assertIn('E0835',failing)
        self.assertNotIn('holds',value('static_assert(n == 1'))
        constant=value('== 1')
        self.assertNotIn('holds',constant)
        self.assertIn('E0835',constant)
        before=client.result('crux/stats',{})
        anchor=text.index('return total;')
        for typed in ('t','to'):
            client.version=getattr(client,'version',1)+1
            edited=text[:anchor]+'let probe = '+typed+';\n    '+text[anchor:]
            client.notify('textDocument/didChange',{'textDocument':{'uri':uri(main),'version':client.version},
                                                    'contentChanges':[{'text':edited}]})
            offset=anchor+len('let probe = '+typed)
            items=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                           'position':position(edited,offset,False)})['items']
            self.assertIn('total',{i['label'] for i in items})
        after=client.result('crux/stats',{})
        self.assertGreaterEqual(after['probe_body_rechecks']-before['probe_body_rechecks'],1)
        self.assertEqual(client.stop(),0)

    def test_hover_long_text_literal_cut_before_escape(self):
        # The 77-byte cut of a long literal must not split `\u{1F600}` (would show `\u{1F6...`).
        literal='"'+'a'*72+'\\u{1F600}'+'b'*20+'"'
        text='module main;\n\nfn main(): i32 {\n    let s = '+literal+';\n    return 0;\n}\n'
        main=self.write('main.cx',text)
        client=self.client()
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=self.hover_at(client,main,text,'"aaa',inside=1)['contents']['value']
        self.assertIn('"'+'a'*72+'..."',value)
        self.assertNotIn('\\u{1F6',value)
        self.assertEqual(client.stop(),0)

    def test_systems_hover_target_branches(self):
        text=('module main;\n@target::os("linux") fn pick(): i32 { return 1; }\n'
              '@target::os("windows") fn pick(): i32 { return 2; }\n'
              '@target::os("windows") const FLAG: i32 = 3;\n'
              'fn main(): i32 { return pick() + FLAG; }\n')
        main=self.write('main.cx',text)
        client=self.client(options={'crux':{'target':'windows-x64'}})
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        # The active branch says so; the compiled-out one explains itself.
        active=self.hover_at(client,main,text,'pick()',occurrence=2)['contents']['value']
        self.assertIn('`@target::os("windows")`: active for target \'windows-x64\'',active)
        flag=self.hover_at(client,main,text,'FLAG',occurrence=1)['contents']['value']
        self.assertIn('value 3',flag)
        self.assertIn('@target::os("windows")',flag)
        off=self.hover_at(client,main,text,'return 1;')
        self.assertIn("compiled out for target 'windows-x64'",off['contents']['value'])
        self.assertEqual(client.stop(),0)

    def test_systems_hover_edges(self):
        # Review carry (R3d.4): imported struct, `new mod::T`, negative / aliased-bool constants,
        # a struct with no padding, `new` inside a comment is no allocation (no string literals yet).
        self.write('geo.cx','module geo;\npub struct Pair {\n    pub a: i32;\n    pub b: i32;\n}\n')
        text=('module main;\nimport geo;\n\ntype Flag = bool;\nconst LOW: i32 = -40;\nconst ON: Flag = true;\n\n'
              'fn first(p: &geo::Pair): i32 {\n    return p.a;\n}\n\nfn main(): i32 {\n    // new geo::Pair here is a comment\n'
              '    let p = new geo::Pair { a: 1, b: 2 };\n    return LOW;\n}\n')
        main=self.write('main.cx',text)
        client=self.client(options={'crux':{'target':'windows-x64'}})
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        value=lambda *args,**kw: self.hover_at(client,main,text,*args,**kw)['contents']['value']
        pair=value('Pair)',inside=1)  # a use of the imported struct
        self.assertIn('size 8, align 4 (windows-x64)',pair)
        self.assertNotIn('padding',pair)
        self.assertIn('value -40',value('LOW:'))
        self.assertNotIn('0x',value('LOW:'))
        self.assertIn('value true',value('ON:'))
        site=self.hover_at(client,main,text,'new geo::Pair {')
        # c-debt-batch10 (R3d.5 row): the path as written (old: the bare declared `Pair`).
        self.assertEqual(site['contents']['value'],'allocates own geo::Pair (8 bytes)')
        self.assertIsNone(self.hover_at(client,main,text,'new geo::Pair here'))
        self.assertEqual(client.stop(),0)

    def test_systems_hover_new_right_after_a_token(self):
        # Review carry (R3d.5): the first character of `new` hovers when `new` directly follows
        # another token (`take(new ...`); the `(` token ends where `new` starts.
        text=('module main;\n\nstruct Counter {\n    value: i32;\n}\n\n'
              'fn take(c: own Counter): i32 {\n    return c.value;\n}\n\n'
              'fn main(): i32 {\n    return take(new Counter { value: 1 });\n}\n')
        main=self.write('main.cx',text)
        client=self.client(options={'crux':{'target':'windows-x64'}})
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        for inside in (0,1,2):
            site=self.hover_at(client,main,text,'new Counter {',inside=inside)
            self.assertEqual(site['contents']['value'],'allocates own Counter (4 bytes)')
        self.assertEqual(client.stop(),0)

    # ----- auto-import completion (R3c.6, D254) -----
    def test_completion_auto_imports_pub_symbols(self):
        app,library,files=self.packages()
        main=app/'src/main.cx'
        text='module main;\nimport helper;\n\nfn main(): i32 {\n    return helper::twice() + ans;\n}\n'
        main.write_text(text)
        client=self.client(folders=[self.root])
        client.open(main,text)
        offset=text.index('ans;')+3
        got=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                      'position':position(text,offset,False)})
        imports={i['label']:i for i in got['items'] if 'additionalTextEdits' in i}
        self.assertEqual(list(imports),['answer'])
        item=imports['answer']
        self.assertEqual(item['detail'],'import shared::answer')
        self.assertGreater(item['sortText'],max(i['sortText'] for i in got['items'] if i is not item and 'additionalTextEdits' not in i))
        # Apply: the completed name and the import line re-check clean.
        completed=text[:offset-3]+'answer()'+text[offset:]
        fixed=self.applied(completed,{'edits':item['additionalTextEdits']})
        self.assertEqual(fixed.split('\n')[:3],['module main;','import helper;','import shared::answer;'])
        self.assertEqual(self.recheck(client,main,fixed,2),[])
        # Private symbols (`helper` in lib and in app's helper) are never offered.
        text2=fixed.replace('answer()','hel()')
        self.recheck(client,main,text2,3)
        offset=text2.index('hel()')+3
        got=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                      'position':position(text2,offset,False)})
        self.assertEqual([i['label'] for i in got['items'] if 'additionalTextEdits' in i],[])
        self.assertEqual(client.stop(),0)

    def test_completion_auto_imports_type_slot_types_only(self):
        # c-debt-batch10 (R3c.6 slice 2 row "type-slot path"): in a type slot only pub types
        # of other modules are offered (struct, enum), never a same-prefix function; the
        # import line lands after the module line.
        project=self.root/'slot'
        subprocess.run([str(TOOL),'new',str(project)],check=True,capture_output=True,timeout=60*SCALE)
        (project/'src/geo.cx').write_text('module geo;\n\npub struct Point {\n    x: i32;\n}\n\n'
                                          'pub enum Pole {\n    north,\n    south,\n}\n\n'
                                          'pub fn pointer(): i32 {\n    return 1;\n}\n')
        main=project/'src/main.cx'
        text='module main;\n\nfn take(p: Po): i32 {\n    return 0;\n}\n\nfn main(): i32 {\n    return 0;\n}\n'
        main.write_text(text)
        client=self.client(folders=[self.root])
        client.open(main,text)
        client.diagnostics(main)
        offset=text.index('Po)')+2
        got=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                      'position':position(text,offset,False)})
        imports={i['label']:i for i in got['items'] if 'additionalTextEdits' in i}
        self.assertEqual(sorted(imports),['Point','Pole'],list(imports))
        self.assertEqual(imports['Point']['detail'],'import geo::Point')
        completed=text.replace('Po)','Point)')
        fixed=self.applied(completed,{'edits':imports['Point']['additionalTextEdits']})
        self.assertEqual(fixed.split('\n')[:2],['module main;','import geo::Point;'])
        self.assertEqual(client.stop(),0)

    def test_completion_type_slot_in_uninitialized_let(self):
        # c-debt-batch11 (batch10 Left): `let p: Po;` with no initializer still completes the
        # type slot (old: no items at all).
        project=self.root/'slotlet'
        subprocess.run([str(TOOL),'new',str(project)],check=True,capture_output=True,timeout=60*SCALE)
        (project/'src/geo.cx').write_text('module geo;\n\npub struct Point {\n    x: i32;\n}\n\n'
                                          'pub fn pointer(): i32 {\n    return 1;\n}\n')
        main=project/'src/main.cx'
        text='module main;\n\nfn main(): i32 {\n    let p: Po;\n    return 0;\n}\n'
        main.write_text(text)
        client=self.client(folders=[self.root])
        client.open(main,text)
        client.diagnostics(main)
        offset=text.index('Po;')+2
        got=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                      'position':position(text,offset,False)})
        imports=sorted(i['label'] for i in got['items'] if 'additionalTextEdits' in i)
        self.assertEqual(imports,['Point'],[i['label'] for i in got['items']])
        self.assertEqual(client.stop(),0)

    def test_completion_auto_imports_capped_at_50(self):
        # c-debt-batch9 (R3c.6 slice 2 row "50-item cap"): 60 modules with a pub `answerNN`
        # -> 50 auto-import items.
        project=self.root/'wide'
        subprocess.run([str(TOOL),'new',str(project)],check=True,capture_output=True,timeout=60*SCALE)
        for i in range(60):
            (project/f'src/m{i:02}.cx').write_text(f'module m{i:02};\n\npub fn answer{i:02}(): i32 {{\n    return {i};\n}}\n')
        main=project/'src/main.cx'
        text='module main;\n\nfn main(): i32 {\n    return answer;\n}\n'
        main.write_text(text)
        client=self.client(folders=[self.root])
        client.open(main,text)
        client.diagnostics(main)
        offset=text.index('answer;')+6
        got=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                      'position':position(text,offset,False)})
        imports=[i['label'] for i in got['items'] if 'additionalTextEdits' in i]
        self.assertEqual(len(imports),50,imports)
        self.assertTrue(all(label.startswith('answer') for label in imports))
        self.assertEqual(client.stop(),0)

    def test_completion_auto_import_module_already_imported_is_qualified(self):
        # Bug carry (R3c.6 slice 2 nit): `import shared;` present -> offer `shared::answer`,
        # never a second `import shared::answer;`; an alias binds its own name.
        app,library,files=self.packages()
        main=app/'src/main.cx'
        client=self.client(folders=[self.root])
        version=1
        for header,qualified in (('import shared;\n','shared::answer'),
                                 ('import shared as s;\n','s::answer')):
            text='module main;\n'+header+'\nfn main(): i32 {\n    return ans;\n}\n'
            if version==1:
                client.open(main,text); client.diagnostics(main)
            else:
                self.recheck(client,main,text,version)
            version+=1
            offset=text.index('ans;')+3
            got=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                          'position':position(text,offset,False)})
            items=[i for i in got['items'] if i['label']=='answer']
            self.assertEqual(len(items),1)
            self.assertNotIn('additionalTextEdits',items[0])
            self.assertEqual(items[0]['insertText'],qualified)
            fixed=text[:offset-3]+qualified+'()'+text[offset:]
            self.assertEqual(self.recheck(client,main,fixed,version),[])
            version+=1
        self.assertEqual(client.stop(),0)

    # ----- call hierarchy (R3c.6, D254) -----
    def test_call_hierarchy_incoming_and_outgoing(self):
        app,library,files=self.packages()
        lib=library/'src/lib.cx'; helper=app/'src/helper.cx'; main=app/'src/main.cx'
        client=self.client(folders=[self.root])
        self.assertIs(client.capabilities['callHierarchyProvider'],True)
        client.open(lib,files[lib])
        self.assertEqual(errors(client.diagnostics(lib)),[])
        index=files[lib].index('answer')
        items=client.result('textDocument/prepareCallHierarchy',{'textDocument':{'uri':uri(lib)},
                                                                 'position':position(files[lib],index,False)})
        self.assertEqual([(i['name'],i['kind']) for i in items],[('answer',12)])
        item=items[0]
        self.assertEqual(item['selectionRange']['start'],position(files[lib],index,False))
        # Incoming: `twice` calls it through the `reply` alias, `main` by path; the import
        # path segment is not a call.
        incoming=client.result('callHierarchy/incomingCalls',{'item':item})
        got={(c['from']['name'],uri_key(c['from']['uri'])):[self.at_range(r) for r in c['fromRanges']] for c in incoming}
        self.assertEqual(got,{('twice',uri_key(uri(helper))):[self.at(helper,files[helper],'reply',1)[1:]],
                              ('main',uri_key(uri(main))):[self.at(main,files[main],'answer')[1:]]})
        # Outgoing: answer -> lib's private helper.
        outgoing=client.result('callHierarchy/outgoingCalls',{'item':item})
        self.assertEqual([(c['to']['name'],uri_key(c['to']['uri'])) for c in outgoing],[('helper',uri_key(uri(lib)))])
        # `data` is never trusted, the item is re-resolved: a forged one in a file outside the
        # index answers nothing.
        forged=dict(item,uri=uri(self.root/'elsewhere.cx'),data={'identity':'x'})
        self.assertEqual(client.result('callHierarchy/incomingCalls',{'item':forged}),[])
        # Outgoing from main: twice and answer, one entry each.
        main_index=files[main].index('fn main')+3
        client.open(main,files[main])
        items=client.result('textDocument/prepareCallHierarchy',{'textDocument':{'uri':uri(main)},
                                                                 'position':position(files[main],main_index,False)})
        outgoing=client.result('callHierarchy/outgoingCalls',{'item':items[0]})
        self.assertEqual(sorted(c['to']['name'] for c in outgoing),['answer','twice'])
        self.assertEqual(client.stop(),0)

    def test_call_hierarchy_incoming_capped_at_1000(self):
        # c-debt-batch10 (R3c.6 slice 2 row "no cap test"): 1001 callers of one function ->
        # 1000 incoming entries plus a showMessage naming the cut.
        project=self.root/'many'
        subprocess.run([str(TOOL),'new',str(project)],check=True,capture_output=True,timeout=60*SCALE)
        main=project/'src/main.cx'
        callers=''.join(f'fn c{i:04}(): i32 {{\n    return target();\n}}\n\n' for i in range(1001))
        text='module main;\n\nfn target(): i32 {\n    return 1;\n}\n\n'+callers+'fn main(): i32 {\n    return 0;\n}\n'
        main.write_text(text)
        client=self.client(folders=[self.root])
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        items=client.result('textDocument/prepareCallHierarchy',{'textDocument':{'uri':uri(main)},
                                                                 'position':position(text,text.index('target')+1,False)})
        self.assertEqual([i['name'] for i in items],['target'])
        incoming=client.result('callHierarchy/incomingCalls',{'item':items[0]})
        self.assertEqual(len(incoming),1000)
        message=client.wait(lambda m: m.get('method')=='window/showMessage')
        self.assertIn('1001 results, showing the first 1000',message['params']['message'])
        self.assertEqual(client.stop(),0)

    def test_call_hierarchy_method_after_astral_char(self):
        # c-debt-batch9 (R3c.6 slice 2 row "multibyte / method tests"): a method is an item;
        # its call after a U+1F600 literal on the same line has a UTF-16 fromRange.
        project=self.root/'calls'
        subprocess.run([str(TOOL),'new',str(project)],check=True,capture_output=True,timeout=60*SCALE)
        main=project/'src/main.cx'
        text=('module main;\n\nstruct Point {\n    x: i32;\n}\n\nfn Point.get(self: &Point): i32 {\n'
              '    return self.x;\n}\n\nfn main(): i32 {\n    let p = Point { x: 1 };\n'
              '    let s = "\U0001F600"; return p.get();\n}\n')
        main.write_text(text,encoding='utf-8')
        client=self.client(folders=[self.root])
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])
        index=text.index('get(self')
        items=client.result('textDocument/prepareCallHierarchy',{'textDocument':{'uri':uri(main)},
                                                                 'position':position(text,index,False)})
        self.assertEqual(len(items),1,items)
        incoming=client.result('callHierarchy/incomingCalls',{'item':items[0]})
        self.assertEqual([c['from']['name'] for c in incoming],['main'],incoming)
        call=text.index('get();')
        self.assertEqual(incoming[0]['fromRanges'],[{'start':position(text,call,False),
                                                     'end':position(text,call+3,False)}])
        items=client.result('textDocument/prepareCallHierarchy',{'textDocument':{'uri':uri(main)},
                                                                 'position':position(text,text.index('main()')+1,False)})
        outgoing=client.result('callHierarchy/outgoingCalls',{'item':items[0]})
        self.assertEqual(len(items),1,items)
        self.assertEqual(items[0]['name'],'main')
        self.assertEqual(len(outgoing),1,outgoing)
        self.assertEqual(outgoing[0]['fromRanges'],[{'start':position(text,call,False),
                                                     'end':position(text,call+3,False)}])
        self.assertEqual(client.stop(),0)

    def test_l2_3_tuples_hover_and_completion(self):
        project=self.root/'tuples_lsp'
        subprocess.run([str(TOOL),'new',str(project)],check=True,capture_output=True,timeout=60*SCALE)
        main=project/'src/main.cx'
        text=('module main;\n\n'
              'struct Point {\n'
              '    pub x: i32;\n'
              '    pub y: i32;\n'
              '}\n\n'
              'fn pair(): (Point, i32) {\n'
              '    return (Point { x: 1, y: 2 }, 3);\n'
              '}\n\n'
              'fn main(): i32 {\n'
              '    let p = pair();\n'
              '    let n = ((10, 20), p.0);\n'
              '    let { x, y: py } = p.0;\n'
              '    let v = n.0.1 + p.1;\n'
              '    var xs: i32[2] = [x, py];\n'
              '    var sum: i32 = v;\n'
              '    for ((i, elem) in xs.enumerate()) {\n'
              '        sum += (i as i32) + *elem;\n'
              '    }\n'
              '    match p {\n'
              '        ({ x: mx, .. }, k) => { sum += mx + k; }\n'
              '    }\n'
              '    return sum;\n'
              '}\n')
        main.write_text(text,encoding='utf-8')
        client=self.client(folders=[self.root])
        client.open(main,text)
        self.assertEqual(errors(client.diagnostics(main)),[])

        def hover_value(needle,offset=0):
            idx=text.index(needle)+offset
            res=client.result('textDocument/hover',{'textDocument':{'uri':uri(main)},
                                                    'position':position(text,idx,False)})
            self.assertIsNotNone(res,f'no hover at {needle}')
            return res['contents']['value']

        self.assertIn('let p: (main::Point, i32)',hover_value('p = pair()'))
        self.assertIn('(main::Point, i32).0: main::Point',hover_value('p.0;\n',2))
        self.assertIn('(i32, i32).1: i32',hover_value('n.0.1',4))
        self.assertIn('Point.pub y: i32',hover_value('y: py'))
        self.assertIn('let py: i32',hover_value('py }'))
        self.assertIn('let i: usize',hover_value('(i, elem)',1))
        self.assertIn('let elem: &i32',hover_value('elem) in'))
        self.assertIn('let mx: i32',hover_value('mx, ..'))
        self.assertIn('let k: i32',hover_value('k) =>'))

        def edit(version,new_text):
            client.notify('textDocument/didChange',{
                'textDocument':{'uri':uri(main),'version':version},
                'contentChanges':[{'text':new_text}],
            })

        # Dot completion on tuple variable offers element indices with types.
        dot_text=text.replace('return sum;','let _peek = p.;\n    return sum;')
        edit(2,dot_text)
        dot_pos=position(dot_text,dot_text.index('p.;')+2,False)
        dot_items=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                           'position':dot_pos})['items']
        by_label={item['label']:item.get('detail','') for item in dot_items}
        self.assertIn('0',by_label)
        self.assertIn('main::Point',by_label['0'])
        self.assertIn('1',by_label)
        self.assertIn('i32',by_label['1'])

        # Tuple return type slot completes user struct names after `,`.
        type_text=text.replace('fn pair(): (Point, i32)','fn other(): (i32, P)\nfn pair(): (Point, i32)')
        edit(3,type_text)
        type_pos=position(type_text,type_text.index('(i32, P)')+7,False)
        type_items=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                            'position':type_pos})['items']
        self.assertIn('Point',[item['label'] for item in type_items])

        # `for ((i, elem) in xs.|)` head completion offers slice/array members.
        for_text=text.replace('for ((i, elem) in xs.enumerate())','for ((i, elem) in xs.)')
        edit(4,for_text)
        for_pos=position(for_text,for_text.index('xs.)')+3,False)
        for_items=client.result('textDocument/completion',{'textDocument':{'uri':uri(main)},
                                                           'position':for_pos})['items']
        self.assertIn('enumerate',[item['label'] for item in for_items])
        self.assertIn('len',[item['label'] for item in for_items])
        self.assertEqual(client.stop(),0)

    def test_user_annotation_definition_and_hover(self):
        # UA.1: go-to-definition and hover on `@m::X`: module segment -> module, type name -> struct,
        # hover shows struct signature + doc + evaluated constant value.
        net_text = (
            'module net;\n\n'
            'import std::string::StringView;\n\n'
            '/// Quantizes an unsigned field to `bits` bits.\n'
            '@meta::annotation("field")\n'
            'pub struct Bits {\n'
            '    pub bits: u8;\n'
            '}\n\n'
            '/// Descriptive tag annotation.\n'
            '@meta::annotation("struct", "fn")\n'
            'pub ref struct Tag {\n'
            '    pub label: StringView = "v1";\n'
            '}\n'
        )
        net_path = self.write('net.cx', net_text)
        main_text = (
            'module main;\n\n'
            'import net;\n\n'
            '@net::Tag\n'
            'struct Player {\n'
            '    @net::Bits { bits: 5 }\n'
            '    pub team: u32;\n'
            '}\n\n'
            '@net::Tag { label: "run" }\n'
            'fn main(): i32 {\n'
            '    let p = Player { team: 2 };\n'
            '    return p.team as i32 - 2;\n'
            '}\n'
        )
        main_path = self.write('main.cx', main_text)
        client = self.client()
        client.open(main_path, main_text)
        self.assertEqual(errors(client.diagnostics(main_path)), [])

        def at(needle, occurrence=0, shift=1):
            idx = -1
            for _ in range(occurrence + 1):
                idx = main_text.index(needle, idx + 1)
            return {'textDocument': {'uri': uri(main_path)},
                    'position': position(main_text, idx + shift, False)}

        def net_span(needle):
            idx = net_text.index(needle)
            return {'start': position(net_text, idx, False),
                    'end': position(net_text, idx + len(needle), False)}

        # Definition on `net` in `@net::Bits` -> module net.
        mod_def = client.result('textDocument/definition', at('net::Bits', 0, 1))
        self.assertEqual(uri_key(mod_def['uri']), uri_key(uri(net_path)))
        # Definition on `Bits` -> `struct Bits` in net.cx.
        bits_def = client.result('textDocument/definition', at('Bits { bits', 0, 1))
        self.assertEqual(uri_key(bits_def['uri']), uri_key(uri(net_path)))
        self.assertEqual(bits_def['range'], net_span('Bits'))
        # Hover on `Bits` shows struct Bits, docstring, and evaluated annotation value.
        bits_hover = client.result('textDocument/hover', at('Bits { bits', 0, 1))['contents']['value']
        self.assertIn('struct Bits', bits_hover)
        self.assertIn('Quantizes an unsigned field', bits_hover)
        self.assertIn('Evaluated annotation: `net::Bits { bits: 5 }`', bits_hover)
        # Bare `@net::Tag` hover shows defaulted evaluated value.
        tag_hover = client.result('textDocument/hover', at('@net::Tag', 0, 6))['contents']['value']
        self.assertIn('struct Tag', tag_hover)
        self.assertIn('Evaluated annotation: `net::Tag { label: "v1" }`', tag_hover)
        # Overridden `@net::Tag { label: "run" }` hover shows overridden value.
        tag_run_hover = client.result('textDocument/hover', at('@net::Tag { label', 0, 6))['contents']['value']
        self.assertIn('Evaluated annotation: `net::Tag { label: "run" }`', tag_run_hover)
        # Hovering on `@` or `{` of `@net::Bits { bits: 5 }` still shows the evaluated annotation.
        at_hover = client.result('textDocument/hover', at('@net::Bits', 0, 0))['contents']['value']
        self.assertIn('Evaluated annotation: `net::Bits { bits: 5 }`', at_hover)
        brace_hover = client.result('textDocument/hover', at('@net::Bits { bits', 0, 11))['contents']['value']
        self.assertIn('Evaluated annotation: `net::Bits { bits: 5 }`', brace_hover)
        self.assertEqual(client.stop(), 0)

    def test_ua7_annotation_completion_rename_and_const_for_inlay(self):
        # UA.7: target-filtered completion after `@m::`, `@meta::`, and re-exported `@json::`,
        # rename through `@net::Bits` uses across modules, and `x N fields` / `x N variants`
        # inlay hints on concrete `const for` (and omitted on generic `const for`).
        net_text = (
            'module net;\n\n'
            'import std::string::StringView;\n\n'
            '@meta::annotation("field")\n'
            'pub struct Bits {\n'
            '    pub bits: u8;\n'
            '}\n\n'
            '@meta::annotation("struct")\n'
            'pub ref struct Wire {\n'
            '    pub tag: StringView = "v1";\n'
            '}\n\n'
            '@meta::annotation("enum")\n'
            'pub struct EnumTag {}\n\n'
            '@meta::annotation("variant")\n'
            'pub struct VarTag {}\n\n'
            '@meta::annotation("fn")\n'
            'pub struct FnTag {}\n'
        )
        net_path = self.write('net.cx', net_text)
        self.write('app/task.cx', (
            'module app::task;\n'
            'pub import net::FnTag as no_share;\n'
            '@meta::annotation("fn") pub struct local {}\n'
            '@meta::annotation("fn") pub struct Trace {}\n'
        ))
        main_text = (
            'module main;\n\n'
            'import net;\n'
            'import std::json;\n'
            'import std::meta;\n\n'
            '@net::Wire\n'
            'pub struct Player {\n'
            '    @net::Bits { bits: 5 }\n'
            '    pub hp: u32;\n'
            '    @net::Bits { bits: 3 }\n'
            '    pub mp: u32;\n'
            '    secret: u32;\n'
            '}\n\n'
            '@net::EnumTag\n'
            'pub enum Msg {\n'
            '    @net::VarTag\n'
            '    Ping {\n'
            '        @net::Bits { bits: 2 }\n'
            '        seq: u32,\n'
            '    },\n'
            '    Pong,\n'
            '}\n\n'
            'fn count_generic<T: meta::Record>(): usize {\n'
            '    var n: usize = 0;\n'
            '    const for (f in meta::fields<T>()) {\n'
            '        discard f.name();\n'
            '        n += 1;\n'
            '    }\n'
            '    return n;\n'
            '}\n\n'
            '@net::FnTag\n'
            'fn main(): i32 {\n'
            '    var fields: usize = 0;\n'
            '    const for (f in meta::fields<Player>()) {\n'
            '        discard f.name();\n'
            '        fields += 1;\n'
            '    }\n'
            '    var variants: usize = 0;\n'
            '    const for (v in meta::variants<Msg>()) {\n'
            '        discard v.name();\n'
            '        variants += 1;\n'
            '    }\n'
            '    return (fields + variants) as i32 - 5;\n'
            '}\n'
        )
        main_path = self.write('main.cx', main_text)
        client = self.client(folders=[self.root])
        client.open(net_path, net_text, version=1)
        client.open(main_path, main_text, version=1)
        self.assertEqual(errors(client.diagnostics(main_path)), [])

        # Inlay hints: concrete `meta::fields<Player>()` has 3 visible (own-module) fields,
        # concrete `meta::variants<Msg>()` has 2 variants, generic `meta::fields<T>()` has none.
        hints = [h[0] for h in self.hints(client, main_path, main_text)]
        self.assertIn('x 3 fields', hints)
        self.assertIn('x 2 variants', hints)
        gen_start = main_text.index('fn count_generic')
        gen_end = main_text.index('@net::FnTag')
        gen_hints = [h[0] for h in self.hints(client, main_path, main_text, gen_start, gen_end)]
        self.assertFalse(any(h.startswith('x ') for h in gen_hints), gen_hints)

        # Target-filtered completion after `@net::`, `@meta::`, and re-exported `@json::`.
        ver = 1
        def complete_at(edited, marker, prefix_len):
            nonlocal ver
            ver += 1
            client.notify('textDocument/didChange', {
                'textDocument': {'uri': uri(main_path), 'version': ver},
                'contentChanges': [{'text': edited}],
            })
            pos = position(edited, edited.index(marker) + prefix_len, False)
            res = client.result('textDocument/completion', {
                'textDocument': {'uri': uri(main_path)},
                'position': pos,
            })
            return sorted(item['label'] for item in res['items'])

        self.assertEqual(
            complete_at(main_text.replace('@net::Wire', '@net::\n@net::Wire'), '@net::\n', 6),
            ['Wire'],
        )
        self.assertEqual(
            complete_at(main_text.replace('    @net::Bits { bits: 5 }', '    @net::\n    @net::Bits { bits: 5 }'), '@net::\n', 6),
            ['Bits'],
        )
        self.assertEqual(
            complete_at(main_text.replace('@net::EnumTag', '@net::\n@net::EnumTag'), '@net::\n', 6),
            ['EnumTag'],
        )
        self.assertEqual(
            complete_at(main_text.replace('    @net::VarTag', '    @net::\n    @net::VarTag'), '@net::\n', 6),
            ['VarTag'],
        )
        self.assertEqual(
            complete_at(main_text.replace('        @net::Bits { bits: 2 }', '        @net::\n        @net::Bits { bits: 2 }'), '@net::\n', 6),
            ['Bits'],
        )
        self.assertEqual(
            complete_at(main_text.replace('@net::FnTag', '@net::\n@net::FnTag'), '@net::\n', 6),
            ['FnTag'],
        )
        self.assertEqual(
            complete_at(main_text + '@task::\npub async fn go() {}\n', '@task::\n', 7),
            ['local', 'no_share'],
        )
        self.assertEqual(
            complete_at(main_text + '@task::\nfn go() {}\n', '@task::\n', 7), [],
        )
        # Reserved spellings shadow user annotations, including re-exports, even
        # when the declaration cannot accept the built-in. An alias avoids both.
        task_text = main_text.replace('import net;', 'import net;\nimport app::task;\nimport app::task as tags;')
        self.assertEqual(
            complete_at(task_text + '@task::\nfn go() {}\n', '@task::\n', 7),
            ['Trace'],
        )
        self.assertEqual(
            complete_at(task_text + '@tags::\nfn go() {}\n', '@tags::\n', 7),
            ['Trace', 'local', 'no_share'],
        )
        self.assertEqual(
            complete_at(task_text + '@task::\nasync fn go() {}\n', '@task::\n', 7),
            ['Trace', 'local', 'no_share'],
        )
        self.assertEqual(
            complete_at(main_text.replace('@net::Wire', '@meta::\n@net::Wire'), '@meta::\n', 7),
            ['annotation', 'fields'],
        )
        self.assertEqual(
            complete_at(main_text.replace('    @net::Bits { bits: 5 }', '    @json::\n    @net::Bits { bits: 5 }'), '@json::\n', 7),
            ['Default', 'Member', 'Skip', 'SkipIfNull'],
        )
        self.assertEqual(
            complete_at(main_text.replace('@net::Wire', '@json::\n@net::Wire'), '@json::\n', 7),
            ['DenyUnknown'],
        )

        # Restore clean text before rename check.
        ver += 1
        client.notify('textDocument/didChange', {
            'textDocument': {'uri': uri(main_path), 'version': ver},
            'contentChanges': [{'text': main_text}],
        })
        self.assertEqual(errors(client.diagnostics(main_path, version=ver)), [])

        prep = self.rename(client, main_path, main_text, 'Bits', None, method='textDocument/prepareRename')
        self.assertEqual(prep['result']['placeholder'], 'Bits')
        site = lambda path, txt, needle, occ=0: self.at(path, txt, needle, occ)[1:]
        changes = self.edits(self.rename(client, main_path, main_text, 'Bits', 'BitWidth'))
        self.assertEqual(changes, {
            uri_key(uri(net_path)): (1, {site(net_path, net_text, 'Bits')}, {'BitWidth'}),
            uri_key(uri(main_path)): (ver, {
                site(main_path, main_text, 'Bits', 0),
                site(main_path, main_text, 'Bits', 1),
                site(main_path, main_text, 'Bits', 2),
            }, {'BitWidth'}),
        })
        # Also rename starting from the annotation struct declaration in net.cx.
        from_decl = self.edits(self.rename(client, net_path, net_text, 'Bits', 'BitWidth'))
        self.assertEqual(from_decl, changes)
        self.assertEqual(client.stop(), 0)

    def at_range(self,r):
        return (r['start']['line'],r['start']['character'],r['end']['character'])

    def test_code_action_prefix_unused_binding(self):
        text=(
            'module main;\n'
            'fn helper(unused_param: i32): i32 {\n'
            '    let unused_val = 42;\n'
            '    return 0;\n'
            '}\n'
            'fn main(): i32 {\n'
            '    return helper(1);\n'
            '}\n'
        )
        main=self.write('unusedbinding/main.cx',text)
        client=self.client()
        client.open(main,text)
        got_diags=client.diagnostics(main)['diagnostics']
        self.assertEqual(
            sorted((d['code'],d['severity']) for d in got_diags),
            [('W0923',2),('W0924',2)],
            got_diags,
        )
        got=self.actions(client,main,text)
        self.assertIn("Prefix unused variable with '_'",got)
        self.assertIn("Prefix unused parameter with '_'",got)
        fixed=self.applied(text,got["Prefix unused variable with '_'"][0])
        self.assertIn('let _unused_val = 42;',fixed)
        fixed=self.applied(fixed,self.actions(client,main,fixed)["Prefix unused parameter with '_'"][0])
        self.assertIn('fn helper(_unused_param: i32): i32',fixed)
        self.change(client,main,2,fixed)
        self.assertEqual(client.diagnostics(main,2)['diagnostics'],[])
        self.assertEqual(client.stop(),0)

    def test_field_scoped_receiver_hover_and_actions(self):
        text=(
            'module main;\n'
            'struct World {\n'
            '    events: i32;\n'
            '    velocities: i32;\n'
            '}\n'
            'pub fn World.step(self: &mut World): i32 {\n'
            '    self.events += 1;\n'
            '    return self.velocities;\n'
            '}\n'
            'pub fn World.wide(self: &mut World.{events, velocities}): i32 {\n'
            '    return self.velocities;\n'
            '}\n'
            'fn main(): i32 { return 0; }\n'
        )
        main=self.write('rv_lsp/main.cx',text)
        client=self.client()
        client.open(main,text)
        diags=client.diagnostics(main)['diagnostics']
        self.assertEqual([(d['code'],d['severity']) for d in diags],[('W0929',2)],diags)

        hover=client.result('textDocument/hover',{
            'textDocument':{'uri':uri(main)},
            'position':position(text,text.index('step')+1,False),
        })
        self.assertIsNotNone(hover)
        self.assertIn('receiver view: `.{events, &velocities}`',hover['contents']['value'])

        got=self.actions(client,main,text)
        self.assertIn('Write inferred receiver view',got)
        self.assertIn('Narrow receiver view',got)
        wrote=self.applied(text,got['Write inferred receiver view'][0])
        self.assertIn('pub fn World.step(self: &mut World.{events, &velocities}): i32',wrote)
        narrowed=self.applied(wrote,self.actions(client,main,wrote)['Narrow receiver view'][0])
        self.assertIn('pub fn World.wide(self: &mut World.{&velocities}): i32',narrowed)
        self.change(client,main,2,narrowed)
        self.assertEqual(client.diagnostics(main,2)['diagnostics'],[])
        self.assertEqual(client.stop(),0)

if __name__=='__main__':
    unittest.main(verbosity=2)
