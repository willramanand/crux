"""Reproducible fixed-input native kernels; correctness and retained work gate timing."""
import argparse
import ctypes
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import random
import re
import shutil
import statistics
import subprocess
import threading
import time

ROOT = Path(__file__).resolve().parents[1]


def execute(command, cwd, env, timeout=120):
    run = subprocess.run(list(map(str, command)), cwd=cwd, env=env, capture_output=True,
                         text=True, encoding="utf-8", errors="replace", timeout=timeout)
    if run.returncode:
        raise RuntimeError(f"{command}: exit {run.returncode}\n{run.stdout}\n{run.stderr}")
    return run.stdout


def cache_values(build):
    return {line.split(":", 1)[0]: line.split("=", 1)[1]
            for line in (build / "CMakeCache.txt").read_text().splitlines()
            if line and not line.startswith(("#", "//")) and ":" in line and "=" in line}


def mix(value):
    value ^= (value << 13) & 0xffffffff
    value ^= value >> 17
    return value ^ ((value << 5) & 0xffffffff)


def apply(columns, value):
    result = 0
    for bit in range(32):
        if value & (1 << bit):
            result ^= columns[bit]
    return result


def hash_reference(count):
    # Independent GF(2) jump-ahead oracle, checked against direct iteration first.
    columns = [mix(1 << bit) for bit in range(32)]
    value = 0x12345678
    for n in range(33):
        slow = 0x12345678
        for _ in range(n):
            slow = mix(slow)
        fast, power, remaining = value, columns, n
        while remaining:
            if remaining & 1:
                fast = apply(power, fast)
            power = [apply(power, item) for item in power]
            remaining >>= 1
        assert slow == fast
    while count:
        if count & 1:
            value = apply(columns, value)
        columns = [apply(columns, item) for item in columns]
        count >>= 1
    return value


def linear_reference(step, count, seed=0x12345678):
    # Jump-ahead for any GF(2)-linear 32-bit step, checked against direct iteration first.
    columns = [step(1 << bit) for bit in range(32)]
    for n in range(33):
        slow = seed
        for _ in range(n):
            slow = step(slow)
        fast, power, remaining = seed, columns, n
        while remaining:
            if remaining & 1:
                fast = apply(power, fast)
            power = [apply(power, item) for item in power]
            remaining >>= 1
        assert slow == fast
    value = seed
    while count:
        if count & 1:
            value = apply(columns, value)
        columns = [apply(columns, item) for item in columns]
        count >>= 1
    return value


AGGREGATE_KINDS = ("struct_step", "result_try", "optional", "enum_match", "array_param")
C_MIX = "static uint32_t mix(uint32_t x){x^=x<<13;x^=x>>17;x^=x<<5;return x;}\n"
CRUX_MIX = "y ^= y << 13; y ^= y >> 17; y ^= y << 5;"


def aggregate_sources(kind, count):
    """Aggregate-passing kernels (C reference only): every step is the xorshift state carried
    through one aggregate shape, so the jump-ahead oracle checks the full result."""
    if kind == "array_param":
        expected = linear_reference(lambda x: mix(x) ^ (x & 63), count)
    else:
        expected = hash_reference(count)
    crn = "module runtime_bench;\n"
    c = "#include <stdbool.h>\n#include <stdint.h>\n#include <stdlib.h>\n" + C_MIX
    c += "static uint32_t advance(uint32_t i){\n#ifdef CHECKED\nuint32_t next;if(__builtin_add_overflow(i,1u,&next))abort();return next;\n#else\nreturn i+1u;\n#endif\n}\n"
    loop = "for (var i: u32 = 0; i < n; i += 1)"
    check = f"if(kernel({count})=={expected}){{return 0;}}return 1;"
    c_main = f"int main(void){{return kernel({count}u)=={expected}u ? 0 : 1;}}\n"
    extra = {}
    if kind == "struct_step":
        # Extra C references (the `c` text stays byte-identical to R1/R1b's): `c_byptr` updates the
        # state in place through a pointer (no by-value copies); `c_x64` is the by-value twin with `x`
        # widened to 8 bytes. clang splits `c`'s state into `x` (4 B) + a 28-byte tail copied as
        # overlapping 8/4/16-byte pieces at +4/+0xc; `c_x64` copies 8-byte-aligned pieces instead.
        extra["c_byptr"] = c + "struct State{uint32_t x;uint64_t count,a,b;};\n"
        extra["c_byptr"] += "__attribute__((noinline)) static void step(struct State*s){s->x=mix(s->x);s->count+=1;}\n"
        extra["c_byptr"] += "__attribute__((noinline)) static uint32_t kernel(uint32_t n){struct State s={0x12345678,0,1,2};for(uint32_t i=0;i<n;i=advance(i)){step(&s);}return s.x;}\n"
        extra["c_x64"] = c + "struct State{uint64_t x,count,a,b;};\n"
        extra["c_x64"] += "__attribute__((noinline)) static struct State step(struct State s){s.x=mix((uint32_t)s.x);s.count+=1;return s;}\n"
        extra["c_x64"] += "__attribute__((noinline)) static uint32_t kernel(uint32_t n){struct State s={0x12345678,0,1,2};for(uint32_t i=0;i<n;i=advance(i)){s=step(s);}return (uint32_t)s.x;}\n"
        crn += "struct State { x: u32; count: u64; a: u64; b: u64; }\n"
        crn += "noinline fn step(s: State): State { var t: State = s; t.x ^= t.x << 13; t.x ^= t.x >> 17; t.x ^= t.x << 5; t.count += 1; return t; }\n"
        crn += f"noinline fn kernel(n: u32): u32 {{ var s: State = {{ x: 0x12345678, count: 0, a: 1, b: 2 }}; {loop} {{ s = step(s); }} return s.x; }}\n"
        c += "struct State{uint32_t x;uint64_t count,a,b;};\n"
        c += "__attribute__((noinline)) static struct State step(struct State s){s.x=mix(s.x);s.count+=1;return s;}\n"
        c += "__attribute__((noinline)) static uint32_t kernel(uint32_t n){struct State s={0x12345678,0,1,2};for(uint32_t i=0;i<n;i=advance(i)){s=step(s);}return s.x;}\n"
    elif kind == "result_try":
        crn += "enum StepError { zero, }\n"
        crn += f"noinline fn step(x: u32): u32 fails StepError {{ if (x == 0) {{ return err(.zero); }} var y: u32 = x; {CRUX_MIX} return ok(y); }}\n"
        crn += f"noinline fn kernel(n: u32): u32 fails StepError {{ var x: u32 = 0x12345678; {loop} {{ x = try step(x); }} return ok(x); }}\n"
        check = f"let r: u32 = match kernel({count}) {{ ok(v) => v, err(_) => 0, }}; if (r == {expected}) {{ return 0; }} return 1;"
        c += "struct StepResult{int32_t tag;uint32_t value;};\n"
        c += "__attribute__((noinline)) static struct StepResult step(uint32_t x){struct StepResult r={0,0};if(x==0){r.tag=1;return r;}r.value=mix(x);return r;}\n"
        c += "__attribute__((noinline)) static struct StepResult kernel(uint32_t n){uint32_t x=0x12345678;for(uint32_t i=0;i<n;i=advance(i)){struct StepResult r=step(x);if(r.tag){return r;}x=r.value;}struct StepResult done={0,x};return done;}\n"
        c_main = f"int main(void){{struct StepResult r=kernel({count}u);return r.tag==0&&r.value=={expected}u ? 0 : 1;}}\n"
    elif kind == "optional":
        crn += f"noinline fn step(x: u32): u32? {{ if (x == 0) {{ return null; }} var y: u32 = x; {CRUX_MIX} return y; }}\n"
        crn += f"noinline fn kernel(n: u32): u32 {{ var x: u32 = 0x12345678; {loop} {{ x = step(x) ?? 1; }} return x; }}\n"
        c += "struct Opt{bool present;uint32_t value;};\n"
        c += "__attribute__((noinline)) static struct Opt step(uint32_t x){struct Opt o={false,0};if(x==0){return o;}o.present=true;o.value=mix(x);return o;}\n"
        c += "__attribute__((noinline)) static uint32_t kernel(uint32_t n){uint32_t x=0x12345678;for(uint32_t i=0;i<n;i=advance(i)){struct Opt o=step(x);x=o.present?o.value:1u;}return x;}\n"
    elif kind == "enum_match":
        crn += "enum Parity { even { v: u32 }, odd { v: u32 }, }\n"
        crn += f"noinline fn step(x: u32): Parity {{ var y: u32 = x; {CRUX_MIX} if ((y & 1) == 0) {{ return Parity.even {{ v: y }}; }} return Parity.odd {{ v: y }}; }}\n"
        crn += f"noinline fn kernel(n: u32): u32 {{ var x: u32 = 0x12345678; {loop} {{ x = match step(x) {{ .even {{ v }} => v, .odd {{ v }} => v, }}; }} return x; }}\n"
        c += "struct Parity{int32_t tag;uint32_t v;};\n"
        c += "__attribute__((noinline)) static struct Parity step(uint32_t x){uint32_t y=mix(x);struct Parity p={(int32_t)(y&1u),y};return p;}\n"
        c += "__attribute__((noinline)) static uint32_t kernel(uint32_t n){uint32_t x=0x12345678;for(uint32_t i=0;i<n;i=advance(i)){struct Parity p=step(x);switch(p.tag){case 0:x=p.v;break;case 1:x=p.v;break;default:__builtin_unreachable();}}return x;}\n"
    else:
        table = ", ".join(str(k) for k in range(64))
        crn += f"noinline fn step(table: u8[64], x: u32): u32 {{ var y: u32 = x; {CRUX_MIX} return y ^ (table[(x & 63) as usize] as u32); }}\n"
        crn += f"noinline fn kernel(n: u32): u32 {{ let table: u8[64] = [{table}]; var x: u32 = 0x12345678; {loop} {{ x = step(table, x); }} return x; }}\n"
        c += "struct Table{uint8_t t[64];};\n"
        c += "__attribute__((noinline)) static uint32_t step(struct Table table,uint32_t x){return mix(x)^table.t[x&63u];}\n"
        c += f"__attribute__((noinline)) static uint32_t kernel(uint32_t n){{struct Table table={{{{{table}}}}};uint32_t x=0x12345678;for(uint32_t i=0;i<n;i=advance(i)){{x=step(table,x);}}return x;}}\n"
    crn += f"fn main(): i32 {{ {check} }}\n"
    c += c_main
    return {"crux": crn, "c": c, **{name: text + c_main for name, text in extra.items()}, "cpp": None, "rust": None}, expected


