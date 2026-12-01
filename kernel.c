/* DoloOS v0.3 — kernel.c
 *
 * What v0.2 had: VGA + serial printing, IDT + PIC, PS/2 keyboard
 * driver, the `dolo> ` shell (help/about/ver/mem/clear), and a
 * page-frame allocator over the first 2 MB.
 * What v0.3 adds:
 *
 *   - The 16 MB identity map (boot.S): the triple fault is fixed,
 *     and the page-frame allocator now owns the free memory up
 *     to 16 MB — about 3,900 pages instead of 245.
 *   - A heap: kmalloc()/kfree() for the kernel, built on the
 *     page-frame allocator (free-list, split + coalesce, one
 *     4 KB page per arena chunk, max 4,080 bytes per call).
 *     `mem` shows heap usage; `heaptest` exercises it.
 *   - A clock: the PIT timer (IRQ0, ~100 ticks/second) and an
 *     `uptime` command that reports seconds and ticks.
 *   - Shell: `echo` (prints its arguments) plus argument
 *     parsing, so commands can take words after the name.
 *   - Boot self-tests for the map (write/read the top page of
 *     the 16 MB region) and the heap, on top of the v0.2
 *     page-frame self-test.
 *
 * The interrupt handler itself does almost nothing: it only reads
 * the scancode and enqueues a character. All the real work
 * (echoing, running commands) happens in the shell's main loop,
 * so an interrupt can never catch the kernel halfway through
 * printing.
 */

#include <stdint.h>
#include <stddef.h>

#define DOLOOS_VERSION "0.3"

/* ---------- tiny helpers for talking to hardware ports ---------- */

