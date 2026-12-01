// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only SPMI v7 observer key sampling, arm-on-release debouncing, and interactive menu controller.
// Hardware reference: Linux sm8750.dtsi spmi@c400000, sm8750-erhai.dts gpio-keys / pmk8550_pon,
// and drivers/board/erhai/input/erhai-buttons.patch.
#include "Selector.h"

#ifndef SPMI_CORE_BASE
#define SPMI_CORE_BASE 0x0c400000ULL
#endif
#ifndef SPMI_CONFIG_BASE
#define SPMI_CONFIG_BASE 0x0c42d000ULL
#endif
#ifndef SPMI_OBSERVER_BASE
#define SPMI_OBSERVER_BASE 0x0c440000ULL
#endif
#ifndef PON_PPID
#define PON_PPID 0x013u
#endif
#ifndef PON_POWER_BIT
#define PON_POWER_BIT 0x80u
#endif
#ifndef PON_VOL_UP_BIT
#define PON_VOL_UP_BIT 0x40u
#endif
#ifndef PON_VOL_DOWN_BIT
#define PON_VOL_DOWN_BIT 0x00u
#endif
#ifndef GPIO_PPID
#define GPIO_PPID 0x18du
#endif
#ifndef GPIO_VOL_DOWN_BIT
#define GPIO_VOL_DOWN_BIT 0x01u
#endif
#ifndef GPIO_VOL_UP_BIT
#define GPIO_VOL_UP_BIT 0x00u
#endif

enum {
    SPMI_REG_RT_STS = 0x10u,
    SPMI_CMD_EXT_READL_1B = 1u << 27,
    SPMI_STATUS_DONE = 0x1u,
    SPMI_STATUS_ERRORS = 0xeu,
    SPMI_STATUS_DENIED = 0x4u,
    POLL_INTERVAL_MS = 10u,
    DEBOUNCE_SAMPLES = 3u,
};

static uint64_t us_to_ticks(uint64_t freq, uint64_t us)
{
    uint64_t ticks = (freq * us + 999999ULL) / 1000000ULL;
    return ticks ? ticks : 1ULL;
}

static void delay_ticks(const struct selector_io *io, uint64_t delta)
{
    uint64_t start = io->ticks(io->ctx);
    while (io->ticks(io->ctx) - start < delta) {
    }
}

int spmi_keys_init(const struct selector_io *io, struct spmi_keys *out)
{
    if (!io || !io->rd32 || !io->wr32 || !io->ticks || !out || io->freq < 1000000ULL) return 0;
    out->pon_apid = 0;
    out->gpio_apid = 0;
    out->have_pon = 0;
    out->have_gpio = 0;

    uint32_t ver = io->rd32(io->ctx, SPMI_CORE_BASE + 0x0000u);
    if ((ver >> 28) != 7u) return 0;

    uint32_t count = io->rd32(io->ctx, SPMI_CORE_BASE + 0x0004u) & 0x7ffu;
    if (count < 1u || count > 1024u) return 0;

    int pon_owner_zero = 0;
    int gpio_owner_zero = 0;
    for (uint32_t apid = 0; apid < count; ++apid) {
        uint32_t map = io->rd32(io->ctx, SPMI_CORE_BASE + 0x2000u + 4u * apid);
        if (map == 0) continue;
        uint32_t ppid = (map >> 8) & 0xfffu;
        uint32_t owner = io->rd32(io->ctx, SPMI_CONFIG_BASE + 4u * apid) & 0x7u;
        if (ppid == PON_PPID && (!out->have_pon || (!pon_owner_zero && owner == 0))) {
            out->pon_apid = (uint16_t)apid;
            out->have_pon = 1;
            pon_owner_zero = (owner == 0);
        }
        if (ppid == GPIO_PPID && (!out->have_gpio || (!gpio_owner_zero && owner == 0))) {
            out->gpio_apid = (uint16_t)apid;
            out->have_gpio = 1;
            gpio_owner_zero = (owner == 0);
        }
    }

    int need_pon = (PON_POWER_BIT | PON_VOL_UP_BIT | PON_VOL_DOWN_BIT) != 0u;
    int need_gpio = (GPIO_VOL_DOWN_BIT | GPIO_VOL_UP_BIT) != 0u;
    if (need_pon && !out->have_pon) return 0;
    if (need_gpio && !out->have_gpio) return 0;
    return 1;
}