def particle_reference(count):
    x, y, vx, vy = .25, -.5, .125, -.0625
    for _ in range(count):
        vx = (vx + .00001) * .999999
        vy = (vy - .00002) * .999998
        x = x + vx
        y = y + vy
    return x + y + vx + vy


SIMD_KINDS = ("simd_dot", "simd_saxpy", "simd_utf8", "simd_matmul")
# H7.6: SSE kernels, Crux `std::arch::x86_64` vs the same `<immintrin.h>` calls in C. Both fill
# their buffers from one xorshift stream; each rep stores into the buffer so no rep is hoisted.
# Buffers are locals and indices size_t on both sides (H7 review: like-for-like).
# The oracle is a scalar C program (-O0, same lane order, no contraction) run once per count.
CRUX_FILL = ("var s: u32 = 0x12345678;\n"
             "for (var i: usize = 0; i < 4096; i += 1) {{\n"
             "    s ^= s << 13; s ^= s >> 17; s ^= s << 5; x[i] = (s >> 8) as f32 * {unit};\n"
             "    s ^= s << 13; s ^= s >> 17; s ^= s << 5; y[i] = (s >> 8) as f32 * {unit};\n"
             "}}\n").format(unit="0.000000059604644775390625")
C_FILL = ("uint32_t s=0x12345678;for(int i=0;i<4096;i++){s=mix(s);x[i]=(float)(s>>8)*(1.0f/16777216.0f);"
          "s=mix(s);y[i]=(float)(s>>8)*(1.0f/16777216.0f);}\n")
C_ROT = "static uint32_t bits(float f){uint32_t b;memcpy(&b,&f,4);return b;}\n"
MATMUL_B = "0.6,-0.8,0,0, 0.8,0.6,0,0, 0,0,0.6,-0.8, 0,0,0.8,0.6"


