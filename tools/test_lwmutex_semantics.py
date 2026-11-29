#!/usr/bin/env python3
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def lwmutex_block(src):
    start = src.index('#define LWM_OWNER')
    m = re.search(r'static void sys_lwcond_wait\(ppu_context\* ctx\)\s*\{', src)
    assert m, 'sys_lwcond_wait not found'
    i, depth = m.end(), 1
    while depth:
        depth += {'{': 1, '}': -1}.get(src[i], 0)
        i += 1
    return src[start:i]


HARNESS = r'''
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "ps3_sync.h"
alignas(64) static uint8_t mem[0x10000];
extern "C" uint8_t* vm_base = mem;
extern "C" void vm_write32(uint64_t a, uint32_t v) { for (int i = 0; i < 4; i++) mem[a + i] = (uint8_t)(v >> (24 - 8 * i)); }
extern "C" uint32_t vm_read32(uint64_t a) { return (uint32_t)mem[a] << 24 | mem[a + 1] << 16 | mem[a + 2] << 8 | mem[a + 3]; }
extern "C" int32_t ppu_thread_priority(uint64_t) { return 1000; }
struct ppu_context { uint64_t gpr[32]; uint64_t thread_id; };
%s
extern "C" void ppu_thread_note_block(uint64_t) {}
static int fails = 0;
static void check(bool ok, const char* what, unsigned long long got)
{
    printf("[%%s] %%s (0x%%llX)\n", ok ? "PASS" : "FAIL", what, got);
    fails += !ok;
}
static void lwmutex_semantics() {
    const uint32_t LWM = 0x1000, ATTR = 0x2000;
    memset(mem, 0, sizeof mem);
    vm_write32(ATTR + 0, 0x2);
    vm_write32(ATTR + 4, 0x10);
    ppu_context c = {};
    c.gpr[3] = LWM; c.gpr[4] = ATTR; c.thread_id = 1;
    sys_lwmutex_create(&c);
    check(c.gpr[3] == 0, "create returns CELL_OK", c.gpr[3]);
    check(vm_read32(LWM + LWM_ATTR) == 0x12, "attribute is protocol | recursive", vm_read32(LWM + LWM_ATTR));

    c = {}; c.gpr[3] = LWM; c.thread_id = 1;
    sys_lwmutex_trylock(&c);
    check(c.gpr[3] == 0 && vm_read32(LWM + LWM_OWNER) == 1 && vm_read32(LWM + LWM_RECUR) == 0,
          "trylock on a free lwmutex takes it", c.gpr[3]);
    c = {}; c.gpr[3] = LWM; c.thread_id = 1;
    sys_lwmutex_trylock(&c);
    check(c.gpr[3] == 0 && vm_read32(LWM + LWM_RECUR) == 1, "the owner's trylock nests", c.gpr[3]);
    c = {}; c.gpr[3] = LWM; c.thread_id = 2;
    sys_lwmutex_trylock(&c);
    check((uint32_t)c.gpr[3] == 0x8001000Au, "trylock while another thread holds it is CELL_EBUSY", c.gpr[3]);
}
static void trylock_busy() {
    const uint32_t LWM = 0x1000, A = 0x101, B = 0x102;
    memset(mem, 0, sizeof mem);
    ppu_context c = {};
    c.gpr[3] = LWM; c.thread_id = A;
    sys_lwmutex_trylock(&c);
    check(c.gpr[3] == 0 && vm_read32(LWM + LWM_OWNER) == A && vm_read32(LWM + LWM_RECUR) == 0,
          "free mutex: thread A acquires", c.gpr[3]);
    c = ppu_context{};
    c.gpr[3] = LWM; c.thread_id = B;
    sys_lwmutex_trylock(&c);
    check(c.gpr[3] == 0xFFFFFFFF8001000Aull, "held by A: thread B gets sign-extended CELL_EBUSY", c.gpr[3]);
    check(vm_read32(LWM + LWM_OWNER) == A && vm_read32(LWM + LWM_RECUR) == 0,
          "held by A: owner and recursion unchanged", vm_read32(LWM + LWM_OWNER));
}
static void lwcond_layout() {
    const uint32_t LWC = 0x1000, MTX = 0x2468, ATTR = 0x3000;
    memset(mem, 0xAA, sizeof mem);
    vm_write32(ATTR + 0, 0x2);
    vm_write32(ATTR + 4, 0x10);
    ppu_context c = {};
    c.gpr[3] = MTX; c.gpr[4] = ATTR; c.thread_id = 1;
    sys_lwmutex_create(&c);
    c = ppu_context{}; c.gpr[3] = LWC; c.gpr[4] = MTX; c.gpr[5] = 0x3000;
    sys_lwcond_create(&c);
    uint32_t w0 = vm_read32(LWC), w4 = vm_read32(LWC + 4);
    check(w0 == MTX && c.gpr[3] == 0, "lwcond create: +0x00 is the lwmutex EA", w0);
    check(w4 != 0 && w4 != 0xAAAAAAAAu, "lwcond create: +0x04 is the queue id", w4);
    int guard = 1;
    for (int i = 8; i < 16; i++) guard &= mem[LWC + i] == 0xAA;
    check(guard, "lwcond create: nothing written past the 8-byte sys_lwcond_t", mem[LWC + 8]);

    c = ppu_context{}; c.gpr[3] = MTX; c.thread_id = 7;
    sys_lwmutex_trylock(&c);
    c = ppu_context{}; c.gpr[3] = MTX; c.thread_id = 7;
    sys_lwmutex_trylock(&c);
    c = ppu_context{}; c.gpr[3] = LWC; c.gpr[4] = 1000; c.thread_id = 7;
    sys_lwcond_wait(&c);
    check((uint32_t)c.gpr[3] == 0x8001000Bu && vm_read32(MTX + LWM_OWNER) == 7 && vm_read32(MTX + LWM_RECUR) == 1,
          "lwcond wait: times out and retakes the lwmutex", c.gpr[3]);
}
int main() {
    lwmutex_semantics();
    trylock_busy();
    lwcond_layout();
    return fails ? 1 : 0;
}
'''


def build(tmp, code):
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    cxx = os.environ.get('CXX') or shutil.which('c++') or shutil.which('g++') or shutil.which('clang++')
    if not cc or not cxx:
        return None
    c = Path(tmp) / 't.cpp'
    obj = Path(tmp) / 'ps3_sync.o'
    exe = Path(tmp) / 't'
    c.write_text(code)
    platform = ROOT / 'runtime/platform'
    libs = ['-lsynchronization'] if os.name == 'nt' else ['-lpthread']
    for cmd in ([cc, '-std=gnu17', '-O1', '-w', '-c', str(platform / 'ps3_sync.c'), '-o', str(obj)],
                [cxx, '-std=c++17', '-O1', '-w', '-I' + str(platform), str(c), str(obj), '-o', str(exe), *libs]):
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            print(r.stderr[-2000:])
            raise SystemExit('FAIL: harness did not compile')
    return exe


def main():
    src = (ROOT / 'runtime/ppu/ppu_sysprx.cpp').read_text()
    with tempfile.TemporaryDirectory() as tmp:
        exe = build(tmp, HARNESS % lwmutex_block(src))
        if not exe:
            print('SKIP: no C/C++ compiler')
            return
        r = subprocess.run([str(exe)], capture_output=True, text=True)
        print(r.stdout, end='')
        if r.returncode:
            raise SystemExit('FAIL: lwmutex/lwcond semantics')
    print('PASS: lwmutex attribute word, trylock results and sys_lwcond_t layout')


if __name__ == '__main__':
    main()