static inline uint8_t inb(uint16_t port) {
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void outb(uint16_t port, uint8_t value) {
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

/* ---------- VGA text mode (the screen) ---------- */

static volatile uint16_t *const VGA = (uint16_t *)0xB8000;
static const int VGA_COLS = 80;
static const int VGA_ROWS = 25;
static int vga_row = 0;
static int vga_col = 0;

/* color byte: background (high nibble) + foreground (low nibble).
 * 0x0E = gold/yellow text on black. 0x07 = light grey on black. */
#define VGA_GOLD 0x0E
#define VGA_GREY 0x07

/* Move every line up one row and blank the bottom row. */
static void vga_scroll(void) {
    for (int row = 1; row < VGA_ROWS; row++) {
        for (int col = 0; col < VGA_COLS; col++) {
            VGA[(row - 1) * VGA_COLS + col] = VGA[row * VGA_COLS + col];
        }
    }
    for (int col = 0; col < VGA_COLS; col++) {
        VGA[(VGA_ROWS - 1) * VGA_COLS + col] = (uint16_t)VGA_GREY << 8 | ' ';
    }
    vga_row = VGA_ROWS - 1;
}

static void vga_clear(void) {
    for (int i = 0; i < VGA_COLS * VGA_ROWS; i++) {
        VGA[i] = (uint16_t)VGA_GREY << 8 | ' ';
    }
    vga_row = 0;
    vga_col = 0;
}

static void vga_putc(char c, uint8_t color) {
    if (c == '\n') {
        vga_col = 0;
        vga_row++;
    } else {
        VGA[vga_row * VGA_COLS + vga_col] = (uint16_t)color << 8 | (uint8_t)c;
        vga_col++;
        if (vga_col >= VGA_COLS) {
            vga_col = 0;
            vga_row++;
        }
    }
    if (vga_row >= VGA_ROWS) {
        vga_scroll();
    }
}

/* Erase one character to the left (for Backspace). Only works
 * inside the current line — at column 0 there is nothing to erase. */
static void vga_backspace(void) {
    if (vga_col > 0) {
        vga_col--;
        VGA[vga_row * VGA_COLS + vga_col] = (uint16_t)VGA_GREY << 8 | ' ';
    }
}

static void vga_puts(const char *s, uint8_t color) {
    for (size_t i = 0; s[i] != '\0'; i++) {
        vga_putc(s[i], color);
    }
}

/* ---------- serial port COM1 (for the boot log) ---------- */

#define COM1 0x3F8

static void serial_init(void) {
    outb(COM1 + 1, 0x00);   /* disable interrupts */
    outb(COM1 + 3, 0x80);   /* enable divisor latch (set baud rate) */
    outb(COM1 + 0, 0x03);   /* divisor low byte: 38400 baud */
    outb(COM1 + 1, 0x00);   /* divisor high byte */
    outb(COM1 + 3, 0x03);   /* 8 data bits, no parity, 1 stop bit */
    outb(COM1 + 2, 0xC7);   /* enable FIFO, clear it, 14-byte threshold */
    outb(COM1 + 4, 0x0B);   /* IRQs on, RTS + DSR set */
}

static void serial_putc(char c) {
    /* wait until the transmitter is empty (line status bit 5) */
    while ((inb(COM1 + 5) & 0x20) == 0) {
        /* spin */
    }
    outb(COM1, (uint8_t)c);
}

static void serial_puts(const char *s) {
    for (size_t i = 0; s[i] != '\0'; i++) {
        serial_putc(s[i]);
    }
}

/* ---------- print to BOTH the screen and the serial log ---------- */

static void kputc(char c, uint8_t color) {
    vga_putc(c, color);
    serial_putc(c);
}

static void kprint(const char *s, uint8_t color) {
    vga_puts(s, color);
    serial_puts(s);
}

static void kprintln(const char *s, uint8_t color) {
    kprint(s, color);
    kputc('\n', color);
}

static void kprint_num(uint64_t n, uint8_t color) {
    char buf[21];
    int i = 0;
    if (n == 0) {
        kprint("0", color);
        return;
    }
    while (n > 0) {
        buf[i++] = (char)('0' + (n % 10));
        n /= 10;
    }
    while (i > 0) {
        i--;
        kputc(buf[i], color);
    }
}

/* ---------- the interrupt table (IDT) ----------
 *
 * The CPU needs a table of 256 entries, one per interrupt vector.
 * Each entry says where to jump (a stub in boot.S) and which code
 * segment to use. We point every entry at isr_ignore except
 * vector 33 (IRQ1, the keyboard), which points at irq1_stub.
 *
 * Why remap the PIC? Out of reset, the 8259 PIC maps hardware
 * IRQs 0-15 onto CPU vectors 8-15 — which collide with the CPU's
 * own exception vectors (a double fault is vector 8). So we
 * reprogram it: IRQs 0-7 become vectors 32-39, IRQs 8-15 become
 * 40-47. The keyboard is IRQ1, so it arrives as vector 33.
 */

struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;         /* interrupt stack table: 0 = use current stack */
    uint8_t  type_attr;   /* 0x8E = present, ring 0, 64-bit interrupt gate */
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t zero;
} __attribute__((packed));

struct idt_ptr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

static struct idt_entry idt[256];
static struct idt_ptr idt_p;

extern void irq0_stub(void);
extern void irq1_stub(void);
extern void isr_ignore(void);

static void idt_set_gate(int n, void *handler) {
    uint64_t addr = (uint64_t)handler;
    idt[n].offset_low  = (uint16_t)(addr & 0xFFFF);
    idt[n].selector    = 0x08;   /* kernel code segment from boot.S's GDT */
    idt[n].ist         = 0;
    idt[n].type_attr   = 0x8E;
    idt[n].offset_mid  = (uint16_t)((addr >> 16) & 0xFFFF);
    idt[n].offset_high = (uint32_t)((addr >> 32) & 0xFFFFFFFF);
    idt[n].zero        = 0;
}

static void idt_init(void) {
    for (int i = 0; i < 256; i++) {
        idt_set_gate(i, isr_ignore);
    }
    idt_set_gate(32, irq0_stub);   /* IRQ0 = PIT timer */
    idt_set_gate(33, irq1_stub);   /* IRQ1 = PS/2 keyboard */
    idt_p.limit = sizeof(idt) - 1;
    idt_p.base  = (uint64_t)&idt;
    __asm__ volatile ("lidt %0" : : "m"(idt_p));
}

static void pic_remap(void) {
    /* ICW1: start init, expect ICW4 */
    outb(0x20, 0x11);
    outb(0xA0, 0x11);
    /* ICW2: vector offsets — master 32, slave 40 */
    outb(0x21, 0x20);
    outb(0xA1, 0x28);
    /* ICW3: master has a slave on IRQ2; slave's cascade identity is 2 */
    outb(0x21, 0x04);
    outb(0xA1, 0x02);
    /* ICW4: 8086/88 mode */
    outb(0x21, 0x01);
    outb(0xA1, 0x01);
    /* masks: IRQ0 (PIT timer) and IRQ1 (keyboard) unmasked on
     * the master; everything masked on the slave (we use no
     * slave IRQs). */
    outb(0x21, 0xFC);
    outb(0xA1, 0xFF);
}

/* ---------- the PS/2 keyboard driver ----------
 *
 * The keyboard talks in "scancodes" (set 1, US layout): one byte
 * per key press, and the same byte + 0x80 when the key is
 * released. The IRQ handler reads the scancode from port 0x60
 * and turns it into an ASCII character with the tables below.
 * Shift keys and Caps Lock change what a letter becomes;
 * Backspace and Enter become their control characters; the
 * 0xE0 prefix (arrow keys, etc.) is ignored for now.
 *
 * Characters land in a 256-byte ring buffer. The shell reads
 * them out with kbd_pop(). If the buffer is full, new keys are
 * dropped rather than overwriting — better to lose a keystroke
 * than to corrupt the line being typed.
 */

#define KBD_BUF_SIZE 256
static volatile uint8_t kbd_buf[KBD_BUF_SIZE];
static volatile int kbd_head = 0;
static volatile int kbd_tail = 0;

static void kbd_push(char c) {
    int next = (kbd_head + 1) % KBD_BUF_SIZE;
    if (next == kbd_tail) {
        return;   /* buffer full — drop the keystroke */
    }
    kbd_buf[kbd_head] = (uint8_t)c;
    kbd_head = next;
}

static int kbd_pop(char *c) {
    if (kbd_head == kbd_tail) {
        return 0;   /* empty */
    }
    *c = (char)kbd_buf[kbd_tail];
    kbd_tail = (kbd_tail + 1) % KBD_BUF_SIZE;
    return 1;
}

/* scancode set 1 -> ASCII, no Shift held. Index = scancode.
 * 0 means "not a printable key" (Shift, Ctrl, F-keys, ...). */
static const char kbd_map[128] = {
    /* 0x00-0x0F */ 0,   0,   '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', 0,   0,
    /* 0x10-0x1F */ 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', 0,   0,   'a', 's',
    /* 0x20-0x2F */ 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0,   '\\','z', 'x', 'c', 'v',
    /* 0x30-0x3F */ 'b', 'n', 'm', ',', '.', '/', 0,   0,   0,   ' ', 0,   0,   0,   0,   0,   0,
    /* 0x40-0x4F */ 0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    /* 0x50-0x5F */ 0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    /* 0x60-0x6F */ 0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    /* 0x70-0x7F */ 0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
};

/* same table, with Shift held */
static const char kbd_map_shift[128] = {
    /* 0x00-0x0F */ 0,   0,   '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', 0,   0,
    /* 0x10-0x1F */ 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', 0,   0,   'A', 'S',
    /* 0x20-0x2F */ 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0,   '|', 'Z', 'X', 'C', 'V',
    /* 0x30-0x3F */ 'B', 'N', 'M', '<', '>', '?', 0,   0,   0,   ' ', 0,   0,   0,   0,   0,   0,
    /* 0x40-0x4F */ 0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    /* 0x50-0x5F */ 0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    /* 0x60-0x6F */ 0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    /* 0x70-0x7F */ 0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
};

static volatile int kbd_shift = 0;   /* bitmask: 1 = left Shift, 2 = right Shift */
static volatile int kbd_caps = 0;    /* Caps Lock toggled on */
static volatile int kbd_ext = 0;     /* last byte was the 0xE0 prefix */

static char kbd_translate(uint8_t sc, int shift, int caps) {
    char c;
    if (sc >= 128) {
        return 0;
    }
    c = shift ? kbd_map_shift[sc] : kbd_map[sc];
    /* Caps Lock flips the case of letters only (and cancels
     * Shift on letters, like a real keyboard does). */
    if (caps) {
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        } else if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
    }
    return c;
}