def simd_c(kind, scalar):
    """The C intrinsics twin (scalar=False) or the scalar oracle (scalar=True) of `kind`."""
    c = "#include <stdint.h>\n#include <string.h>\n#include <stdio.h>\n#include <emmintrin.h>\n"
    c += C_MIX + C_ROT
    if kind == "simd_dot":
        c += "__attribute__((noinline)) static uint32_t kernel(uint32_t n){float x[4096],y[4096];" + C_FILL
        c += "uint32_t h=0;for(uint32_t r=0;r<n;r++){"
        if scalar:
            c += "float a[4]={0,0,0,0};for(int i=0;i<4096;i+=4)for(int j=0;j<4;j++)a[j]=a[j]+x[i+j]*y[i+j];"
        else:
            c += ("__m128 acc=_mm_setzero_ps();for(int i=0;i<4096;i+=4)"
                  "acc=_mm_add_ps(acc,_mm_mul_ps(_mm_loadu_ps(x+i),_mm_loadu_ps(y+i)));"
                  "float a[4];_mm_storeu_ps(a,acc);")
        c += "float d=(a[0]+a[1])+(a[2]+a[3]);h=((h<<5)|(h>>27))^bits(d);x[r&4095]+=1.0f;}return h;}\n"
    elif kind == "simd_saxpy":
        c += "__attribute__((noinline)) static uint32_t kernel(uint32_t n){float x[4096],y[4096];" + C_FILL
        c += "uint32_t h=0;for(uint32_t r=0;r<n;r++){"
        if scalar:
            c += "for(int i=0;i<4096;i++)y[i]=0.5f*x[i]+y[i];"
        else:
            c += ("__m128 va=_mm_set1_ps(0.5f);for(int i=0;i<4096;i+=4)"
                  "_mm_storeu_ps(y+i,_mm_add_ps(_mm_mul_ps(va,_mm_loadu_ps(x+i)),_mm_loadu_ps(y+i)));")
        c += "h=((h<<5)|(h>>27))^bits(y[r&4095]);x[r&4095]+=1.0f;}return h;}\n"
    elif kind == "simd_utf8":
        c += ("static int valid(const uint8_t*b,size_t len){size_t i=0;while(i<len){"
              + ("" if scalar else
                 "if(i+16<=len&&_mm_movemask_epi8(_mm_loadu_si128((const __m128i*)(b+i)))==0){i+=16;continue;}")
              + "uint8_t b0=b[i];if(b0<0x80){i+=1;}"
              "else if(b0<0xC2){return 0;}"
              "else if(b0<0xE0){if(i+1>=len||(b[i+1]&0xC0)!=0x80)return 0;i+=2;}"
              "else if(b0<0xF0){if(i+2>=len||(b[i+1]&0xC0)!=0x80||(b[i+2]&0xC0)!=0x80)return 0;"
              "if(b0==0xE0&&b[i+1]<0xA0)return 0;if(b0==0xED&&b[i+1]>0x9F)return 0;i+=3;}"
              "else if(b0<0xF5){if(i+3>=len||(b[i+1]&0xC0)!=0x80||(b[i+2]&0xC0)!=0x80||(b[i+3]&0xC0)!=0x80)return 0;"
              "if(b0==0xF0&&b[i+1]<0x90)return 0;if(b0==0xF4&&b[i+1]>0x8F)return 0;i+=4;}"
              "else{return 0;}}return 1;}\n")
        c += ("__attribute__((noinline)) static uint32_t kernel(uint32_t n){uint8_t buf[65536];for(size_t i=0;i<65536;i++)"
              "buf[i]=(uint8_t)('a'+i%26);for(size_t l=0;l<65536;l+=256){buf[l+100]=0xC3;buf[l+101]=0xA9;"
              "buf[l+200]=0xE2;buf[l+201]=0x82;buf[l+202]=0xAC;buf[l+240]=0xF0;buf[l+241]=0x9F;"
              "buf[l+242]=0x98;buf[l+243]=0x80;}uint32_t h=0;for(uint32_t r=0;r<n;r++){"
              "buf[65530]=(r&1)?0xFF:'x';h+=(uint32_t)valid(buf,65536);}return h;}\n")
    else:
        c += ("__attribute__((noinline)) static uint32_t kernel(uint32_t n){float a[16],c[16];"
              "const float b[16]={" + MATMUL_B + "};uint32_t s=0x12345678;"
              "for(int i=0;i<16;i++){s=mix(s);a[i]=(float)(s>>8)*(1.0f/16777216.0f);}"
              "uint32_t h=0;for(uint32_t r=0;r<n;r++){")
        if scalar:
            c += ("for(int i=0;i<4;i++)for(int j=0;j<4;j++)c[i*4+j]=((a[i*4]*b[j]+a[i*4+1]*b[4+j])"
                  "+a[i*4+2]*b[8+j])+a[i*4+3]*b[12+j];memcpy(a,c,sizeof a);")
        else:
            c += ("__m128 b0=_mm_loadu_ps(b),b1=_mm_loadu_ps(b+4),b2=_mm_loadu_ps(b+8),b3=_mm_loadu_ps(b+12);"
                  "for(int i=0;i<4;i++){__m128 row=_mm_loadu_ps(a+i*4);"
                  "__m128 t=_mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(row,row,0x00),b0),"
                  "_mm_mul_ps(_mm_shuffle_ps(row,row,0x55),b1));"
                  "t=_mm_add_ps(t,_mm_mul_ps(_mm_shuffle_ps(row,row,0xAA),b2));"
                  "t=_mm_add_ps(t,_mm_mul_ps(_mm_shuffle_ps(row,row,0xFF),b3));_mm_storeu_ps(c+i*4,t);}"
                  "memcpy(a,c,sizeof a);")
        c += "h=((h<<5)|(h>>27))^bits(a[r&15]);}return h;}\n"
    return c


