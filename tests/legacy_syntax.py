"""Adapters for archived source fixtures; original artifact bytes are never rewritten."""
import re

_TOKENS=re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|'
                   r'[A-Za-z_]\w*|\d[\w]*(?:\.[\d_]+)?(?:[eE][+-]?[\d_]+)?|::|[^\s]',re.S)
def tokens(text):
    return [m for m in _TOKENS.finditer(text)
            if not m[0].startswith(('//','/*','"',"'"))]

def module_prefixes(text):
    found=set()
    ts=tokens(text)
    for i,t in enumerate(ts):
        if t[0] not in ('module','import') or i+1>=len(ts): continue
        at=i+1; parts=[ts[at][0]]; at+=1
        while at+1<len(ts) and ts[at][0] in ('.','::') and ts[at+1][0].isidentifier():
            parts.append(ts[at+1][0]); at+=2
        alias=parts[-1]
        if at+1<len(ts) and ts[at][0]=='as': alias=ts[at+1][0]; at+=2
        if at>=len(ts) or ts[at][0]!=';': continue
        found.add(tuple(parts))
        if t[0]=='import': found.add((alias,))
    return found

def canonical_source(text,*,visibility=True,extra_prefixes=()):
    ts=tokens(text)
    edits={}
    prefixes=set(extra_prefixes)|module_prefixes(text)
    declarations=set()
    if visibility:
        edits.update({m.start():(m.end(),'pub') for m in ts if m[0]=='public'})
    for i,t in enumerate(ts):
        if t[0] not in ('module','import'): continue
        at=i+1
        while at<len(ts) and ts[at][0]!=';':
            declarations.add(at)
            if ts[at][0]=='.': edits[ts[at].start()]=(ts[at].end(),'::')
            at+=1
    shadowed={ts[i+1][0] for i,t in enumerate(ts[:-1]) if t[0] in ('let','var')}
    local_types={ts[i+1][0] for i,t in enumerate(ts[:-1]) if t[0] in ('struct','enum')}
    for i,t in enumerate(ts):
        if i in declarations or not t[0].isidentifier(): continue
        if i and ts[i-1][0] in ('.','::','fn'): continue
        for prefix in prefixes:
            if prefix[0] in shadowed or (len(prefix)==1 and prefix[0] in local_types): continue
            at=i; dots=[]; match=True
            for part in prefix:
                if at>=len(ts) or ts[at][0]!=part: match=False; break
                at+=1
                if at+1>=len(ts) or ts[at][0] not in ('.','::') or not ts[at+1][0].isidentifier():
                    match=False; break
                if ts[at][0]=='.': dots.append(ts[at])
                at+=1
            if match:
                edits.update({m.start():(m.end(),'::') for m in dots})
    for start,(end,value) in sorted(edits.items(),reverse=True):
        text=text[:start]+value+text[end:]
    return text