/* Called from irq1_stub in boot.S. Runs with interrupts already
 * off for this vector; all it does is read the scancode and
 * enqueue one character (or none). */
void keyboard_irq_handler(void) {
    uint8_t status = inb(0x64);
    if ((status & 0x01) == 0) {
        return;   /* output buffer empty — nothing to read */
    }
    uint8_t sc = inb(0x60);

    if (sc == 0xE0) {
        kbd_ext = 1;   /* next byte belongs to an extended key — ignore it */
        return;
    }
    if (sc & 0x80) {
        /* key release: only Shift matters, and only to turn it off */
        uint8_t key = (uint8_t)(sc & 0x7F);
        if (!kbd_ext) {
            if (key == 0x2A) kbd_shift &= ~1;
            if (key == 0x36) kbd_shift &= ~2;
        }
        kbd_ext = 0;
        return;
    }
    kbd_ext = 0;

    if (sc == 0x2A) { kbd_shift |= 1; return; }   /* left Shift down */
    if (sc == 0x36) { kbd_shift |= 2; return; }   /* right Shift down */
    if (sc == 0x3A) { kbd_caps = !kbd_caps; return; }  /* Caps Lock toggles */
    if (sc == 0x0E) { kbd_push('\b'); return; }    /* Backspace */
    if (sc == 0x1C) { kbd_push('\n'); return; }    /* Enter */

    char c = kbd_translate(sc, kbd_shift != 0, kbd_caps);
    if (c) {
        kbd_push(c);
    }
}