def simd_crux(kind, count, expected):
    crn = "module runtime_bench;\nimport std::arch::x86_64;\nimport std::memory;\n"
    rot = "h = ((h << 5) | (h >> 27)) ^ "
    if kind in ("simd_dot", "simd_saxpy"):
        crn += ("noinline fn kernel(n: u32): u32 {\nvar x: f32[4096] = [0.0; 4096];\n"
                "var y: f32[4096] = [0.0; 4096];\n" + CRUX_FILL + "var h: u32 = 0;\n"
                "for (var r: u32 = 0; r < n; r += 1) {\n")
        if kind == "simd_dot":
            crn += ("var acc = x86_64::_mm_setzero_ps();\n"
                    "for (var i: usize = 0; i < 4096; i += 4) { unsafe {\n"
                    "acc = x86_64::_mm_add_ps(acc, x86_64::_mm_mul_ps(x86_64::_mm_loadu_ps(&raw x[i]),"
                    " x86_64::_mm_loadu_ps(&raw y[i])));\n} }\n"
                    "let a = acc.repr();\nlet d: f32 = (a[0] + a[1]) + (a[2] + a[3]);\n"
                    + rot + "memory::bitcast<u32>(d);\n")
        else:
            crn += ("let va = x86_64::_mm_set1_ps(0.5);\n"
                    "for (var i: usize = 0; i < 4096; i += 4) { unsafe {\n"
                    "x86_64::_mm_storeu_ps(&raw mut y[i], x86_64::_mm_add_ps(x86_64::_mm_mul_ps(va,"
                    " x86_64::_mm_loadu_ps(&raw x[i])), x86_64::_mm_loadu_ps(&raw y[i])));\n} }\n"
                    + rot + "memory::bitcast<u32>(y[(r & 4095) as usize]);\n")
        crn += "x[(r & 4095) as usize] += 1.0;\n}\nreturn h;\n}\n"
    elif kind == "simd_utf8":
        fail = "{ ok = false; break; }"
        crn += ("import std::arch::x86_64::M128i;\n"
                "fn cont(b: u8): bool { return (b & 0xC0) == 0x80; }\n"
                "noinline fn kernel(n: u32): u32 {\nvar buf: u8[65536] = [0; 65536];\n"
                "for (var i: usize = 0; i < 65536; i += 1) { buf[i] = (0x61 + i % 26) as u8; }\n"
                "for (var l: usize = 0; l < 65536; l += 256) {\n"
                "buf[l + 100] = 0xC3; buf[l + 101] = 0xA9; buf[l + 200] = 0xE2; buf[l + 201] = 0x82;\n"
                "buf[l + 202] = 0xAC; buf[l + 240] = 0xF0; buf[l + 241] = 0x9F; buf[l + 242] = 0x98;\n"
                "buf[l + 243] = 0x80;\n}\nlet len: usize = 65536;\nvar h: u32 = 0;\n"
                "for (var r: u32 = 0; r < n; r += 1) {\n"
                "if ((r & 1) == 1) { buf[65530] = 0xFF; } else { buf[65530] = 0x78; }\n"
                "var ok = true;\nvar i: usize = 0;\nwhile (i < len) {\n"
                "if (i + 16 <= len) {\nvar m: i32 = 0;\n"
                "unsafe { m = x86_64::_mm_movemask_epi8(x86_64::_mm_loadu_si128((&raw buf[i]).cast<M128i>())); }\n"
                "if (m == 0) { i += 16; continue; }\n}\n"
                "let b0 = buf[i];\n"
                "if (b0 < 0x80) { i += 1; }\n"
                "else if (b0 < 0xC2) " + fail + "\n"
                "else if (b0 < 0xE0) { if (i + 1 >= len || !cont(buf[i + 1])) " + fail + " i += 2; }\n"
                "else if (b0 < 0xF0) {\nif (i + 2 >= len || !cont(buf[i + 1]) || !cont(buf[i + 2])) " + fail + "\n"
                "if (b0 == 0xE0 && buf[i + 1] < 0xA0) " + fail + "\n"
                "if (b0 == 0xED && buf[i + 1] > 0x9F) " + fail + "\ni += 3;\n}\n"
                "else if (b0 < 0xF5) {\nif (i + 3 >= len || !cont(buf[i + 1]) || !cont(buf[i + 2]) || !cont(buf[i + 3])) " + fail + "\n"
                "if (b0 == 0xF0 && buf[i + 1] < 0x90) " + fail + "\n"
                "if (b0 == 0xF4 && buf[i + 1] > 0x8F) " + fail + "\ni += 4;\n}\n"
                "else " + fail + "\n}\nif (ok) { h += 1; }\n}\nreturn h;\n}\n")
    else:
        crn += ("import std::arch::x86_64::M128;\n"
                "noinline fn kernel(n: u32): u32 {\nvar a: f32[16] = [0.0; 16];\nvar c: f32[16] = [0.0; 16];\n"
                "let b: f32[16] = [" + ", ".join(
                    x.strip() if "." in x else x.strip() + ".0" for x in MATMUL_B.split(",")) + "];\n"
                "var s: u32 = 0x12345678;\n"
                "for (var i: usize = 0; i < 16; i += 1) { s ^= s << 13; s ^= s >> 17; s ^= s << 5;"
                " a[i] = (s >> 8) as f32 * 0.000000059604644775390625; }\n"
                "var h: u32 = 0;\nfor (var r: u32 = 0; r < n; r += 1) { unsafe {\n"
                "let b0 = x86_64::_mm_loadu_ps(&raw b[0]); let b1 = x86_64::_mm_loadu_ps(&raw b[4]);\n"
                "let b2 = x86_64::_mm_loadu_ps(&raw b[8]); let b3 = x86_64::_mm_loadu_ps(&raw b[12]);\n"
                "for (var i: usize = 0; i < 16; i += 4) {\n"
                "let row = x86_64::_mm_loadu_ps(&raw a[i]);\n"
                "var t = x86_64::_mm_add_ps(x86_64::_mm_mul_ps(x86_64::_mm_shuffle_ps(row, row, 0x00), b0),"
                " x86_64::_mm_mul_ps(x86_64::_mm_shuffle_ps(row, row, 0x55), b1));\n"
                "t = x86_64::_mm_add_ps(t, x86_64::_mm_mul_ps(x86_64::_mm_shuffle_ps(row, row, 0xAA), b2));\n"
                "t = x86_64::_mm_add_ps(t, x86_64::_mm_mul_ps(x86_64::_mm_shuffle_ps(row, row, 0xFF), b3));\n"
                "x86_64::_mm_storeu_ps(&raw mut c[i], t);\n}\n} a = c;\n"
                + rot + "memory::bitcast<u32>(a[(r & 15) as usize]);\n}\nreturn h;\n}\n")
    crn += f"fn main(): i32 {{ if (kernel({count}) == {expected}) {{ return 0; }} return 1; }}\n"
    return crn


def simd_sources(kind, count, clang, work, env):
    """Texts + the scalar oracle's checksum (built -O0, no contraction, run once)."""
    folder = work / kind / "oracle"
    folder.mkdir(parents=True, exist_ok=True)
    source, binary = folder / "oracle.c", folder / ("oracle.exe" if os.name == "nt" else "oracle")
    source.write_text(simd_c(kind, True) + f'int main(void){{printf("%u\\n",kernel({count}u));return 0;}}\n')
    execute([clang, "-O0", "-ffp-contract=off", source, "-o", binary], folder, env)
    expected = int(execute([binary], folder, env).strip())
    c = simd_c(kind, False) + f"int main(void){{return kernel({count}u)=={expected}u ? 0 : 1;}}\n"
    return {"crux": simd_crux(kind, count, expected), "c": c, "cpp": None, "rust": None}, expected


def sources(kind, count):
    expected = hash_reference(count) if kind == "hash" else particle_reference(count)
    crn = "module runtime_bench;\n"
    c = "#include <stdint.h>\n#include <stdlib.h>\n"
    c += "static uint32_t advance(uint32_t i){\n#ifdef CHECKED\nuint32_t next;if(__builtin_add_overflow(i,1u,&next))abort();return next;\n#else\nreturn i+1u;\n#endif\n}\n"
    rust = "fn advance(i:u32)->u32 { if cfg!(checked) { i.checked_add(1).unwrap() } else { i.wrapping_add(1) } }\n"
    if kind == "hash":
        crn += "noinline fn kernel(n:u32):u32{var x:u32=0x12345678;for(var i:u32=0;i<n;i+=1){x^=x<<13;x^=x>>17;x^=x<<5;}return x;}\n"
        c += "__attribute__((noinline)) static uint32_t kernel(uint32_t n){uint32_t x=0x12345678;for(uint32_t i=0;i<n;i=advance(i)){x^=x<<13;x^=x>>17;x^=x<<5;}return x;}\n"
        rust += "#[inline(never)] fn kernel(n:u32)->u32 { let mut x:u32=0x12345678;let mut i=0;while i<n{x^=x<<13;x^=x>>17;x^=x<<5;i=advance(i);}x}\n"
        literal = str(expected)
    else:
        crn += "struct Particle{x:f64;y:f64;vx:f64;vy:f64;}\nnoinline fn kernel(n:u32):f64{var p:Particle={x:0.25,y:-0.5,vx:0.125,vy:-0.0625};for(var i:u32=0;i<n;i+=1){p.vx=(p.vx+0.00001)*0.999999;p.vy=(p.vy-0.00002)*0.999998;p.x=p.x+p.vx;p.y=p.y+p.vy;}return p.x+p.y+p.vx+p.vy;}\n"
        c += "struct Particle{double x,y,vx,vy;};\n__attribute__((noinline)) static double kernel(uint32_t n){struct Particle p={.25,-.5,.125,-.0625};for(uint32_t i=0;i<n;i=advance(i)){p.vx=(p.vx+.00001)*.999999;p.vy=(p.vy-.00002)*.999998;p.x=p.x+p.vx;p.y=p.y+p.vy;}return p.x+p.y+p.vx+p.vy;}\n"
        rust += "#[repr(C)] struct Particle{x:f64,y:f64,vx:f64,vy:f64}\n#[inline(never)] fn kernel(n:u32)->f64{let mut p=Particle{x:0.25,y:-0.5,vx:0.125,vy:-0.0625};let mut i=0;while i<n{p.vx=(p.vx+0.00001)*0.999999;p.vy=(p.vy-0.00002)*0.999998;p.x=p.x+p.vx;p.y=p.y+p.vy;i=advance(i);}p.x+p.y+p.vx+p.vy}\n"
        literal = repr(expected)
    crn += f"fn main():i32{{if(kernel({count})=={literal}){{return 0;}}return 1;}}\n"
    c += f"int main(void){{return kernel({count}u)=={literal} ? 0 : 1;}}\n"
    rust += f"fn main(){{std::process::exit(if kernel({count})=={literal} {{0}} else {{1}});}}\n"
    return {"crux": crn, "c": c, "cpp": c, "rust": rust}, expected


