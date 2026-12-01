// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef ERHAI_BOOT_SELECT_H
#define ERHAI_BOOT_SELECT_H

#include <stddef.h>
#include <stdint.h>

enum {
    SELECT_UBUNTU = 0,
    SELECT_MACOS = 1,
};

enum {
    SELECTOR_KEY_NONE = 0u,
    SELECTOR_KEY_POWER = 1u << 0,
    SELECTOR_KEY_VOL_UP = 1u << 1,
    SELECTOR_KEY_VOL_DOWN = 1u << 2,
};

enum {
    SELECTOR_DRAW_INIT = 0,
    SELECTOR_DRAW_CARDS = 1,
    SELECTOR_DRAW_TIMER = 2,
    SELECTOR_DRAW_BOOTING = 3,
};

struct selector_fb {
    uint64_t base;
    uint64_t size;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t swap_rb;
};

struct selector_fdt_info {
    int valid;
    int skip_menu;
    int have_fb;
    struct selector_fb fb;
};

struct selector_io {
    void *ctx;
    uint32_t (*rd32)(void *ctx, uint64_t addr);
    void (*wr32)(void *ctx, uint64_t addr, uint32_t val);
    uint64_t (*ticks)(void *ctx);
    void (*flush)(void *ctx, uint64_t addr, size_t size);
    uint64_t freq;
};

struct spmi_keys {
    uint16_t pon_apid;
    uint16_t gpio_apid;
    int have_pon;
    int have_gpio;
};

int consume_request(volatile uint8_t *zone, size_t size);
int selector_consume(void);

int selector_cpu_ok(void);
uint64_t selector_counter(void);
uint64_t selector_frequency(void);
void selector_flush(volatile uint8_t *base, size_t size);

int selector_parse_fdt(const void *fdt, size_t max_bytes, struct selector_fdt_info *out);

int spmi_keys_init(const struct selector_io *io, struct spmi_keys *out);
int spmi_keys_sample(const struct selector_io *io, const struct spmi_keys *keys, uint8_t *raw_out);

void selector_draw_ui(volatile uint32_t *pixels, const struct selector_fb *fb, int mode, int selected,
                      uint32_t rem_tenths, uint32_t total_tenths, uint32_t *dirty_y0, uint32_t *dirty_y1);

int selector_run_menu(const struct selector_io *io, const struct spmi_keys *keys, volatile uint32_t *fb_ptr,
                      const struct selector_fb *fb, uint32_t timeout_sec);

int selector_entry(const void *fdt);

#endif
