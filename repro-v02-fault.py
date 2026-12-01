#!/usr/bin/env python3
"""Reproduce the v0.2 triple fault, to prove v0.3's root cause.

Takes the current (fixed) v0.3 source, rebuilds it in a temp dir
with the v0.2 experiment's buggy P2 fill — 32-bit stores stepping
4 bytes per entry instead of 8, no high-dword write — boots it in
QEMU with `-d int`, and checks the fault signature matches v0.2's
exactly:

    #PF (v=0e), error 0, CR2 = 0x80000011, EAX = 0x80000011,
    at the lgdt (EIP 0x100096), followed by CPU resets
    (the triple-fault loop).

PASS means the bug reproduces: the 4-byte stride really was the
cause, and the 8-byte stride in boot.S is really the fix. FAIL
means the signature did not reproduce and the root cause needs
another look. This script never touches the repo's own build —
everything happens in a temp dir that is deleted afterwards.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

D = "/home/hatch/workspace/dolo-os"
BUGGY_OLD = """    movl %eax, (%edi)             /* low dword */
    movl $0, 4(%edi)              /* high dword = 0 */
    addl $0x200000, %eax          /* next 2 MB */
    addl $8, %edi                 /* next 8-byte entry */"""
BUGGY_NEW = """    movl %eax, (%edi)             /* BUG (v0.2 experiment): 32-bit store */
    addl $0x200000, %eax          /* next 2 MB */
    addl $4, %edi                 /* BUG: 4-byte stride, not 8 */"""

tmp = tempfile.mkdtemp(prefix="doloos-repro-")
log = os.path.join(tmp, "qemu.log")
try:
    for f in ("boot.S", "kernel.c", "linker.ld", "Makefile", "grub.cfg"):
        shutil.copy(os.path.join(D, f), os.path.join(tmp, f))
    src = open(os.path.join(tmp, "boot.S")).read()
    assert BUGGY_OLD in src, "fill loop not found in boot.S"
    open(os.path.join(tmp, "boot.S"), "w").write(
        src.replace(BUGGY_OLD, BUGGY_NEW))
    print("buggy fill installed in", tmp)

    r = subprocess.run(["make", "iso"], cwd=tmp,
                       capture_output=True, text=True, timeout=120)
    assert r.returncode == 0, "make iso failed:\n" + r.stdout + r.stderr
    print("buggy ISO built")

    subprocess.run([
        "timeout", "6", "qemu-system-x86_64",
        "-cdrom", os.path.join(tmp, "doloos.iso"),
        "-serial", "stdio", "-display", "none",
        "-d", "int,cpu_reset", "-D", log, "-m", "128",
    ], capture_output=True, text=True, timeout=30)
    text = open(log).read()

    # The v0.2 signature, exactly.
    pf = re.search(r"v=0e e=0000 .*?CR2=0000000080000011", text)
    eax = "EAX=80000011" in text
    lgdt = "IP=0010:0000000000100096" in text
    resets = len(re.findall(r"CPU Reset \(CPU 0\)", text))
    # Two resets are the normal boot; more means the fault loop.
    loop = resets > 2

    checks = [
        ("#PF with CR2=0x80000011", bool(pf)),
        ("EAX holds the CR0 value (0x80000011)", eax),
        ("fault at the lgdt (EIP 0x100096)", lgdt),
        ("triple-fault reset loop", loop),
    ]
    failed = 0
    for name, ok in checks:
        print(("PASS" if ok else "FAIL"), "-", name)
        if not ok:
            failed += 1
    print(f"CPU resets seen: {resets}")
    if failed == 0:
        print("REPRODUCED: the v0.2 fault signature matches exactly —")
        print("the 4-byte P2 stride was the cause; the 8-byte stride")
        print("in boot.S is the fix.")
    sys.exit(1 if failed else 0)
finally:
    shutil.rmtree(tmp, ignore_errors=True)
