# DoloOS v0.3

A real operating system kernel — small, but real. It boots on a virtual
computer (QEMU), prints to the screen, talks back through a shell,
**and now it remembers**: a heap (`malloc`/`free`) and a clock that
ticks 100 times a second. No Linux underneath it, no Windows, nothing.
This code *is* the operating system.

> **DoloOS v0.3**
> **Create Nothing But Bangas**

---

## Wait — what even is a kernel?

Your computer is hardware: a CPU, memory, a screen, a keyboard. On its
own the hardware does nothing useful. A **kernel** is the first program
that runs when a computer turns on. Its job is to:

1. Take control of the hardware,
2. Set up the rules (memory, CPU modes, devices),
3. Run the programs you actually want (apps, games, a shell).

Everything else — your desktop, your apps, your music — sits on top of
the kernel. Windows, Linux, macOS and Android are all kernels plus a
huge pile of programs built on top of them. DoloOS v0.3 is the third
step: a kernel that boots, prints, listens to the keyboard, **remembers
things in a heap, and knows time is passing**. That's how every OS
starts.

---

## How does a computer boot into DoloOS?

Turning on a computer is a relay race. Each runner hands off to the next:

```
Power on
  → BIOS / UEFI  (firmware built into the motherboard)
  → GRUB         (the bootloader, lives on the disk)
  → DoloOS kernel (this code!)
```

1. **BIOS/UEFI** wakes up the hardware and looks for something to boot
   from — in our case, the ISO file.
2. **GRUB** (the bootloader) reads the ISO, finds our kernel, and checks
   for a special number at the top of the kernel file called the
   **multiboot2 header**. That header is a promise: "I am a kernel, load
   me at this address, start me here." GRUB loads the kernel into memory
   at address 1 MB and jumps to it.
3. **boot.S** (assembly) takes over. The CPU is still in 32-bit mode,
   so this file switches it into 64-bit "long mode": it builds page
   tables (the CPU's map of memory — the first 16 MB, eight 2 MB
   huge pages), turns on paging, loads a 64-bit segment table (GDT),
   and jumps to `kernel_main()`. It also carries the interrupt stubs
   the timer and keyboard handlers need.
4. **kernel.c** (C) runs. It sets up the interrupt table (IDT) and
   remaps the interrupt controller (PIC) so the timer (IRQ0) and the
   keyboard (IRQ1) reach the kernel, starts a page-frame allocator
   and a heap on top of it, starts the timer, prints the banner,
   and then becomes the shell: a `dolo> ` prompt that reads what
   you type and runs commands.

---

## Using the shell

Boot it and you'll see:

```
DoloOS v0.3
Create Nothing But Bangas
Kernel up. v0.3 - it boots, types, and remembers.
memory: 3809 pages, self-test OK
map: 16 MB, high page OK
heap: self-test OK
Type 'help' and press Enter.
dolo>
```

Type a command and press Enter. The shell echoes what you type as
you type it. Commands take arguments now — `echo` prints whatever
you type after it.

| Command | What it does |
|---|---|
| `help` | Lists all the commands. |
| `about` | What DoloOS is and who built it. |
| `ver` | Prints the version (`DoloOS v0.3 - kernel 0.3, shell 2.0`). |
| `mem` | Shows memory: how many 4 KB pages the page-frame allocator has free, out of how many it owns — plus heap usage (KB used / KB total, block count). |
| `echo ...` | Prints the words after `echo` back at you. |
| `uptime` | Seconds since boot, and the raw timer tick count (`uptime: 12 seconds (1234 ticks)`). |
| `heaptest` | Exercises the heap: allocates a spread of sizes, checks the data, allocates 2 KB blocks until the heap is full, checks them all, frees everything, and verifies nothing leaked. Prints `heap test OK` or `heap test FAILED: <reason>`. |
| `clear` | Clears the screen (and notes it in the serial log). |

Anything else gets `unknown command: <what you typed>` and a hint to
try `help`. Backspace deletes the last character you typed.

---

## How the keyboard works

A keyboard doesn't hand the CPU letters — it sends **scancodes**,
one number per key press, over the old PS/2 port. The kernel has to
turn those numbers into letters itself. The chain in v0.2:

