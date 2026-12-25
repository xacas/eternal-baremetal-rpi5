//
// vm.cpp - Eternal Computer (ESI Subleq+) Virtual Machine Core
//
// Direct bare-metal port of eternal/vm/vm.c for Raspberry Pi 5 (AArch64).
//
#include "vm.h"

static inline __attribute__((always_inline)) int32_t vm_fetch(const int32_t *mem, int32_t &pc)
{
	int32_t raw = mem[pc++];
	return (raw & 1) ? (mem[raw / 4] / 4) : (raw / 4);
}

void eternal_vm_run(int32_t * __restrict mem, const TVMCallbacks *cb)
{
	int32_t pc = 0;
	int32_t timer = 0;
	uint32_t poll_counter = 0;
	uint32_t last_render = cb->get_ticks_ms(cb->ctx);
	void * const ctx = cb->ctx;
	const uint32_t * const vm_fb = reinterpret_cast<const uint32_t *>(&mem[VM_FB_WORD_OFFSET]);

	int32_t a, b, c;

	do
	{
		// Fetch next Subleq+ instruction (3 operands)
		a = vm_fetch(mem, pc);
		b = vm_fetch(mem, pc);
		c = vm_fetch(mem, pc);

		if (__builtin_expect(a == -1, 0))
		{
			// Read scan code from keyboard (positive = keydown, negative = keyup, 0 = none)
			cb->poll_io(ctx, 0);
			mem[b] = cb->kb_poll(ctx);
		}
		else if (__builtin_expect(b == -1, 0))
		{
			// Write character to serial console
			cb->console_putc(ctx, static_cast<char>(mem[a]));
		}
		else
		{
			// Standard Subleq operation
			if (__builtin_expect(a == 64, 0))
			{
				cb->update_clock(ctx, &mem[64]);
			}

			// Two's-complement 32-bit signed subtraction
			int32_t res = static_cast<int32_t>(
				static_cast<uint32_t>(mem[b]) - static_cast<uint32_t>(mem[a]));
			mem[b] = res;

			if (res <= 0)
			{
				pc = c;
			}

			// Exact timer interrupt & 30 FPS display update logic from eternal/vm/vm.c
			if (mem[0] && __builtin_expect(++timer > VM_TIMER_IRQ_INTERVAL, 0))
			{
				uint32_t now = cb->get_ticks_ms(ctx);
				if (now - last_render >= VM_DISPLAY_UPDATE_MS)
				{
					cb->render_fb(ctx, vm_fb);
					cb->poll_io(ctx, 1);
					last_render = now;
				}
				else
				{
					cb->poll_io(ctx, 0);
				}

				// Trigger VM timer interrupt
				mem[1] = pc * 4;
				pc = mem[0] / 4;
				timer = 0;
			}
			else if (__builtin_expect((++poll_counter & 0xFFFFU) == 0, 0))
			{
				// Keep UART RX FIFO drained & screen refreshed even while VM IRQs are masked
				cb->poll_io(ctx, 0);
				if ((poll_counter & 0xFFFFFU) == 0)
				{
					uint32_t now = cb->get_ticks_ms(ctx);
					if (now - last_render >= VM_DISPLAY_UPDATE_MS)
					{
						cb->render_fb(ctx, vm_fb);
						cb->poll_io(ctx, 1);
						last_render = now;
					}
				}
			}
		}
	}
	while (c);

	// Final framebuffer flush on halt
	cb->render_fb(ctx, vm_fb);
}