static int spmi_read_byte(const struct selector_io *io, uint16_t apid, uint8_t reg, uint8_t *out)
{
    uint64_t ch = SPMI_OBSERVER_BASE + 0x20ULL * (uint64_t)apid;
    uint64_t wait_1000us = us_to_ticks(io->freq, 1000ULL);
    uint64_t drain_5000us = us_to_ticks(io->freq, 5000ULL);
    uint64_t retry_500us = us_to_ticks(io->freq, 500ULL);

    for (unsigned attempt = 0; attempt < 3u; ++attempt) {
        io->wr32(io->ctx, ch + 0x00u, SPMI_CMD_EXT_READL_1B | ((uint32_t)reg << 4));
        uint64_t start = io->ticks(io->ctx);
        int retry = 0;
        for (;;) {
            uint32_t st = io->rd32(io->ctx, ch + 0x08u);
            if ((st & SPMI_STATUS_ERRORS) != 0u) {
                if ((st & SPMI_STATUS_DENIED) != 0u) return 0;
                retry = 1;
                break;
            }
            if ((st & SPMI_STATUS_DONE) != 0u) {
                *out = (uint8_t)(io->rd32(io->ctx, ch + 0x18u) & 0xffu);
                return 1;
            }
            if (io->ticks(io->ctx) - start >= wait_1000us) {
                uint64_t drain_start = io->ticks(io->ctx);
                while (io->ticks(io->ctx) - drain_start < drain_5000us) {
                    uint32_t dst = io->rd32(io->ctx, ch + 0x08u);
                    if ((dst & (SPMI_STATUS_DONE | SPMI_STATUS_ERRORS)) != 0u) break;
                }
                retry = 1;
                break;
            }
        }
        if (!retry) return 0;
        if (attempt + 1u < 3u) delay_ticks(io, retry_500us);
    }
    return 0;
}

int spmi_keys_sample(const struct selector_io *io, const struct spmi_keys *keys, uint8_t *raw_out)
{
    if (!io || !keys || !raw_out) return 0;
    uint8_t pon = 0;
    uint8_t gpio = 0xffu;
    if (keys->have_pon && !spmi_read_byte(io, keys->pon_apid, SPMI_REG_RT_STS, &pon)) return 0;
    if (keys->have_gpio && !spmi_read_byte(io, keys->gpio_apid, SPMI_REG_RT_STS, &gpio)) return 0;

    uint8_t mask = 0;
    if (PON_POWER_BIT != 0u && (pon & PON_POWER_BIT) != 0u) mask |= SELECTOR_KEY_POWER;
    if ((PON_VOL_UP_BIT != 0u && (pon & PON_VOL_UP_BIT) != 0u) ||
        (GPIO_VOL_UP_BIT != 0u && (gpio & GPIO_VOL_UP_BIT) == 0u)) {
        mask |= SELECTOR_KEY_VOL_UP;
    }
    if ((PON_VOL_DOWN_BIT != 0u && (pon & PON_VOL_DOWN_BIT) != 0u) ||
        (GPIO_VOL_DOWN_BIT != 0u && (gpio & GPIO_VOL_DOWN_BIT) == 0u)) {
        mask |= SELECTOR_KEY_VOL_DOWN;
    }
    *raw_out = mask;
    return 1;
}

struct single_key_filter {
    uint8_t stable;
    uint8_t armed;
    uint8_t streak;
    uint8_t initialized;
};

static void key_filter_init(struct single_key_filter *f)
{
    f->stable = 0;
    f->armed = 0;
    f->streak = 0;
    f->initialized = 0;
}

// Returns +1 on an armed press edge, -1 on an armed release edge, 0 otherwise.
static int key_filter_step(struct single_key_filter *f, uint8_t raw_down)
{
    if (!f->initialized) {
        f->initialized = 1;
        f->stable = raw_down;
        f->armed = raw_down ? 0u : 1u;
        f->streak = 0;
        return 0;
    }
    if (raw_down == f->stable) {
        f->streak = 0;
        return 0;
    }
    if (++f->streak < DEBOUNCE_SAMPLES) return 0;
    f->streak = 0;
    f->stable = raw_down;
    if (!raw_down) {
        if (!f->armed) {
            f->armed = 1u;
            return 0;
        }
        return -1;
    }
    return f->armed ? 1 : 0;
}

static void flush_dirty(const struct selector_io *io, const struct selector_fb *fb, uint32_t y0, uint32_t y1)
{
    if (!io->flush || y1 <= y0 || y0 >= fb->height) return;
    if (y1 > fb->height) y1 = fb->height;
    uint64_t off = (uint64_t)y0 * (uint64_t)fb->stride;
    size_t bytes = (size_t)((uint64_t)(y1 - y0) * (uint64_t)fb->stride);
    io->flush(io->ctx, fb->base + off, bytes);
}