/* ---------- the PIT timer (IRQ0) ----------
 *
 * The 8254 Programmable Interval Timer is the kernel's clock.
 * Channel 0 is wired to IRQ0; we program it for mode 3 (square
 * wave) at ~100 ticks per second (divisor 11932 out of the
 * 1,193,182 Hz base clock). Every tick, the IRQ0 handler bumps
 * a counter. The `uptime` command reads it. The handler does
 * nothing else — the shell reads the counter whenever it wants,
 * so a tick can never catch the kernel mid-print.
 *
 * 100 Hz is a round number, not a promise: the real rate is
 * 1193182/11932 = 99.998... Hz, so `uptime` is off by about
 * a second every 14 hours. Good enough for v0.3.
 */

#define PIT_HZ 100
static volatile uint64_t pit_ticks = 0;

/* Called from irq0_stub in boot.S. */
void pit_irq_handler(void) {
    pit_ticks++;
}

static void pit_init(void) {
    /* divisor = 1193182 / 100 = 11932 (0x2E9C), low byte first */
    uint16_t divisor = 11932;
    outb(0x43, 0x36);   /* channel 0, low/high bytes, mode 3 */
    outb(0x40, (uint8_t)(divisor & 0xFF));
    outb(0x40, (uint8_t)((divisor >> 8) & 0xFF));
}

/* ---------- memory management: the page-frame allocator ----------
 *
 * The kernel hands out memory in 4 KB pages. The allocator owns
 * the free memory from the end of the kernel image (rounded up
 * to a page boundary) to the top of the 16 MB identity map, and
 * tracks each page with one bit in a bitmap: 0 = free, 1 = used.
 * That is roughly 15 MB, about 3,900 pages — a real allocator.
 * (v0.2 mapped only 2 MB, so the allocator owned ~245 pages;
 * the 16 MB map is fixed in v0.3 — see boot.S.)
 */

extern char kernel_end[];   /* first address past the kernel, linker.ld */

#define PMM_END    0x1000000UL  /* top of the 16 MB identity map */
#define PMM_PAGE   4096
/* Worst case: the kernel image is tiny, so the free region below
 * 16 MB can never hold more than 4096 pages. The bitmap is sized
 * for that; the real count is computed at boot. */
#define PMM_MAX_PAGES  4096

static uint8_t pmm_bitmap[PMM_MAX_PAGES / 8];   /* 512 bytes, in .bss */
static uint64_t pmm_start;   /* first allocatable page, set by pmm_init */
static size_t pmm_pages;     /* how many pages the region holds */

static void pmm_init(void) {
    pmm_start = ((uint64_t)kernel_end + PMM_PAGE - 1) & ~(uint64_t)(PMM_PAGE - 1);
    pmm_pages = (size_t)((PMM_END - pmm_start) / PMM_PAGE);
    if (pmm_pages > PMM_MAX_PAGES) {
        pmm_pages = PMM_MAX_PAGES;
    }
    for (size_t i = 0; i < sizeof(pmm_bitmap); i++) {
        pmm_bitmap[i] = 0;
    }
}

/* Returns the address of a free 4 KB page, or 0 if none is free. */
static uint64_t pmm_alloc(void) {
    for (size_t i = 0; i < pmm_pages; i++) {
        if ((pmm_bitmap[i / 8] & (uint8_t)(1u << (i % 8))) == 0) {
            pmm_bitmap[i / 8] |= (uint8_t)(1u << (i % 8));
            return pmm_start + i * PMM_PAGE;
        }
    }
    return 0;
}

static void pmm_free(uint64_t addr) {
    if (addr < pmm_start || addr >= pmm_start + pmm_pages * PMM_PAGE) {
        return;
    }
    size_t i = (size_t)((addr - pmm_start) / PMM_PAGE);
    pmm_bitmap[i / 8] &= (uint8_t)~(1u << (i % 8));
}

static size_t pmm_free_count(void) {
    size_t n = 0;
    for (size_t i = 0; i < pmm_pages; i++) {
        if ((pmm_bitmap[i / 8] & (uint8_t)(1u << (i % 8))) == 0) {
            n++;
        }
    }
    return n;
}

/* ---------- the heap: kmalloc() / kfree() ----------
 *
 * A small kernel heap on top of the page-frame allocator. The
 * heap owns whole 4 KB pages ("arena" chunks). Each chunk is
 * carved into blocks; every block starts with a header, and the
 * blocks form one list in address order, so freeing a block can
 * merge it with its neighbours (coalescing) and the heap never
 * fragments into slivers it cannot reuse.
 *
 * Limits, stated plainly: one call can ask for at most
 * PMM_PAGE - sizeof(header) = 4,064 bytes — a bigger ask
 * returns NULL, because a block never spans two pages. A future
 * version can add multi-page blocks; v0.3 keeps the allocator
 * simple and correct instead. kmalloc(0) also returns NULL.
 * The header is 32 bytes, so every payload starts 16-byte
 * aligned. A bad pointer (wrong magic, or already freed) is
 * ignored by kfree instead of corrupting the heap.
 */