def retained_kernel(objdump, obj, folder, env):
    assembly = execute([objdump, "-d", "-r", "--demangle", "--no-show-raw-insn", obj], folder, env)
    (folder / "assembly.txt").write_text(assembly, encoding="utf-8")
    blocks = re.split(r"(?m)^\s*[0-9a-f]+ <", assembly)
    kernels = [block for block in blocks if "kernel" in block.splitlines()[0]]
    if not kernels:
        raise RuntimeError(f"no inspectable kernel symbol: {obj}")
    backedges = []
    for block in kernels:
        for match in re.finditer(r"(?m)^\s*([0-9a-f]+):\s+j\w+\s+(?:0x)?([0-9a-f]+)\b", block):
            if int(match[2], 16) < int(match[1], 16):
                backedges.append(match[0].strip())
    if not backedges:
        raise RuntimeError(f"kernel contains no retained native loop: {obj}")
    sections=execute([objdump,"-h",obj],folder,env)
    text_bytes=sum(int(size,16) for name,size in re.findall(r"(?m)^\s*\d+\s+(\S+)\s+([0-9a-f]+)",sections) if name.startswith(".text"))
    return {"kernel_backedges": backedges, "kernel_assembly": kernels, "object_text_bytes":text_bytes,
            "assembly_sha256": hashlib.sha256(assembly.encode()).hexdigest()}


FUNCTION = re.compile(r"^[0-9a-f]+ <(.+)>:$")
RELOCATION = re.compile(r"^\s*[0-9a-f]+:\s+(?:IMAGE_REL_\w+|R_X86_64_\w+)\s+(\S+)")
INSTRUCTION = re.compile(r"^\s*([0-9a-f]+):\s+([a-z][\w.]*)\s*(.*)$")
SHIFT = re.compile(r"^(?:sh[lr]|sa[lr])[bwlqx]?$")


def functions(assembly):
    """`llvm-objdump -d -r` text -> {symbol: [[address, mnemonic, operands, relocation symbol]]}."""
    table, current = {}, None
    for line in assembly.splitlines():
        header = FUNCTION.match(line)
        if header:
            current = table.setdefault(header[1], [])
        elif current is not None and (relocation := RELOCATION.match(line)):
            if current:
                current[-1][3] = re.sub(r"[-+]0x[0-9a-f]+$", "", relocation[1]).removeprefix(".text.")
        elif current is not None and (instruction := INSTRUCTION.match(line)):
            current.append([int(instruction[1], 16), instruction[2], instruction[3], None])
    return table


def callee(instruction):
    # The relocation names the target in an object; an in-section call resolved by the assembler
    # (ELF) shows it as an exact `<symbol>` (no offset) instead.
    exact = re.search(r"<([^>+]+)>", instruction[2])
    return instruction[3] or (exact[1] if exact else None)


def is_step(name):
    return name is not None and re.search(r"(?:^|[$.])step$", name) is not None


def backedges(body):
    addresses = {item[0] for item in body}
    found = []
    for address, mnemonic, operands, _ in body:
        target = re.match(r"(?:0x)?([0-9a-f]+)\b", operands)
        if mnemonic.startswith("j") and target and int(target[1], 16) < address and int(target[1], 16) in addresses:
            found.append((int(target[1], 16), address))
    return found


def call_site_evidence(assembly, iterations):
    """struct_step: prove `kernel` calls `step` once per iteration, `iterations` times per run.
    The output oracle needs `iterations` xorshift rounds. `step` is straight-line with exactly the
    round's 3 shifts and `kernel` has none, so every round is one `step` call; and exactly one call
    to `step` sits inside `kernel`'s loop. Fails when the call is inlined, elided or moved out of the
    loop. Instruction counts = the hot path (loop body + `step` entry to first `ret`, branches not taken)."""
    table = functions(assembly)
    kernels = [name for name in table if name == "kernel" or name.endswith("$kernel")]
    steps = [name for name in table if is_step(name)]
    if len(kernels) != 1:
        raise RuntimeError(f"struct_step: expected one kernel symbol, found {kernels}")
    kernel = table[kernels[0]]
    if any(SHIFT.match(item[1]) for item in kernel):
        raise RuntimeError("struct_step: kernel shifts itself (step inlined or its work moved into the loop)")
    if len(steps) != 1:
        raise RuntimeError(f"struct_step: expected one out-of-line step symbol, found {steps}")
    step = table[steps[0]]
    if backedges(step) or sum(1 for item in step if SHIFT.match(item[1])) != 3:
        raise RuntimeError("struct_step: step is not one straight-line xorshift round")
    loops = []
    for start, end in backedges(kernel):
        body = [item for item in kernel if start <= item[0] <= end]
        calls = [item for item in body if item[1].startswith("call") and is_step(callee(item))]
        if calls:
            loops.append((start, end, body, calls))
    if len(loops) != 1 or len(loops[0][3]) != 1:
        raise RuntimeError("struct_step: kernel loop does not hold exactly one call to step")
    start, end, body, _ = loops[0]
    returns = [index for index, item in enumerate(step) if item[1].startswith("ret")]
    hot_step = len(step) if not returns else returns[0] + 1
    return {"kernel": kernels[0], "step": steps[0], "loop": f"{start:x}-{end:x}",
            "step_calls_per_iteration": 1, "step_calls_per_run": iterations,
            "loop_instructions": len(body), "step_hot_path_instructions": hot_step,
            "static_instructions_per_iteration": len(body) + hot_step}


