// SPDX-License-Identifier: BSD-2-Clause-Patent
// Top-level coexistence boot decision: immediate one-time pmsg consumption, then interactive boot menu.
#include "Selector.h"

#ifndef DTB_WINDOW
#define DTB_WINDOW 0x201000u
#endif
#ifndef TIMEOUT_SECONDS
#define TIMEOUT_SECONDS 5u
#endif

#ifdef SELECTOR_FREESTANDING
// Strict byte-wise freestanding helpers so -O2 struct copies/clears never emit unaligned wide stores
// while SCTLR_EL1.M == 0 (Device-nGnRnE) and never leave undefined libc symbols.
__attribute__((visibility("hidden"))) void *memcpy(void *dst, const void *src, size_t n)
{
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

__attribute__((visibility("hidden"))) void *memset(void *dst, int c, size_t n)
{
    volatile uint8_t *d = (volatile uint8_t *)dst;
    uint8_t v = (uint8_t)c;
    for (size_t i = 0; i < n; ++i) d[i] = v;
    return dst;
}
#endif

static uint32_t hw_rd32(void *ctx, uint64_t addr)
{
    (void)ctx;
    return *(const volatile uint32_t *)(uintptr_t)addr;
}

static void hw_wr32(void *ctx, uint64_t addr, uint32_t val)
{
    (void)ctx;
    *(volatile uint32_t *)(uintptr_t)addr = val;
#ifdef __aarch64__
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

static uint64_t hw_ticks(void *ctx)
{
    (void)ctx;
    return selector_counter();
}

static void hw_flush(void *ctx, uint64_t addr, size_t size)
{
    (void)ctx;
    selector_flush((volatile uint8_t *)(uintptr_t)addr, size);
}

int selector_entry(const void *fdt)
{
    // One-time Ubuntu -> macOS switch requests bypass the menu with zero delay.
    if (selector_consume()) return SELECT_MACOS;

    if (TIMEOUT_SECONDS == 0u || !selector_cpu_ok()) return SELECT_UBUNTU;

    uint64_t freq = selector_frequency();
    if (freq < 1000000ULL || freq > 2000000000ULL) return SELECT_UBUNTU;

    struct selector_fdt_info info;
    if (!selector_parse_fdt(fdt, DTB_WINDOW, &info) || !info.valid || info.skip_menu || !info.have_fb) {
        return SELECT_UBUNTU;
    }

    struct selector_io io;
    io.ctx = NULL;
    io.rd32 = hw_rd32;
    io.wr32 = hw_wr32;
    io.ticks = hw_ticks;
    io.flush = hw_flush;
    io.freq = freq;

    struct spmi_keys keys;
    uint8_t initial_raw = 0;
    if (!spmi_keys_init(&io, &keys) || !spmi_keys_sample(&io, &keys, &initial_raw)) {
        return SELECT_UBUNTU;
    }

    volatile uint32_t *fb_ptr = (volatile uint32_t *)(uintptr_t)info.fb.base;
    return selector_run_menu(&io, &keys, fb_ptr, &info.fb, TIMEOUT_SECONDS);
}
