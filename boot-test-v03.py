#!/usr/bin/env python3
"""Boot DoloOS v0.3 in QEMU and drive the shell with real keystrokes.

Same shape as boot-test-v02.py, plus v0.3 checks: the 16 MB map
(page count >= 3000, high-page write/read), the heap self-test,
echo, uptime (twice, ticks must increase), heaptest (exhaustion
+ leak check), and heap lines in `mem`.

The 13 v0.2 checks are all still here (ported to v0.3 strings),
so a passing run proves nothing regressed.
"""
import os
import re
import socket
import subprocess
import sys
import time

D = "/home/hatch/workspace/dolo-os"
MON = "/tmp/doloos-mon.sock"
LOG = f"{D}/boot.log"

for p in (MON, LOG, f"{D}/screen.ppm", f"{D}/screen.png"):
    try:
        os.unlink(p)
    except FileNotFoundError:
        pass

qemu = subprocess.Popen([
    "qemu-system-x86_64",
    "-cdrom", f"{D}/doloos.iso",
    "-serial", f"file:{LOG}",
    "-display", "none",
    "-monitor", f"unix:{MON},server,nowait",
    "-m", "128",
], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

# Wait for the kernel to boot (TCG is slow; the kernel itself is instant).
time.sleep(8)


def mon_connect():
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5)
    s.connect(MON)
    try:
        s.recv(4096)  # greeting banner, ignore
    except socket.timeout:
        pass
    return s


def mon_send(s, cmd):
    s.sendall(cmd.encode() + b"\n")
    time.sleep(0.4)
    try:
        while True:
            chunk = s.recv(4096)
            if not chunk:
                break
    except socket.timeout:
        pass


def sendkey(s, keys, pause=1.5):
    print(f"  sendkey {keys}")
    mon_send(s, f"sendkey {keys}")
    time.sleep(pause)


s = mon_connect()

# 1. help
sendkey(s, "h-e-l-p-ret", 2)
# 2. about
sendkey(s, "a-b-o-u-t-ret", 2)
# 3. ver
sendkey(s, "v-e-r-ret", 1)
# 4. mem (pages + heap lines)
sendkey(s, "m-e-m-ret", 1)
# 5. echo — output must appear on its own line, not just the typed text.
# NOTE: QEMU's sendkey calls the spacebar "spc", not "space" —
# "space" is rejected and the whole sendkey is dropped silently.
sendkey(s, "e-c-h-o-spc-h-e-l-l-o-spc-d-o-l-o-ret", 1)
# 6. uptime, twice, with a gap so the tick count must increase
sendkey(s, "u-p-t-i-m-e-ret", 3)
sendkey(s, "u-p-t-i-m-e-ret", 1)
# 7. heaptest — exhaustion takes a few seconds in QEMU
sendkey(s, "h-e-a-p-t-e-s-t-ret", 12)
# 8. clear
sendkey(s, "c-l-e-a-r-ret", 1)
# 9. backspace test: type "helx", erase the x, type "p" -> runs "help"
sendkey(s, "h-e-l-x-backspace-p-ret", 2)
# 10. unknown command
sendkey(s, "x-y-z-z-y-ret", 1)

# Screendump, then quit.
screendump_ok = False
try:
    mon_send(s, f"screendump {D}/screen.ppm")
    screendump_ok = os.path.exists(f"{D}/screen.ppm")
    mon_send(s, "quit")
except Exception as e:
    print("monitor error:", e)
s.close()

try:
    qemu.wait(timeout=10)
except subprocess.TimeoutExpired:
    qemu.kill()
    qemu.wait()

# Convert the screendump to PNG for easy viewing.
png_ok = False
if screendump_ok:
    try:
        from PIL import Image
        Image.open(f"{D}/screen.ppm").save(f"{D}/screen.png")
        png_ok = os.path.exists(f"{D}/screen.png")
    except Exception as e:
        print("png convert error:", e)

log = ""
try:
    log = open(LOG).read()
except FileNotFoundError:
    pass

print("qemu exit:", qemu.returncode)
print("screendump:", "OK" if screendump_ok else "FAILED",
      "| png:", "OK" if png_ok else "FAILED")

# The 16 MB map shows up as a page count in the thousands
# (v0.2 had 245). Parse it out of "memory: N pages".
page_count = 0
m = re.search(r"memory: (\d+) pages", log)
if m:
    page_count = int(m.group(1))

# uptime must have run twice and the tick count must have grown
# (proves the PIT is really ticking, not a frozen counter).
uptimes = re.findall(r"uptime: (\d+) seconds \((\d+) ticks\)", log)
ticks_grew = (len(uptimes) >= 2
              and int(uptimes[1][1]) > int(uptimes[0][1]))

checks = [
    # --- the 13 v0.2 checks, ported to v0.3 strings ---
    ("banner version", "DoloOS v0.3" in log),
    ("banner tagline",
     "Kernel up. v0.3 - it boots, types, and remembers." in log),
    ("memory self-test", "self-test OK" in log and "memory: " in log
     and " pages, self-test OK" in log),
    ("help hint", "Type 'help' and press Enter." in log),
    ("shell prompt", "dolo> " in log),
    ("help output", "Commands:" in log),
    ("help lists new commands",
     "heaptest - exercise the heap allocator" in log),
    ("about output", "Wesley Robinson (Dolo45)" in log),
    ("ver output", "DoloOS v0.3 - kernel 0.3, shell 2.0" in log),
    ("mem output", "pages free (4 KB each)" in log
     and "Memory: " in log and " of " in log),
    ("clear ran", "[screen cleared]" in log),
    ("unknown command", "unknown command: xyzzy" in log),
    ("help ran twice (backspace test)", log.count("Commands:") >= 2),
    # --- v0.3 checks ---
    ("map 16 MB (page count >= 3000)", page_count >= 3000),
    ("map high page OK", "map: 16 MB, high page OK" in log),
    ("heap self-test OK", "heap: self-test OK" in log),
    ("mem shows heap", "Heap:" in log and "KB total" in log),
    ("echo output", "\nhello dolo\n" in log),
    ("uptime output", "uptime:" in log and "seconds" in log),
    ("uptime ticks increase", ticks_grew),
    ("heaptest OK", "heap test OK" in log),
]
failed = 0
for name, ok in checks:
    print(("PASS" if ok else "FAIL"), "-", name)
    if not ok:
        failed += 1

print(f"page count: {page_count} | uptime samples: {uptimes}")
print("--- boot.log ---")
print(log, end="")
sys.exit(1 if failed else 0)