#define HEAP_MAGIC 0x48454150u   /* "HEAP" in ASCII */
#define HEAP_ALIGN 16
#define HEAP_MAX_ALLOC (PMM_PAGE - sizeof(struct heap_block))

struct heap_block {
    size_t size;                /* usable bytes after this header */
    int free;                   /* 1 = on the free list */
    uint32_t magic;             /* HEAP_MAGIC — catches bad pointers */
    uint32_t reserved;          /* padding: header is 32 bytes */
    struct heap_block *next;    /* next block in address order */
};

static struct heap_block *heap_head = NULL;
static size_t heap_pages = 0;   /* arena pages the heap owns */
static size_t heap_allocs = 0;
static size_t heap_frees = 0;

static void *kmalloc(size_t size) {
    if (size == 0 || size > HEAP_MAX_ALLOC) {
        return NULL;
    }
    size = (size + HEAP_ALIGN - 1) & ~(size_t)(HEAP_ALIGN - 1);

    for (;;) {
        /* first fit: the first free block big enough wins */
        for (struct heap_block *b = heap_head; b; b = b->next) {
            if (b->free && b->size >= size) {
                /* split off the leftover if it can hold a
                 * header plus 16 bytes of payload */
                if (b->size >= size + sizeof(struct heap_block) + HEAP_ALIGN) {
                    struct heap_block *rest = (struct heap_block *)
                        ((char *)(b + 1) + size);
                    rest->size = b->size - size - sizeof(struct heap_block);
                    rest->free = 1;
                    rest->magic = HEAP_MAGIC;
                    rest->reserved = 0;
                    rest->next = b->next;
                    b->size = size;
                    b->next = rest;
                }
                b->free = 0;
                heap_allocs++;
                return (void *)(b + 1);
            }
        }
        /* nothing fits — grow the arena by one page and retry */
        uint64_t page = pmm_alloc();
        if (!page) {
            return NULL;   /* out of memory, honestly */
        }
        heap_pages++;
        struct heap_block *b = (struct heap_block *)page;
        b->size = PMM_PAGE - sizeof(struct heap_block);
        b->free = 1;
        b->magic = HEAP_MAGIC;
        b->reserved = 0;
        b->next = NULL;
        /* insert in address order so coalescing works */
        if (!heap_head || b < heap_head) {
            b->next = heap_head;
            heap_head = b;
        } else {
            struct heap_block *p = heap_head;
            while (p->next && p->next < b) {
                p = p->next;
            }
            b->next = p->next;
            p->next = b;
        }
    }
}

static void kfree(void *ptr) {
    if (!ptr) {
        return;
    }
    struct heap_block *b = (struct heap_block *)ptr - 1;
    if (b->magic != HEAP_MAGIC || b->free) {
        return;   /* not a heap block, or already freed — ignore */
    }
    b->free = 1;
    heap_frees++;
    /* merge with the next block if it is free and adjacent */
    if (b->next && b->next->free &&
        (char *)b->next == (char *)(b + 1) + b->size) {
        b->size += sizeof(struct heap_block) + b->next->size;
        b->next = b->next->next;
    }
    /* merge with the previous block if it is free and adjacent */
    struct heap_block *prev = NULL;
    for (struct heap_block *p = heap_head; p && p != b; p = p->next) {
        prev = p;
    }
    if (prev && prev->free &&
        (char *)b == (char *)(prev + 1) + prev->size) {
        prev->size += sizeof(struct heap_block) + b->size;
        prev->next = b->next;
    }
}

/* Walk the list and add up what the heap holds. Used and total
 * count the header too; blocks counts every block, free or not. */
static void heap_stats(size_t *used, size_t *total, size_t *blocks) {
    size_t u = 0, t = 0, n = 0;
    for (struct heap_block *b = heap_head; b; b = b->next) {
        t += sizeof(struct heap_block) + b->size;
        if (!b->free) {
            u += sizeof(struct heap_block) + b->size;
        }
        n++;
    }
    *used = u;
    *total = t;
    *blocks = n;
}

/* Boot self-test: allocate a spread of sizes, write a pattern
 * into each, read it back, free everything, and check that a
 * zero-size ask and an oversize ask both return NULL. Returns
 * 1 if every check passed. */