1. You press a key. The keyboard sends a scancode to port `0x60`
   and raises **IRQ1** (interrupt request 1).
2. The **PIC** (the chip that manages interrupts) was remapped by the
   kernel so IRQ1 lands on interrupt vector 33 instead of colliding
   with the CPU's own error vectors.
3. The CPU looks up vector 33 in the **IDT** (interrupt descriptor
   table) and jumps to `irq1_stub` in `boot.S`, which saves the
   registers, calls the C handler, tells the PIC "handled" (EOI),
   restores the registers, and returns with `iretq`.
4. The C handler `keyboard_irq_handler()` reads the scancode from
   port `0x60`, looks it up in a US-layout table (Shift and Caps
   Lock change which letter you get; Backspace becomes `\b`, Enter
   becomes `\n`), and drops the character into a 256-byte ring
   buffer. That's all it does — the real work happens in the shell
   loop, so an interrupt can never catch the kernel halfway through
   printing.
5. The shell reads characters out of the ring buffer, echoes them,
   and runs the command when it sees Enter.

The keyboard only works when interrupts are on (`sti` in
`kernel_main`, after the IDT and PIC are set up). Before that point
the kernel is deaf — which is fine, because nothing is asking for
input yet.

---

## Memory management

v0.3 grows memory management a lot. The **page-frame allocator**
hands out memory in 4 KB pages. It owns the free memory from the
end of the kernel image to the top of the 16 MB identity map —
about 15 MB, roughly 3,809 pages on this build (v0.2 owned 245) —
and tracks each page with one bit in a bitmap (0 = free, 1 = used).
At boot it runs a self-test: grab a page, write both ends of it,
read them back, give it back. `mem` shows how many pages are free.

The map itself is the fix v0.3 was built around: the kernel now
identity-maps the first 16 MB with eight 2 MB huge pages, and at
boot it proves it by writing to the very top page (15 MB in) and
reading it back — `map: 16 MB, high page OK`. See "Known issue"
below for what was wrong and how it was found.

### The heap — `kmalloc` / `kfree`

On top of the allocator sits a **heap**: the kernel's `malloc`.
`kmalloc(size)` finds a free block big enough (first-fit), splits
it if there's room left over, and grows the heap by a whole page
when nothing fits. `kfree(ptr)` gives a block back and merges it
with any free neighbors, so the heap doesn't fragment itself to
death. A bad pointer (wrong magic, or already freed) is ignored
instead of corrupting the heap.

Limits, stated plainly: one call can ask for at most 4,064 bytes —
a bigger ask returns NULL, because a block never spans two pages.
Pages the heap takes are never given back to the page allocator;
they stay owned by the heap. `mem` shows heap usage
(`Heap: 0 KB used / 8 KB total (1 blocks)` right after boot),
and `heaptest` exercises the whole thing, including running the
heap dry (exhaustion must return NULL, never hang) and verifying
nothing leaked afterward.

### The clock — the PIT timer

The kernel now knows time passes. The 8254 PIT (Programmable
Interval Timer) is programmed for ~100 ticks per second and wired
to IRQ0. Every tick bumps a counter; `uptime` reads it
(`uptime: 12 seconds (1234 ticks)`). The handler does nothing else,
so a tick can never catch the kernel mid-print. The real rate is
99.998 Hz (divisor 11932 out of the 1,193,182 Hz base clock), so
`uptime` drifts about a second every 14 hours — good enough for
v0.3.

---

## The files

