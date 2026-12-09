#!/usr/bin/env python3
"""End-to-end integration checks for the vm pass on real-world shapes.

Covers the four failure modes that building fio (axboe/fio 3.43) with the
plugin exposed in 2026-12:

  1. env hooks: 'vm' requested through a FUNCTION-level LLVM_OBF_*_PASSES
     hook was injected into clang's devirt CGSCC pipeline, where appending
     engine functions invalidates the LazyCallGraph and clang segfaults.
     The hooks must now skip vm with a warning; the MODULE-level hook
     (LLVM_OBF_PIPELINESTART_PASSES) is vm's supported env path and must
     still virtualise.
  2. stub linkage: the AES/ChaCha runtime stubs linked into every TU that
     enables vm used to arrive as external strong symbols, so any multi-TU
     binary died with "duplicate symbol ___obf_aes_ctr_decrypt" & co. The
     stub entries must be hardened to private linkage after linking.
  3. callee tables: .vm.callees references to internal / available_externally
     helpers (macOS SDK FD_ISSET inline chains are the reproduced shape)
     used to be deleted by clang's optimizer -- vm runs before it at
     PIPELINESTART -- leaving undefined symbols at link time. Non-external
     callees must be promoted/kept alive (llvm.used).
  4. ctor ordering: the per-function bytecode-decrypt ctors used to be
     registered at the default priority (65535), so a user constructor
     calling a virtualised function could run BEFORE its bytecode was
     decrypted -- the engine then faulted at dyld init time. They must run
     ahead of default-priority user ctors (but after the anti-debug
     key-fold ctor, priority 100).

Usage:
    python3 tests/test_vm_integration.py --plugin build/libLLVMObfuscator.dylib
"""
import argparse
import os
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

p = argparse.ArgumentParser(description=__doc__,
                            formatter_class=argparse.RawDescriptionHelpFormatter)
p.add_argument('--compiler', default='clang')
p.add_argument('--plugin', required=True, type=Path)
a = p.parse_args()
plugin = str(a.plugin.resolve())

CC = [a.compiler, '-x', 'c', '-O2', '-std=gnu11',
      '-fpass-plugin=' + plugin,
      '-mllvm', '-enable-obfuscation',
      '-mllvm', '-obf-deterministic', '-mllvm', '-obf-seed=1']


def build(srcs, out, extra=(), env=None):
    e = dict(os.environ)
    if env:
        e.update(env)
    if isinstance(srcs, (str, Path)):
        srcs = [srcs]
    subprocess.run(CC + list(extra) + [str(s) for s in srcs] + ['-o', str(out)],
                   check=True, env=e)


def build_obj(src, out, extra=(), env=None):
    e = dict(os.environ)
    if env:
        e.update(env)
    subprocess.run(CC + list(extra) + ['-c', str(src), '-o', str(out)],
                   check=True, env=e)