static int heap_self_test(void) {
    void *a = kmalloc(16);
    void *b = kmalloc(100);
    void *c = kmalloc(1024);
    void *d = kmalloc(4000);
    if (!a || !b || !c || !d) {
        return 0;
    }
    for (size_t i = 0; i < 16; i++) ((uint8_t *)a)[i] = (uint8_t)(0xA0 + i);
    for (size_t i = 0; i < 100; i++) ((uint8_t *)b)[i] = (uint8_t)i;
    for (size_t i = 0; i < 1024; i++) ((uint8_t *)c)[i] = (uint8_t)(i & 0xFF);
    for (size_t i = 0; i < 4000; i++) ((uint8_t *)d)[i] = (uint8_t)(0xFF - (i & 0xFF));
    for (size_t i = 0; i < 16; i++) if (((uint8_t *)a)[i] != (uint8_t)(0xA0 + i)) return 0;
    for (size_t i = 0; i < 100; i++) if (((uint8_t *)b)[i] != (uint8_t)i) return 0;
    for (size_t i = 0; i < 1024; i++) if (((uint8_t *)c)[i] != (uint8_t)(i & 0xFF)) return 0;
    for (size_t i = 0; i < 4000; i++) if (((uint8_t *)d)[i] != (uint8_t)(0xFF - (i & 0xFF))) return 0;
    kfree(a);
    kfree(b);
    kfree(c);
    kfree(d);
    if (kmalloc(0) != NULL) {
        return 0;
    }
    if (kmalloc(HEAP_MAX_ALLOC + 1) != NULL) {
        return 0;
    }
    /* freeing NULL and freeing twice must be safe */
    kfree(NULL);
    void *e = kmalloc(32);
    if (!e) {
        return 0;
    }
    kfree(e);
    kfree(e);
    return 1;
}

/* ---------- the shell ---------- */

#define SHELL_BUF 128
static char shell_line[SHELL_BUF];
static int shell_len = 0;