def callgrind_counts(valgrind, binary, folder, env, iterations):
    """One callgrind run (Linux): exact dynamic `step` calls and retired-instruction counts (Ir)."""
    output = folder / "callgrind.out"
    execute([valgrind, "--tool=callgrind", "--compress-strings=no", "--compress-pos=no",
             f"--callgrind-out-file={output}", binary], folder, env, timeout=3600)
    self_ir, calls, total, function, called, pending = {}, {}, None, None, None, None
    for line in output.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("fn="):
            function = line[3:]
        elif line.startswith("cfn="):
            called = line[4:]
        elif line.startswith("calls="):
            pending = int(line[6:].split()[0])
        elif line.startswith(("totals:", "summary:")):
            total = int(line.split()[1])
        elif line[:1].isdigit():
            fields = line.split()
            if pending is not None:
                calls[(function, called)] = calls.get((function, called), 0) + pending
                pending = None
            elif len(fields) > 1:
                self_ir[function] = self_ir.get(function, 0) + int(fields[1])
    kernel = next((name for name in self_ir if name == "kernel" or name.endswith("$kernel")), None)
    step = next((name for name in self_ir if is_step(name)), None)
    if kernel is None or step is None:
        missing = " and ".join(label for label, name in (("kernel", kernel), ("step", step)) if name is None)
        raise RuntimeError(f"callgrind: no {missing} function in the profile ({len(self_ir)} functions seen)")
    step_calls = sum(count for (caller, target), count in calls.items() if is_step(target))
    if step_calls != iterations:
        raise RuntimeError(f"callgrind: {step_calls} calls to step, expected {iterations}")
    return {"tool": "callgrind", "total_ir": total, "kernel_self_ir": self_ir[kernel], "step_self_ir": self_ir[step],
            "step_calls": step_calls, "instructions_per_iteration": (self_ir[kernel] + self_ir[step]) / iterations,
            "program_instructions_per_iteration": total / iterations}


def memory_bytes(process):
    if os.name != "nt":
        try:
            status = Path(f"/proc/{process.pid}/status").read_text()
            return int(re.search(r"VmHWM:\s+(\d+)", status)[1]) * 1024
        except (OSError, TypeError):
            return 0
    class Counters(ctypes.Structure):
        _fields_ = [("cb", ctypes.c_ulong), ("faults", ctypes.c_ulong)] + [
            (name, ctypes.c_size_t) for name in ("peak", "working", "quota_peak_paged", "quota_paged",
                "quota_peak_nonpaged", "quota_nonpaged", "pagefile", "peak_pagefile")]
    counters = Counters()
    counters.cb = ctypes.sizeof(counters)
    function = ctypes.windll.psapi.GetProcessMemoryInfo
    function.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_ulong]
    return counters.peak if function(int(process._handle), ctypes.byref(counters), counters.cb) else 0