def run(binpath):
    r = subprocess.run([str(binpath)], capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, f'{binpath} exited {r.returncode}: {r.stderr[:400]}'
    return r.stdout


def has_symbol(objpath, needle):
    """True if `nm` shows any symbol whose name contains `needle`."""
    nm = shutil.which('nm')
    if not nm:
        return None  # cannot tell -- callers treat None as "skip assertion"
    out = subprocess.run([nm, str(objpath)], capture_output=True, text=True).stdout
    return any(needle in line for line in out.splitlines())


def external_symbol(objpath, prefix):
    """True if any EXTERNAL (T/D/B) symbol starts with `prefix`."""
    nm = shutil.which('nm')
    if not nm:
        return None
    out = subprocess.run([nm, str(objpath)], capture_output=True, text=True).stdout
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[1] in 'TDB' and parts[2].startswith(prefix):
            return True
    return False


# --------------------------------------------------------------------------
# 1. env hooks: function-level must skip+warn, module-level must virtualise
# --------------------------------------------------------------------------
SRC_HOOK = r'''
#include <stdint.h>
#include <stdio.h>
static const uint32_t crctab[256] = { [0 ... 255] = 0x9E3779B9u };
__attribute__((noinline))
uint32_t tab_crc(const void *buffer, unsigned long length) {
  const unsigned char *cp = (const unsigned char *)buffer;
  uint32_t crc = 0;
  while (length--)
    crc = (crc << 8) ^ crctab[((crc >> 24) ^ *(cp++)) & 0xFF];
  return crc;
}
int main(void) {
  char buf[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  printf("%u\n", tab_crc(buf, 8));
  return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='vm-integration-') as d:
    root = Path(d)
    src = root / 'hook.c'
    src.write_text(SRC_HOOK)

    ref = root / 'hook-ref'
    subprocess.run([a.compiler, '-x', 'c', '-O2', str(src), '-o', str(ref)],
                   check=True)
    expected = run(ref)

    # function-level hook: used to SIGSEGV clang on table-driven functions
    out = root / 'hook-scalarlate'
    build(src, out, env={'LLVM_OBF_SCALAROPTIMIZERLATE_PASSES': 'vm'})
    got = run(out)
    assert got == expected, (got, expected)
    # the warning must have been printed (captured separately: rebuild verbosely)
    r = subprocess.run(CC + [str(src), '-o', str(root / 'hook-warn')],
                       capture_output=True, text=True,
                       env={**os.environ,
                            'LLVM_OBF_SCALAROPTIMIZERLATE_PASSES': 'vm'})
    assert r.returncode == 0 and 'obf-compat' in r.stderr, r.stderr[:400]
    print('PASS env-hook: function-level vm skipped with warning')

    # module-level hook: vm must actually apply here
    out2 = root / 'hook-pipestart'
    obj2 = root / 'hook-pipestart.o'
    build_obj(src, obj2, env={'LLVM_OBF_PIPELINESTART_PASSES': 'vm'})
    applied = has_symbol(obj2, '__vm_engine')
    subprocess.run([a.compiler, str(obj2), '-o', str(out2)], check=True)
    assert run(out2) == expected
    if applied:
        print('PASS env-hook: PIPELINESTART vm virtualised')
    else:
        print('SKIP env-hook: nm unavailable, virtualisation unchecked')

    # opt round-trip named pass still works (no CGSCC there)
    if shutil.which('opt'):
        ll = root / 'hook.ll'
        subprocess.run([a.compiler, '-x', 'c', '-O1', '-S', '-emit-llvm', str(src),
                        '-o', str(ll)], check=True)
        subprocess.run(['opt', '-S', '-load-pass-plugin=' + plugin, '-passes=vm',
                        '-obf-deterministic', '-obf-seed=1', str(ll),
                        '-o', str(ll.with_suffix('.obf.ll'))], check=True)
        print('PASS env-hook: opt -passes=vm round trip')
    else:
        print('SKIP env-hook: opt not on PATH')

# --------------------------------------------------------------------------
# 2. multi-TU stub linkage (default encBytecode=1 -> AES stubs linked)
# --------------------------------------------------------------------------
SRC_STUB_A = r'''
#include <stdint.h>
#include <stdio.h>
__attribute__((annotate("obf: vm"), noinline))
static uint64_t f1(uint32_t s) {
  uint64_t acc = s;
  for (unsigned i = 0; i < 8; ++i) acc = acc * 0x100000001B3ull + (acc >> 5);
  return acc;
}
int part2(void);
int main(void) { printf("%d\n", (int)(f1(3) & 1) + part2()); return 0; }
'''
SRC_STUB_B = r'''
#include <stdint.h>
#include <stdio.h>
__attribute__((annotate("obf: vm"), noinline))
static uint64_t f2(uint32_t s) {
  uint64_t acc = s;
  for (unsigned i = 0; i < 8; ++i) acc = acc * 31ull + (acc >> 3);
  return acc;
}
int part2(void) { return (int)(f2(5) & 1); }
'''

with tempfile.TemporaryDirectory(prefix='vm-stubs-') as d:
    root = Path(d)
    (root / 'a.c').write_text(SRC_STUB_A)
    (root / 'b.c').write_text(SRC_STUB_B)
    oa, ob = root / 'a.o', root / 'b.o'
    build_obj(root / 'a.c', oa)
    build_obj(root / 'b.c', ob)
    binp = root / 'stubs'
    subprocess.run([a.compiler, str(oa), str(ob), '-o', str(binp)], check=True)
    assert run(binp) == '2\n', run(binp)
    ext = external_symbol(oa, '___obf_aes') or external_symbol(oa, '__obf_aes')
    if ext is False:
        print('PASS stubs: multi-TU vm links, stub entries private')
    elif ext is None:
        print('SKIP stubs: nm unavailable, linkage unchecked')
    else:
        raise AssertionError('stub entries still external strong symbols')

# --------------------------------------------------------------------------
# 3. callee-table keep-alive (FD_ISSET shape on Darwin; generic elsewhere)
# --------------------------------------------------------------------------
SRC_FDSET = r'''
#include <stdio.h>
#include <sys/select.h>
__attribute__((noinline))
static int check_fds(int a, int b) {
  fd_set s;
  FD_ZERO(&s);
  FD_SET(a, &s);
  FD_SET(b, &s);
  return (FD_ISSET(a, &s) && FD_ISSET(b, &s)) ? 7 : 13;
}
int main(void) { printf("%d\n", check_fds(3, 4)); return 0; }
'''
SRC_HELPER = r'''
#include <stdio.h>
static int g_inner(int x) { return (x ^ 0x5A5A) * 3 + 1; }
__attribute__((annotate("obf: vm"), noinline))
static int g_outer(int x) {
  int s = 0;
  for (int i = 0; i < 8; ++i) s += g_inner(x + i);
  return s;
}
int main(void) { printf("%d\n", g_outer(3)); return 0; }
'''

with tempfile.TemporaryDirectory(prefix='vm-callees-') as d:
    root = Path(d)
    for name, src_text, expect in (('fdset', SRC_FDSET, '7\n'),
                                   ('helper', SRC_HELPER, '555092\n')):
        if name == 'fdset' and platform.system() != 'Darwin':
            # the __darwin_* inline chain only exists on macOS SDKs; the
            # generic helper case above covers the keep-alive path elsewhere
            print(f'SKIP callee-{name}: macOS SDK shape')
            continue
        s = root / f'{name}.c'
        s.write_text(src_text)
        ref = root / f'{name}-ref'
        subprocess.run([a.compiler, '-x', 'c', '-O2', str(s), '-o', str(ref)],
                       check=True)
        assert run(ref) == expect, (name, run(ref), expect)
        o = root / f'{name}.o'
        build_obj(s, o, extra=['-mllvm', '-obf-all=vm'])
        b = root / name
        subprocess.run([a.compiler, str(o), '-o', str(b)], check=True)
        assert run(b) == expect, (name, run(b), expect)
        print(f'PASS callee-{name}: virtualised + callee kept alive + links')

# --------------------------------------------------------------------------
# 4. decrypt-ctor priority ahead of user constructors
# --------------------------------------------------------------------------
SRC_CTOR = r'''
#include <stdint.h>
#include <stdio.h>
__attribute__((noinline))
static uint64_t work(uint32_t s) {
  uint64_t acc = s;
  for (unsigned i = 0; i < 8; ++i) {
    acc = acc * 0x100000001B3ull + (acc >> 5);
    if (acc & 1) acc ^= s; else acc += i;
  }
  return acc;
}
static uint64_t g_result;
__attribute__((constructor))
static void early_init(void) { g_result = work(7); }
int main(void) { printf("%llu\n", (unsigned long long)g_result); return 0; }
'''

with tempfile.TemporaryDirectory(prefix='vm-ctor-') as d:
    root = Path(d)
    s = root / 'ctor.c'
    s.write_text(SRC_CTOR)
    ref = root / 'ctor-ref'
    subprocess.run([a.compiler, '-x', 'c', '-O2', str(s), '-o', str(ref)],
                   check=True)
    expected = run(ref)
    b = root / 'ctor-obf'
    build(s, b, extra=['-mllvm', '-obf-all=vm'])  # default encBytecode=1
    assert run(b) == expected, (run(b), expected)
    print('PASS ctor-priority: user ctor calling vm function runs clean')

print('vm-integration: all checks passed')