static int streq(const char *a, const char *b) {
    while (*a && *b) {
        if (*a != *b) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == *b;
}

static void shell_prompt(void) {
    kprint("dolo> ", VGA_GOLD);
}

/* `heaptest` — the thorough heap workout, run from the shell.
 * 1. Allocate a spread of sizes, write patterns, verify, free.
 * 2. Exhaustion: allocate 2 KB blocks until kmalloc returns
 *    NULL. That must happen (not hang), and only after a lot
 *    of blocks (the heap really grows).
 * 3. Verify every block's marker bytes, free them all.
 * 4. Leak check: after freeing everything the heap must be
 *    fully free (used == 0) and every page must be accounted
 *    for — pages free in the PMM plus pages the heap owns must
 *    equal the total page count.
 * Prints "heap test OK" or "heap test FAILED: <reason>".
 */
#define HEAPTEST_MAX_BLOCKS 10000
static void *heaptest_ptrs[HEAPTEST_MAX_BLOCKS];  /* 80 KB in .bss */

static void shell_heaptest(void) {
    void *a = kmalloc(16);
    void *b = kmalloc(100);
    void *c = kmalloc(1024);
    void *d = kmalloc(4000);
    if (!a || !b || !c || !d) {
        kprintln("heap test FAILED: pattern alloc returned NULL", VGA_GOLD);
        return;
    }
    for (size_t i = 0; i < 16; i++) ((uint8_t *)a)[i] = (uint8_t)(0xA0 + i);
    for (size_t i = 0; i < 100; i++) ((uint8_t *)b)[i] = (uint8_t)i;
    for (size_t i = 0; i < 1024; i++) ((uint8_t *)c)[i] = (uint8_t)(i & 0xFF);
    for (size_t i = 0; i < 4000; i++) ((uint8_t *)d)[i] = (uint8_t)(0xFF - (i & 0xFF));
    for (size_t i = 0; i < 16; i++) if (((uint8_t *)a)[i] != (uint8_t)(0xA0 + i)) { kprintln("heap test FAILED: pattern a", VGA_GOLD); return; }
    for (size_t i = 0; i < 100; i++) if (((uint8_t *)b)[i] != (uint8_t)i) { kprintln("heap test FAILED: pattern b", VGA_GOLD); return; }
    for (size_t i = 0; i < 1024; i++) if (((uint8_t *)c)[i] != (uint8_t)(i & 0xFF)) { kprintln("heap test FAILED: pattern c", VGA_GOLD); return; }
    for (size_t i = 0; i < 4000; i++) if (((uint8_t *)d)[i] != (uint8_t)(0xFF - (i & 0xFF))) { kprintln("heap test FAILED: pattern d", VGA_GOLD); return; }
    kfree(a);
    kfree(b);
    kfree(c);
    kfree(d);

    size_t n = 0;
    void *p;
    while (n < HEAPTEST_MAX_BLOCKS && (p = kmalloc(2048)) != NULL) {
        heaptest_ptrs[n++] = p;
        ((uint8_t *)p)[0] = 0xAA;
        ((uint8_t *)p)[2047] = 0x55;
    }
    if (n < 100) {
        kprintln("heap test FAILED: heap exhausted too early", VGA_GOLD);
        for (size_t i = 0; i < n; i++) kfree(heaptest_ptrs[i]);
        return;
    }
    if (n >= HEAPTEST_MAX_BLOCKS) {
        kprintln("heap test FAILED: pointer array full, not exhausted", VGA_GOLD);
        for (size_t i = 0; i < n; i++) kfree(heaptest_ptrs[i]);
        return;
    }
    for (size_t i = 0; i < n; i++) {
        if (((uint8_t *)heaptest_ptrs[i])[0] != 0xAA ||
            ((uint8_t *)heaptest_ptrs[i])[2047] != 0x55) {
            kprintln("heap test FAILED: block corrupted", VGA_GOLD);
            for (size_t j = 0; j < n; j++) kfree(heaptest_ptrs[j]);
            return;
        }
    }
    for (size_t i = 0; i < n; i++) {
        kfree(heaptest_ptrs[i]);
    }
    size_t hu, ht, hb;
    heap_stats(&hu, &ht, &hb);
    (void)hb;
    if (hu != 0) {
        kprintln("heap test FAILED: heap not fully freed", VGA_GOLD);
        return;
    }
    if (pmm_free_count() + heap_pages != pmm_pages) {
        kprintln("heap test FAILED: page accounting off", VGA_GOLD);
        return;
    }
    kprint("heap test OK: ", VGA_GREY);
    kprint_num(n, VGA_GREY);
    kprintln(" blocks to exhaustion, all freed", VGA_GREY);
}

static void shell_exec(const char *line) {
    /* Split the line into a command (first word) and its args
     * (everything after the first space). Commands that take no
     * arguments ignore the args; `echo` prints them. */
    char cmd[SHELL_BUF];
    const char *args = "";
    int i = 0;
    while (line[i] && line[i] != ' ' && i < SHELL_BUF - 1) {
        cmd[i] = line[i];
        i++;
    }
    cmd[i] = '\0';
    int j = i;
    while (line[j] == ' ') {
        j++;
    }
    args = line + j;
    if (cmd[0] == '\0') {
        return;   /* empty line — just a fresh prompt */
    }
    if (streq(cmd, "help")) {
        kprintln("Commands:", VGA_GREY);
        kprintln("  help     - show this list", VGA_GREY);
        kprintln("  about    - what DoloOS is", VGA_GREY);
        kprintln("  ver      - show the version", VGA_GREY);
        kprintln("  mem      - show memory (pages + heap)", VGA_GREY);
        kprintln("  echo ... - print the words after echo", VGA_GREY);
        kprintln("  uptime   - seconds since boot (PIT timer)", VGA_GREY);
        kprintln("  heaptest - exercise the heap allocator", VGA_GREY);
        kprintln("  clear    - clear the screen", VGA_GREY);
    } else if (streq(cmd, "about")) {
        kprintln("DoloOS is a real operating system kernel, built", VGA_GREY);
        kprintln("from scratch by Wesley Robinson (Dolo45). No", VGA_GREY);
        kprintln("Linux, no Windows underneath - this code IS the", VGA_GREY);
        kprintln("operating system. v0.3 adds a 16 MB memory map,", VGA_GREY);
        kprintln("a heap (malloc), and a timer. Create Nothing", VGA_GREY);
        kprintln("But Bangas.", VGA_GOLD);
    } else if (streq(cmd, "ver")) {
        kprintln("DoloOS v0.3 - kernel 0.3, shell 2.0", VGA_GREY);
    } else if (streq(cmd, "mem")) {
        kprint("Memory: ", VGA_GREY);
        kprint_num(pmm_free_count(), VGA_GREY);
        kprint(" of ", VGA_GREY);
        kprint_num(pmm_pages, VGA_GREY);
        kprintln(" pages free (4 KB each)", VGA_GREY);
        size_t hu, ht, hb;
        heap_stats(&hu, &ht, &hb);
        kprint("Heap: ", VGA_GREY);
        kprint_num(hu / 1024, VGA_GREY);
        kprint(" KB used / ", VGA_GREY);
        kprint_num(ht / 1024, VGA_GREY);
        kprint(" KB total (", VGA_GREY);
        kprint_num(hb, VGA_GREY);
        kprintln(" blocks)", VGA_GREY);
    } else if (streq(cmd, "echo")) {
        kprintln(args, VGA_GREY);
    } else if (streq(cmd, "uptime")) {
        uint64_t t = pit_ticks;
        kprint("uptime: ", VGA_GREY);
        kprint_num(t / PIT_HZ, VGA_GREY);
        kprint(" seconds (", VGA_GREY);
        kprint_num(t, VGA_GREY);
        kprintln(" ticks)", VGA_GREY);
    } else if (streq(cmd, "heaptest")) {
        shell_heaptest();
    } else if (streq(cmd, "clear")) {
        vga_clear();
        serial_puts("[screen cleared]\n");
    } else {
        kprint("unknown command: ", VGA_GREY);
        kprintln(line, VGA_GREY);
        kprintln("Try 'help'.", VGA_GREY);
    }
}

static void shell_run(void) {
    shell_prompt();
    for (;;) {
        char c;
        /* Wait for a key. The cli/sti/hlt dance is the safe way
         * to sleep: check the buffer with interrupts off, then
         * re-enable them and halt in the same breath, so a key
         * that arrives in between can still wake us up. */
        __asm__ volatile ("cli");
        int have = kbd_pop(&c);
        if (!have) {
            __asm__ volatile ("sti");
            __asm__ volatile ("hlt");
            continue;
        }
        __asm__ volatile ("sti");

        if (c == '\n') {
            shell_line[shell_len] = '\0';
            kputc('\n', VGA_GREY);
            shell_exec(shell_line);
            shell_len = 0;
            shell_prompt();
        } else if (c == '\b') {
            if (shell_len > 0) {
                shell_len--;
                vga_backspace();
                serial_puts("\b \b");
            }
        } else {
            if (shell_len < SHELL_BUF - 1) {
                shell_line[shell_len++] = c;
                kputc(c, VGA_GREY);
            }
        }
    }
}

/* ---------- the kernel's front door ---------- */

void kernel_main(void) {
    vga_clear();
    serial_init();

    /* the screen gets color, the serial log gets the same words */
    vga_puts("DoloOS v0.3\n", VGA_GOLD);
    vga_puts("Create Nothing But Bangas\n", VGA_GREY);
    vga_puts("Kernel up. v0.3 - it boots, types, and remembers.\n", VGA_GREY);
    serial_puts("DoloOS v0.3\n");
    serial_puts("Create Nothing But Bangas\n");
    serial_puts("Kernel up. v0.3 - it boots, types, and remembers.\n");

    /* memory: allocator up, then a quick self-test — grab a page,
     * write both ends of it, read them back, give it back. */
    pmm_init();
    uint64_t test_page = pmm_alloc();
    int mem_ok = 0;
    if (test_page) {
        volatile uint8_t *p = (uint8_t *)test_page;
        p[0] = 0xD0;
        p[PMM_PAGE - 1] = 0x45;
        mem_ok = (p[0] == 0xD0 && p[PMM_PAGE - 1] == 0x45);
        pmm_free(test_page);
    }
    kprint("memory: ", VGA_GREY);
    kprint_num(pmm_pages, VGA_GREY);
    kprint(" pages, self-test ", VGA_GREY);
    kprintln(mem_ok ? "OK" : "FAILED", mem_ok ? VGA_GREY : VGA_GOLD);

    /* map test: the top page of the 16 MB region must be readable
     * and writable. If boot.S had only mapped 2 MB, this write
     * would fault — so this line is the proof the map grew. */
    volatile uint8_t *top = (uint8_t *)(PMM_END - PMM_PAGE);
    top[0] = 0xD0;
    top[PMM_PAGE - 1] = 0x45;
    int map_ok = (top[0] == 0xD0 && top[PMM_PAGE - 1] == 0x45);
    kprint("map: 16 MB, high page ", VGA_GREY);
    kprintln(map_ok ? "OK" : "FAILED", map_ok ? VGA_GREY : VGA_GOLD);

    /* heap: self-test at boot (alloc/verify/free, NULL checks). */
    int heap_ok = heap_self_test();
    kprint("heap: self-test ", VGA_GREY);
    kprintln(heap_ok ? "OK" : "FAILED", heap_ok ? VGA_GREY : VGA_GOLD);

    /* interrupts: table up, PIC remapped, timer started, then
     * turn interrupts on for real. */
    idt_init();
    pic_remap();
    pit_init();
    __asm__ volatile ("sti");

    kprintln("Type 'help' and press Enter.", VGA_GREY);

    /* from here on the kernel IS the shell. It never returns. */
    shell_run();

    for (;;) {
        __asm__ volatile ("hlt");
    }
}