int selector_run_menu(const struct selector_io *io, const struct spmi_keys *keys, volatile uint32_t *fb_ptr,
                      const struct selector_fb *fb, uint32_t timeout_sec)
{
    if (!io || !keys || !fb_ptr || !fb || timeout_sec == 0u) return SELECT_UBUNTU;

    int selected = SELECT_UBUNTU;
    uint32_t total_tenths = timeout_sec * 10u;
    uint32_t shown_tenths = total_tenths;
    uint32_t y0 = 0, y1 = 0;

    // Clean any stale cache lines over the scanout region before and after painting the initial frame.
    flush_dirty(io, fb, 0u, fb->height);
    selector_draw_ui(fb_ptr, fb, SELECTOR_DRAW_INIT, selected, shown_tenths, total_tenths, &y0, &y1);
    flush_dirty(io, fb, y0, y1);

    struct single_key_filter pwr, vup, vdn;
    key_filter_init(&pwr);
    key_filter_init(&vup);
    key_filter_init(&vdn);

    uint8_t first_raw = 0;
    if (!spmi_keys_sample(io, keys, &first_raw)) first_raw = 0;
    (void)key_filter_step(&pwr, (first_raw & SELECTOR_KEY_POWER) ? 1u : 0u);
    (void)key_filter_step(&vup, (first_raw & SELECTOR_KEY_VOL_UP) ? 1u : 0u);
    (void)key_filter_step(&vdn, (first_raw & SELECTOR_KEY_VOL_DOWN) ? 1u : 0u);

    uint64_t poll_ticks = us_to_ticks(io->freq, (uint64_t)POLL_INTERVAL_MS * 1000ULL);
    uint64_t timeout_ticks = io->freq * (uint64_t)timeout_sec;
    uint64_t tenth_ticks = io->freq / 10ULL;
    if (tenth_ticks == 0) tenth_ticks = 1ULL;

    uint64_t now = io->ticks(io->ctx);
    uint64_t deadline = now + timeout_ticks;
    uint64_t next_poll = now + poll_ticks;
    int power_pending = 0;
    int chord_tainted = 0;

    for (;;) {
        now = io->ticks(io->ctx);
        if (!power_pending && (int64_t)(deadline - now) <= 0) break;

        uint64_t rem_ticks = (deadline > now) ? (deadline - now) : 0ULL;
        uint32_t rem_tenths = (uint32_t)((rem_ticks + tenth_ticks - 1ULL) / tenth_ticks);
        if (rem_tenths > total_tenths) rem_tenths = total_tenths;
        if (rem_tenths != shown_tenths) {
            shown_tenths = rem_tenths;
            selector_draw_ui(fb_ptr, fb, SELECTOR_DRAW_TIMER, selected, shown_tenths, total_tenths, &y0, &y1);
            flush_dirty(io, fb, y0, y1);
        }

        while ((int64_t)(next_poll - io->ticks(io->ctx)) > 0) {
        }
        now = io->ticks(io->ctx);
        next_poll = now + poll_ticks;

        uint8_t raw = 0;
        if (!spmi_keys_sample(io, keys, &raw)) raw = 0;

        int ep = key_filter_step(&pwr, (raw & SELECTOR_KEY_POWER) ? 1u : 0u);
        int eu = key_filter_step(&vup, (raw & SELECTOR_KEY_VOL_UP) ? 1u : 0u);
        int ed = key_filter_step(&vdn, (raw & SELECTOR_KEY_VOL_DOWN) ? 1u : 0u);

        unsigned held_count = (unsigned)pwr.stable + (unsigned)vup.stable + (unsigned)vdn.stable;
        if (held_count > 1u) {
            chord_tainted = 1;
            power_pending = 0;
        } else if (held_count == 0u && ep == 0 && eu == 0 && ed == 0) {
            chord_tainted = 0;
        }

        if (!chord_tainted) {
            if ((eu == 1 || ed == 1) && !(eu == 1 && ed == 1) && !pwr.stable) {
                selected ^= 1;
                deadline = now + timeout_ticks;
                shown_tenths = total_tenths;
                selector_draw_ui(fb_ptr, fb, SELECTOR_DRAW_CARDS, selected, shown_tenths, total_tenths, &y0, &y1);
                flush_dirty(io, fb, y0, y1);
            } else if (ep == 1 && !vup.stable && !vdn.stable) {
                power_pending = 1;
            } else if (ep == -1 && power_pending) {
                power_pending = 0;
                break;
            }
        } else if (ep == -1) {
            power_pending = 0;
            if (held_count == 0u) chord_tainted = 0;
        }
    }

    selector_draw_ui(fb_ptr, fb, SELECTOR_DRAW_BOOTING, selected, 0u, total_tenths, &y0, &y1);
    flush_dirty(io, fb, y0, y1);
    return selected;
}