def trial(binary, env):
    if os.name!="nt":
        import resource
        cpu_before=resource.getrusage(resource.RUSAGE_CHILDREN)
    start = time.perf_counter_ns()
    process = subprocess.Popen([str(binary)], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    stop, peaks = threading.Event(), []
    def sample():
        while not stop.is_set():
            peaks.append(memory_bytes(process))
            stop.wait(.005)
    thread = threading.Thread(target=sample)
    thread.start()
    try:
        _, error = process.communicate(timeout=30)
        elapsed = (time.perf_counter_ns() - start) / 1e6
        if process.returncode:
            raise RuntimeError(f"{binary}: incorrect result, exit {process.returncode}, {error!r}")
        measured={"wall_ms": elapsed, "sampled_peak_rss_bytes": max(peaks, default=0)}
        if os.name=="nt":
            from ctypes import wintypes
            times=[wintypes.FILETIME() for _ in range(4)]
            get_times=ctypes.windll.kernel32.GetProcessTimes
            get_times.argtypes=[ctypes.c_void_p,*([ctypes.c_void_p]*4)]
            if get_times(int(process._handle),*[ctypes.byref(item) for item in times]):
                values=[(item.dwHighDateTime<<32)|item.dwLowDateTime for item in times]
                measured.update(kernel_cpu_ms=values[2]/10000,user_cpu_ms=values[3]/10000)
            cycles=ctypes.c_ulonglong()
            get_cycles=ctypes.windll.kernel32.QueryProcessCycleTime
            get_cycles.argtypes=[ctypes.c_void_p,ctypes.POINTER(ctypes.c_ulonglong)]
            if get_cycles(int(process._handle),ctypes.byref(cycles)):measured["process_cycles"]=cycles.value
        else:
            cpu_after=resource.getrusage(resource.RUSAGE_CHILDREN)
            measured.update(user_cpu_ms=(cpu_after.ru_utime-cpu_before.ru_utime)*1000,kernel_cpu_ms=(cpu_after.ru_stime-cpu_before.ru_stime)*1000)
        return measured
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
        stop.set()
        thread.join()


def summarize(trials):
    samples = [trial["wall_ms"] for trial in trials]
    median = statistics.median(samples)
    return {"median_ms": median, "min_ms": min(samples), "max_ms": max(samples),
            "regression_review_threshold_ms": max(samples),
            "p95_nearest_rank_ms": sorted(samples)[math.ceil(len(samples) * .95) - 1],
            "mad_ms": statistics.median(abs(sample - median) for sample in samples),
            "stdev_ms": statistics.stdev(samples) if len(samples) > 1 else None,
            "cpu_median_ms": statistics.median(trial["user_cpu_ms"] + trial["kernel_cpu_ms"] for trial in trials)
            if all("user_cpu_ms" in trial for trial in trials) else None,
            "process_cycles_median": statistics.median(trial["process_cycles"] for trial in trials)
            if all("process_cycles" in trial for trial in trials) else None}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--baseline", type=Path, help="review median against a compatible baseline's observed maximum")
    parser.add_argument("--cpu", type=int, default=2, help="pin this benchmark and its child programs to one logical CPU")
    parser.add_argument("--workload", choices=("all","hash","particle","aggregates",*AGGREGATE_KINDS,"simd",*SIMD_KINDS), default="all",
                        help="all = hash + particle; aggregates = the aggregate-passing kernels (C reference); "
                             "simd = the H7.6 SSE kernels (C intrinsics twin)")
    parser.add_argument("--samples", type=int, default=7)
    parser.add_argument("--warmup", type=int, default=2)
    parser.add_argument("--hash-iterations", type=int, default=200_000_000)
    parser.add_argument("--particle-iterations", type=int, default=150_000_000)
    parser.add_argument("--aggregate-iterations", type=int, default=100_000_000)
    parser.add_argument("--simd-scale", type=float, default=1.0, help="multiplies each SIMD kernel's rep count")
    parser.add_argument("--wait-idle", type=float, metavar="PCT",
                        help="before each sample round wait until no other build tool runs and busy CPU <= PCT %% "
                             "(scripts/benchmark_builds.py gate); the round's load lands in its trials")
    parser.add_argument("--max-wait", type=float, metavar="S",
                        help="with --wait-idle: wait at most S seconds per round, then run it flagged contended")
    parser.add_argument("--quiet-cpu", type=float, default=25.0, metavar="PCT",
                        help="CPU load above which a round counts as contended (default 25)")
    parser.add_argument("--callgrind", type=Path, metavar="VALGRIND",
                        help="struct_step: also run each binary once under this valgrind launcher (Linux) and "
                             "record exact step calls + retired instructions per iteration (slow: ~1 min per variant)")
    parser.add_argument("--crux-variant", action="append", default=[], metavar="NAME=ARG[,ARG..][,env:K=V]",
                        help="P2 a6: one more crux variant `crux_checked_NAME`, built with these extra cruxc "
                             "arguments, timed interleaved; a last `env:K=V` item (V may hold commas: LLVM "
                             "pipelines) sets K for that build only")
    args = parser.parse_args()
    crux_variants = []
    for text in args.crux_variant:
        variant_name, _, items = text.partition("=")
        if not re.fullmatch(r"[a-z0-9_]+", variant_name):
            parser.error("--crux-variant NAME: lowercase letters, digits, '_'")
        items, env_marker, env_item = items.partition("env:")
        extra = [item for item in items.split(",") if item]
        variant_env = dict([env_item.split("=", 1)]) if env_marker else {}
        crux_variants.append((variant_name, extra, variant_env))
    if not 3 <= args.samples <= 31 or not 0 <= args.warmup <= 5:
        parser.error("samples must be 3..31; warmup 0..5")
    if not all(1 <= count <= 1_000_000_000 for count in (args.hash_iterations, args.particle_iterations, args.aggregate_iterations)):
        parser.error("iteration counts must be 1..1000000000")
    compiler, work = args.compiler.resolve(), args.work.resolve()
    if os.name == "nt":
        kernel=ctypes.windll.kernel32
        kernel.GetCurrentProcess.restype=ctypes.c_void_p
        kernel.SetProcessAffinityMask.argtypes=[ctypes.c_void_p,ctypes.c_size_t]
        if args.cpu < 0 or not kernel.SetProcessAffinityMask(kernel.GetCurrentProcess(),1 << args.cpu):
            raise RuntimeError("requested benchmark CPU is unavailable")
    else:
        os.sched_setaffinity(0,{args.cpu})
    work.mkdir(parents=True, exist_ok=True)
    cache = cache_values(compiler.parent)
    env = dict(os.environ)
    if "CLYNX_STD_CACHE" not in env and "CRUX_STD_CACHE" not in env:
        env["CLYNX_STD_CACHE"] = "off"
    if "CLYNX_DAEMON" not in env and "CRUX_DAEMON" not in env:
        env["CLYNX_DAEMON"] = "off"
    for variable in ("INCLUDE", "LIB"):
        if cache.get("CRUX_HOST_" + variable):
            env[variable] = cache["CRUX_HOST_" + variable]
    clang = Path(cache["CRUX_CLANG"])
    cpp = clang.with_name("clang++.exe" if os.name == "nt" else "clang++-23")
    objdump = clang.with_name("llvm-objdump.exe" if os.name == "nt" else "llvm-objdump-23")
    rust = shutil.which("rustc")
    if not rust:
        candidate = Path.home() / ".cargo/bin" / ("rustc.exe" if os.name == "nt" else "rustc")
        rust = str(candidate) if candidate.is_file() else None
    capabilities = json.loads(execute([compiler, "capabilities", "--format", "json"], work, env))
    tools = {"clang": execute([clang, "--version"], work, env),
             "rust": execute([rust, "--version", "--verbose"], work, env) if rust else None}
    selected_lld=cache.get("CRUX_SELECTED_LLD")
    tools["linker"]=execute([selected_lld or clang.with_name("lld-link.exe"),"--version"],work,env) if selected_lld or os.name=="nt" else "system default"
    result = {"schema_version": "0.1", "compiler": capabilities,
              "started_utc": datetime.now(timezone.utc).isoformat(),
              "compiler_sha256": hashlib.sha256(compiler.read_bytes()).hexdigest(),
              "host": platform.platform(), "processor": platform.processor(), "logical_cpus": os.cpu_count(),
              "tools": tools, "cpu_isa": "generic x86-64/SSE2", "optimization": "O2; LTO off; no fast-math/FMA contraction",
              "toolchain_environment": {key:env.get(key) for key in ("INCLUDE","LIB")},
              "method": "fixed inputs, full output oracle, object disassembly must retain kernel backedge; process-inclusive wall time; randomized paired order",
              "memory_method": "5ms sampling of process peak working set (Windows) / VmHWM (Linux); sampled lower bound",
              "explicit_workload_allocations": 0, "allocator": "no explicit heap operations; compiler/CRT startup costs remain",
              "samples": args.samples, "warmup": args.warmup, "schedule_seed": 1729,
              "unavailable": [] if rust else ["Rust compiler"], "workloads": {}}
    result["harness_sha256"]=hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    result["toolchain_environment"]={name:cache.get("CRUX_HOST_"+name,"") for name in ("INCLUDE","LIB")}
    if os.name == "nt":
        import winreg
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as cpu:
            result["cpu_model"] = winreg.QueryValueEx(cpu, "ProcessorNameString")[0].strip()
    else:
        cpuinfo=Path("/proc/cpuinfo").read_text()
        result["cpu_model"]=re.search(r"(?m)^model name\s*:\s*(.+)",cpuinfo)[1]
        result["load_average_start"]=os.getloadavg()
    result["affinity"] = [args.cpu]
    rng = random.Random(1729)
    kinds = [("hash", args.hash_iterations), ("particle", args.particle_iterations)]
    kinds += [(kind, args.aggregate_iterations) for kind in AGGREGATE_KINDS]
    simd_reps = {"simd_dot": 800_000, "simd_saxpy": 1_600_000, "simd_utf8": 80_000, "simd_matmul": 80_000_000}
    kinds += [(kind, max(1, int(simd_reps[kind] * args.simd_scale))) for kind in SIMD_KINDS]
    for kind, count in kinds:
        group = "aggregates" if kind in AGGREGATE_KINDS else "simd" if kind in SIMD_KINDS else "all"
        if args.workload not in (group,kind):continue
        print(f"Preparing {kind} ({count} iterations)", flush=True)
        if kind in SIMD_KINDS:
            texts, expected = simd_sources(kind, count, clang, work, env)
        else:
            texts, expected = aggregate_sources(kind, count) if kind in AGGREGATE_KINDS else sources(kind, count)
        data = {"iterations": count, "expected": expected, "variants": {}}
        for language in ("crux", "c", "c_byptr", "c_x64", "cpp", "rust"):
            base = "c" if language.startswith("c_") else language
            if texts.get(language) is None or (language == "rust" and not rust):
                continue
            modes=[(True,False,None)] if language=="crux" else [(False,False,None),(True,False,None)]
            if language=="rust" and os.name=="nt":modes += [(False,True,None),(True,True,None)]
            if language=="crux":modes += [(True,False,variant) for variant in crux_variants]
            for checked,static_crt,variant in modes:
                name = language + ("_checked" if checked else "_ordinary") + ("_static_crt" if static_crt else "") + ("_" + variant[0] if variant else "")
                folder = work / kind / name
                folder.mkdir(parents=True, exist_ok=True)
                source = folder / ("main." + {"crux": "crn", "c": "c", "cpp": "cpp", "rust": "rs"}[base])
                source.write_text(texts[language], encoding="utf-8")
                binary = folder / ("program.exe" if os.name == "nt" else "program")
                obj = folder / "kernel.o"
                commands = []
                variant_env = dict(env, **variant[2]) if variant else env
                if language == "crux":
                    commands.append([compiler, "build", source, "-o", binary, "--release", "--format", "json", *(variant[1] if variant else [])])
                elif base in ("c", "cpp"):
                    driver = clang if base == "c" else cpp
                    commands += [[driver, "-O2", "-march=x86-64", "-ffp-contract=off", "-fno-lto", "-ffunction-sections", "-fdata-sections", *(["-DCHECKED"] if checked else []), "-c", source, "-o", obj],
                                 [driver, obj, "-o", binary, *(["-fuse-ld=lld","-Wl,/OPT:REF"] if os.name == "nt" else ["-Wl,--gc-sections",*(["--ld-path="+selected_lld] if selected_lld else [])])]]
                else:
                    commands.append([rust, source, "--crate-name", "runtime_bench", "--edition", "2024", "--emit", f"obj={obj},link={binary}",
                                     "-C", "opt-level=2", "-C", "target-cpu=x86-64", "-C", "codegen-units=1", "-C", "lto=off", "-C", "panic=abort",
                                     "-C", "overflow-checks=" + ("on" if checked else "off"), *(["--cfg", "checked"] if checked else []),
                                     *(["-C", "target-feature=+crt-static"] if static_crt else []),
                                     *(["-C", "linker=" + str(clang.with_name("lld-link.exe"))] if os.name == "nt" else (["-C","linker="+str(clang),"-C","link-arg=--ld-path="+selected_lld] if selected_lld else []))])
                logs = [execute(command, work, variant_env) for command in commands]
                if language == "crux":
                    metadata = next(path for path in (work / ".crux/compiler/cache").glob("*/metadata.json") if json.loads(path.read_text())["output"] == str(binary))
                    # --release: per-module CGUs (D-P2.30); unit order follows imports, so take the
                    # CGU object that defines the kernel (an importing kernel is not cgus[0]).
                    objects = metadata.parent.parent.parent / "objects"
                    for cgu in json.loads(metadata.read_text())["cgus"]:
                        shutil.copyfile(objects / (cgu["key"] + ".o"), obj)
                        if re.search(r"(?m)^\s*[0-9a-f]+ <[^>]*kernel", execute([objdump, "-d", obj], folder, env)):
                            break
                evidence = retained_kernel(objdump, obj, folder, env)
                if kind == "struct_step":
                    evidence["call_site"] = call_site_evidence((folder / "assembly.txt").read_text(encoding="utf-8"), count)
                execute([binary], work, env)
                if args.callgrind and kind == "struct_step":
                    evidence["callgrind"] = callgrind_counts(args.callgrind, binary, folder, env, count)
                data["variants"][name] = {"commands": [list(map(str, command)) for command in commands], "build_stdout": logs,
                    "safety_semantics":"checked arithmetic" if checked else "ordinary optimized baseline on valid inputs",
                    "crt":"static" if os.name=="nt" and (language!="rust" or static_crt) else "platform/compiler default",
                    "binary": str(binary), "binary_bytes": binary.stat().st_size, "object_bytes": obj.stat().st_size,
                    "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(), "source_sha256": hashlib.sha256(source.read_bytes()).hexdigest(),
                    "work_evidence": evidence, "correctness": "passed", "trials": []}
                reader=clang.with_name("llvm-readobj.exe" if os.name=="nt" else "llvm-readobj-23")
                if reader.is_file():
                    libraries=execute([reader,"--coff-imports" if os.name=="nt" else "--needed-libs",binary],folder,env)
                    data["variants"][name]["runtime_libraries"]=re.findall(r"(?mi)^\s*Name: (\S+\.dll)",libraries) if os.name=="nt" else libraries
        names = list(data["variants"])
        for round_index in range(args.warmup + args.samples):
            order = names[:]
            rng.shuffle(order)
            load = None
            if args.wait_idle is not None:
                import benchmark_builds
                load = benchmark_builds.gate(args)
            for name in order:
                measured = trial(Path(data["variants"][name]["binary"]), env)
                if load is not None:
                    measured["host_load"] = load
                if round_index >= args.warmup:
                    data["variants"][name]["trials"].append(measured)
        for variant in data["variants"].values():
            variant["summary"] = summarize(variant["trials"])
            variant["summary"]["iterations_per_second"]=count*1000/variant["summary"]["median_ms"]
            variant["summary"]["ns_per_iteration"]=variant["summary"]["median_ms"]*1e6/count
            if variant["summary"]["process_cycles_median"]:  # QueryProcessCycleTime ticks at the TSC rate, not core clock
                variant["summary"]["tsc_cycles_per_iteration"]=variant["summary"]["process_cycles_median"]/count
        crux = data["variants"]["crux_checked"]["summary"]["median_ms"]
        data["crux_over_baseline_median_ratios"] = {name: crux / variant["summary"]["median_ms"] for name, variant in data["variants"].items() if name != "crux_checked"}
        if args.baseline:
            baseline=json.loads(args.baseline.read_text())
            if any(baseline.get(key) != result.get(key) for key in ("cpu_model", "host", "cpu_isa", "affinity", "optimization")) or baseline["workloads"][kind]["iterations"] != count:
                raise RuntimeError("baseline hardware/settings/work count differ")
            data["baseline_review"]={}
            for name,variant in data["variants"].items():
                recorded=baseline["workloads"][kind]["variants"]
                # Baselines measured before the Crux rename name the checked variant coval_checked.  # rename-crux:keep
                historical=recorded.get(name) or recorded.get(name.replace("crux", "coval"))  # rename-crux:keep
                if historical:
                    limit=historical["summary"]["max_ms"]
                    data["baseline_review"][name]={"observed_limit_ms":limit,"status":"needs_repeat" if variant["summary"]["median_ms"]>limit else "within_observed_band"}
        result["workloads"][kind] = data
        result["updated_utc"]=datetime.now(timezone.utc).isoformat()
        (work / "results.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        print(kind, {name: round(variant["summary"]["median_ms"], 3) for name, variant in data["variants"].items()}, flush=True)
        print(kind, "crux / reference median ratios",
              {name: round(ratio, 3) for name, ratio in data["crux_over_baseline_median_ratios"].items()}, flush=True)


if __name__ == "__main__":
    main()