| File | What it does |
|---|---|
| `boot.S` | Multiboot2 header + the assembly that switches the CPU from 32-bit to 64-bit long mode. Also checks the CPU can actually do 64-bit, prints a red error to the screen if anything is wrong, builds the 16 MB page map, and carries the interrupt stubs (`irq0_stub` for the timer, `irq1_stub` for the keyboard, `isr_ignore` for everything else). |
| `kernel.c` | The kernel itself. VGA + serial printing, the IDT and PIC setup, the PIT timer (IRQ0), the PS/2 keyboard driver (scancode → ASCII, Shift/Caps Lock/Backspace/Enter), the shell (`dolo> `, help/about/ver/mem/echo/uptime/heaptest/clear), the page-frame allocator, and the heap (`kmalloc`/`kfree`). |
| `linker.ld` | Tells the linker where everything goes in memory: kernel at 1 MB, multiboot header first, code separate from data. Also defines `kernel_end`, the first address past the kernel, which the allocator uses. |
| `Makefile` | Builds it all. `make` = build the kernel, `make iso` = make a bootable ISO, `make run` = boot it in QEMU and show the log, `make test` = boot it in QEMU and drive the keyboard automatically (see below). |
| `grub.cfg` | GRUB's menu: one entry, "DoloOS v0.3", that loads the kernel with multiboot2. |
| `boot-test-v03.py` | The automated test: boots QEMU, types `help`, `about`, `ver`, `mem`, `echo`, `uptime` (twice), `heaptest`, `clear`, a backspace test and an unknown command through the QEMU monitor's `sendkey`, then checks the serial log and the screen dump. 21 checks, all must pass. |
| `repro-v02-fault.py` | Proves the v0.2 triple fault's root cause: rebuilds the buggy 4-byte-stride P2 fill in a temp dir, boots it in QEMU with `-d int`, and checks the fault signature matches v0.2's exactly (`#PF`, CR2 `0x80000011`, at the `lgdt`, reset loop). 4 checks, all must pass. |
| `boot-test-v02.py` | The v0.2 test, kept for history. It checks v0.2 strings, so it fails against v0.3 — v03 supersedes it. |
| `doloos.iso` | The bootable disk image `make iso` produces. This is what QEMU (or a real computer) boots from. |
| `boot.log` | Proof it booted — everything the kernel printed to the serial port, saved to a file by QEMU. |
| `screen.png` | Proof of what the screen looked like — a VGA screendump from the test run. |

---

## Build it

You need: `gcc`, `binutils` (as/ld), `grub-mkrescue`, `xorriso`,
`qemu-system-x86_64`. On Ubuntu:

```sh
sudo apt-get install -y gcc binutils grub-common xorriso qemu-system-x86
```

Then:

```sh
make        # builds doloos.kernel
make iso    # builds doloos.iso (bootable, with GRUB)
```

A clean build prints the compile lines and nothing else — no errors,
no warnings.

---

## Boot it

```sh
make run
```

That boots the ISO in QEMU with no window and saves what the kernel
prints to `boot.log`. You should see:

```
DoloOS v0.3
Create Nothing But Bangas
Kernel up. v0.3 - it boots, types, and remembers.
memory: 3809 pages, self-test OK
map: 16 MB, high page OK
heap: self-test OK
Type 'help' and press Enter.
dolo>
```

### How to type in QEMU

**With a window** (the easy way — click into the window and type):

```sh
qemu-system-x86_64 -cdrom doloos.iso -serial stdio
```

The gold `dolo> ` prompt is on the VGA screen; the same words also
go out the serial port. Click inside the QEMU window to give it the
keyboard, type a command, press Enter. (To get your mouse back, press
Ctrl+Alt.)

**Without a window** (headless, like `make run`): the QEMU monitor
can send keys for you. Start QEMU with a monitor socket:

```sh
qemu-system-x86_64 -cdrom doloos.iso -serial file:boot.log \
    -display none -monitor unix:/tmp/mon.sock,server,nowait
```

then, from another terminal, send keys with `sendkey` (one key at a
time, with a small pause between them):

```sh
# type "help" and press Enter
echo "sendkey h" | socat - unix:/tmp/mon.sock
echo "sendkey e" | socat - unix:/tmp/mon.sock
echo "sendkey l" | socat - unix:/tmp/mon.sock
echo "sendkey p" | socat - unix:/tmp/mon.sock
echo "sendkey ret" | socat - unix:/tmp/mon.sock
```

`boot-test-v03.py` does exactly this, automatically, and checks the
results — that's what `make test` runs.

### Run the automated test

```sh
make test
```

It boots QEMU, types `help`, `about`, `ver`, `mem`, `echo hello dolo`,
`uptime` (twice, with a gap — the tick count must increase), `heaptest`,
`clear`, a backspace test (`helx` + backspace + `p` → `help`) and an
unknown command (`xyzzy`), then checks the serial log and the screen
dump. All 21 checks must pass. On this machine they do:

