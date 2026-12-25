//
// vm.h - Eternal Computer (ESI Subleq+) Virtual Machine for Bare-Metal RPi 5
//
// Ported from eternal/vm/vm.c to Circle on Raspberry Pi 5 (AArch64).
//
#ifndef _eternal_rpi5_vm_h
#define _eternal_rpi5_vm_h

#include <stdint.h>
#include <stddef.h>

#define VM_FB_WIDTH                 800
#define VM_FB_HEIGHT                512
#define VM_FB_SIZE                  (VM_FB_WIDTH * VM_FB_HEIGHT * 4)
#define VM_FB_ADDR                  (0x60000000 - VM_FB_SIZE)
#define VM_FB_WORD_OFFSET           (VM_FB_ADDR / 4)
#define VM_MEM_WORDS                (3 << 27)                  // 402,653,184 slots (1.5 GiB)
#define VM_MEM_BYTES                ((size_t)VM_MEM_WORDS * 4) // 1,610,612,736 bytes

#define VM_DISPLAY_UPDATE_MS        (1000 / 30)                // ~30 FPS
#define VM_TIMER_IRQ_INTERVAL       800000

struct TVMCallbacks
{
	void *ctx;

	// Poll one keyboard event: >0 = key down USB HID scancode, <0 = key up, 0 = none
	int (*kb_poll)(void *ctx);

	// Output one byte to serial console (PUTCHAR when B == -1)
	void (*console_putc)(void *ctx, char ch);

	// Fill clock slots mem[64..67]: sec_lo, sec_hi, nsec (0..999,999,999), pad=0
	void (*update_clock)(void *ctx, int32_t *clock_slots);

	// Monotonic millisecond tick counter
	uint32_t (*get_ticks_ms)(void *ctx);

	// Render 800x512 XRGB8888 VM framebuffer to native HDMI framebuffer
	void (*render_fb)(void *ctx, const uint32_t *vm_fb);

	// Periodic lightweight I/O poll (UART RX drain, USB hotplug)
	void (*poll_io)(void *ctx, int full_poll);
};

// Execute loaded capsule in `mem` (length VM_MEM_WORDS) starting at PC = 0.
// Returns when C == 0 (VM halt).
void eternal_vm_run(int32_t *mem, const TVMCallbacks *cb);

#endif