```
PASS - banner version
PASS - banner tagline
PASS - memory self-test
PASS - help hint
PASS - shell prompt
PASS - help output
PASS - help lists new commands
PASS - about output
PASS - ver output
PASS - mem output
PASS - clear ran
PASS - unknown command
PASS - help ran twice (backspace test)
PASS - map 16 MB (page count >= 3000)
PASS - map high page OK
PASS - heap self-test OK
PASS - mem shows heap
PASS - echo output
PASS - uptime output
PASS - uptime ticks increase
PASS - heaptest OK
```

(On a real computer you could burn the ISO to a USB stick and boot it
for real — v0.3 only prints and reads the keyboard, so it's safe to
try, but save that for later.)

---

## Known issue — the 16 MB memory map (RESOLVED in v0.3)

The plan for v0.2 was to identity-map the first 16 MB with eight
2 MB huge pages in the P2 table, so the allocator could own 2–16 MB.
That map **triple-faulted**: QEMU reset in a loop as soon as paging
was turned on. v0.3 found and fixed it. The root cause:

**The P2 fill loop stepped 4 bytes per entry instead of 8.** Each
P2 entry is 8 bytes, but the v0.2 experiment wrote them with
32-bit stores at a 4-byte stride, so the eight addresses packed
into the low dwords of four entries — and the address meant for
P2[1] landed in P2[0]'s *high* dword. P2[0] became
`0x00200083_00000083`, which maps 0–2 MB to a physical address
around `0x20008300000000`, far beyond any real RAM. The v0.2 notes
recorded the page tables as "verified correct", but that check read
them back from the QEMU monitor as 32-bit words, which only shows
the low dword of each 64-bit entry — the corruption was invisible
to it.

The full chain, once paging turns on (`mov %cr0`):

1. The fetch of the next instruction (`lgdt`) goes through the
   corrupted P2[0] to a nonexistent physical address. QEMU returns
   zeros for that read.
2. Zeros decode as `add [eax], al` — a read-modify-write through
   EAX. EAX still holds the CR0 value just written, `0x80000011`.
3. The read from linear `0x80000011` walks P4[0] → P3, and P3[2]
   (covering `0x80000000`) is not present → **#PF, error 0,
   CR2 = `0x80000011`** — the faulting address is the CR0 value
   itself, which is why it looked so strange.
4. No IDT is set up yet (we're still in boot.S), so the #PF
   double-faults and triple-faults, and QEMU resets in a loop.

**Proof:** `repro-v02-fault.py` rebuilds the buggy fill and gets
the exact same signature — `#PF` error 0, CR2 `0x80000011`,
EAX `0x80000011`, at the `lgdt` (EIP `0x100096`), in a reset loop
(12 CPU resets in 6 seconds). The fix is the 8-byte stride in
`boot.S` (each entry written as two explicit 32-bit stores, low
dword then high dword = 0), and the v0.3 test proves the map by
writing to the top page of the 16 MB region and reading it back
(`map: 16 MB, high page OK`).

---

## Roadmap — what's next

**v0.2 — talk back. DONE.** Keyboard input (IDT + IRQ1 + scancode
driver), a shell (`help`, `about`, `ver`, `mem`, `clear`), and the
start of memory management (a page-frame allocator). All 13
automated test checks pass.

**v0.3 — more memory, more useful. DONE.** The 16 MB map fault
found and fixed (see "Known issue" below), the allocator grown to
own 2–16 MB (~3,809 pages), a heap (`kmalloc`/`kfree`) built on
the allocator, a clock/timer (the PIT, `uptime`), and a bigger
shell (`echo`, `uptime`, `heaptest`, argument parsing). All 21
automated test checks pass — the 13 v0.2 checks plus 8 new ones.

**Later:** reading files from disk, loading and running separate
programs, and eventually a graphical screen instead of text. Every
real OS is just these steps, repeated for years.

---

## Learn more

- The OSDev Wiki — https://wiki.osdev.org — the bible for this stuff.
  Start with "Bare Bones" and "Setting Up Long Mode".
- The Multiboot2 spec — https://www.gnu.org/software/grub/manual/multiboot2/
- Intel's manuals (volume 3, system programming) for how paging and
  long mode actually work, when you're ready to go deep.

Built by Wesley Robinson (Dolo45) with Muse, November 2026.
Create Nothing But Bangas.
