// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded read-only Flattened Device Tree parser for the early EL1 (MMU-off) boot selector.
// All multi-byte reads are byte-assembled to avoid unaligned Device-nGnRnE accesses.
#include "Selector.h"

#ifndef BOARD_COMPATIBLE
#define BOARD_COMPATIBLE "oneplus,erhai"
#endif
#ifndef KERNEL_LOAD
#define KERNEL_LOAD 0xa8000000ULL
#endif
#ifndef INITRD_TOP
#define INITRD_TOP 0xb7fff000ULL
#endif
#ifndef PANEL_FB_BASE
#define PANEL_FB_BASE 0xfc800000ULL
#endif
#ifndef PANEL_FB_SIZE
#define PANEL_FB_SIZE 0x2b00000ULL
#endif
#ifndef PANEL_WIDTH
#define PANEL_WIDTH 3392u
#endif
#ifndef PANEL_HEIGHT
#define PANEL_HEIGHT 2400u
#endif
#ifndef PANEL_STRIDE
#define PANEL_STRIDE 13568u
#endif

enum {
    FDT_MAGIC = 0xd00dfeedu,
    FDT_BEGIN_NODE = 1u,
    FDT_END_NODE = 2u,
    FDT_PROP = 3u,
    FDT_NOP = 4u,
    FDT_END = 9u,
    MAX_DEPTH = 32,
    MAX_MEM_RANGES = 24,
    MAX_RSV_REGIONS = 32,
};

struct mem_range {
    uint64_t base;
    uint64_t size;
};

struct rsv_region {
    uint32_t phandle;
    uint64_t base;
    uint64_t size;
};

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t read_cells(const uint8_t *p, uint32_t cells)
{
    if (cells == 1u) return (uint64_t)be32(p);
    if (cells == 2u) return ((uint64_t)be32(p) << 32) | (uint64_t)be32(p + 4);
    return 0;
}

static int str_eq(const char *a, const char *b)
{
    unsigned i = 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        ++i;
    }
    return a[i] == b[i];
}

static int str_starts(const char *s, const char *prefix)
{
    unsigned i = 0;
    while (prefix[i]) {
        if (s[i] != prefix[i]) return 0;
        ++i;
    }
    return 1;
}

static size_t bounded_strlen(const char *s, size_t limit)
{
    size_t i = 0;
    while (i < limit && s[i] != '\0') ++i;
    return i;
}

static int prop_name_at(const uint8_t *strings, uint32_t strings_len, uint32_t nameoff, const char **out)
{
    if (nameoff >= strings_len) return 0;
    const char *s = (const char *)(strings + nameoff);
    size_t rem = strings_len - nameoff;
    if (bounded_strlen(s, rem) == rem) return 0;
    *out = s;
    return 1;
}

static int stringlist_has(const uint8_t *val, uint32_t len, const char *needle)
{
    if (len == 0 || val[len - 1] != 0) return 0;
    uint32_t pos = 0;
    while (pos < len) {
        const char *entry = (const char *)(val + pos);
        if (str_eq(entry, needle)) return 1;
        while (pos < len && val[pos] != 0) ++pos;
        ++pos;
    }
    return 0;
}

static int status_enabled(const uint8_t *val, uint32_t len)
{
    if (len == 0) return 1;
    if (val[len - 1] != 0) return 0;
    const char *s = (const char *)val;
    return s[0] == '\0' || str_eq(s, "okay") || str_eq(s, "ok");
}

static int bootargs_should_skip(const uint8_t *val, uint32_t len)
{
    // Off-mode charging, recovery, and the RAM installer must boot straight into Linux unattended.
    static const char skip_list[] =
        "oplusboot.mode=charger\0"
        "oplusboot.mode=recovery\0"
        "androidboot.mode=charger\0"
        "androidboot.mode=recovery\0"
        "bootmonitor.bootmode=poweroff_cg\0"
        "bootmonitor.bootmode=recovery\0"
        "erhai.installer=1\0";

    uint32_t n = len;
    while (n > 0 && val[n - 1] == 0) --n;
    uint32_t i = 0;
    while (i < n) {
        while (i < n && (val[i] == ' ' || val[i] == '\t' || val[i] == '\n' || val[i] == '\r')) ++i;
        uint32_t start = i;
        while (i < n && val[i] != ' ' && val[i] != '\t' && val[i] != '\n' && val[i] != '\r' && val[i] != 0) ++i;
        uint32_t tok_len = i - start;
        if (tok_len > 0) {
            const char *pat = skip_list;
            while (*pat != '\0') {
                uint32_t plen = 0;
                while (pat[plen] != '\0') ++plen;
                if (plen == tok_len) {
                    uint32_t k = 0;
                    while (k < plen && (uint8_t)pat[k] == val[start + k]) ++k;
                    if (k == plen) return 1;
                }
                pat += plen + 1;
            }
        }
    }
    return 0;
}

static int ranges_overlap(uint64_t a_base, uint64_t a_size, uint64_t b_base, uint64_t b_size)
{
    if (a_size == 0 || b_size == 0) return 0;
    uint64_t a_end = a_base + a_size;
    uint64_t b_end = b_base + b_size;
    if (a_end < a_base || b_end < b_base) return 1;
    return a_base < b_end && b_base < a_end;
}

static int fb_geometry_valid(const struct selector_fb *fb, const struct mem_range *mem, unsigned mem_count,
                             int check_mem_exclusion)
{
    if (fb->base == 0 || fb->size == 0) return 0;
    if ((fb->base & 3u) != 0 || (fb->stride & 3u) != 0) return 0;
    if (fb->width < 640u || fb->width > 8192u || fb->height < 480u || fb->height > 8192u) return 0;
    if (fb->stride < fb->width * 4u) return 0;
    uint64_t active_bytes = (uint64_t)fb->stride * (uint64_t)fb->height;
    if (active_bytes > fb->size) return 0;
    if (fb->base + fb->size < fb->base) return 0;
    if (KERNEL_LOAD < INITRD_TOP &&
        ranges_overlap(fb->base, fb->size, KERNEL_LOAD, INITRD_TOP - KERNEL_LOAD)) {
        return 0;
    }
    if (check_mem_exclusion) {
        for (unsigned i = 0; i < mem_count; ++i) {
            if (ranges_overlap(fb->base, fb->size, mem[i].base, mem[i].size)) return 0;
        }
    }
    return 1;
}

static void zero_info(struct selector_fdt_info *out)
{
    out->valid = 0;
    out->skip_menu = 0;
    out->have_fb = 0;
    out->fb.base = 0;
    out->fb.size = 0;
    out->fb.width = 0;
    out->fb.height = 0;
    out->fb.stride = 0;
    out->fb.swap_rb = 0;
}

int selector_parse_fdt(const void *fdt, size_t max_bytes, struct selector_fdt_info *out)
{
    if (!out) return 0;
    zero_info(out);
    if (!fdt || ((uintptr_t)fdt & 3u) != 0 || max_bytes < 40u) return 0;

    const uint8_t *blob = (const uint8_t *)fdt;
    if (be32(blob + 0) != FDT_MAGIC) return 0;
    uint32_t totalsize = be32(blob + 4);
    uint32_t off_struct = be32(blob + 8);
    uint32_t off_strings = be32(blob + 12);
    uint32_t off_rsvmap = be32(blob + 16);
    uint32_t version = be32(blob + 20);
    uint32_t last_comp = be32(blob + 24);
    uint32_t size_strings = be32(blob + 32);
    uint32_t size_struct = be32(blob + 36);

    if (version < 16u || last_comp > 17u) return 0;
    if (totalsize < 40u || totalsize > max_bytes) return 0;
    if ((off_struct & 3u) != 0 || (size_struct & 3u) != 0 || size_struct < 4u) return 0;
    if (off_struct > totalsize || size_struct > totalsize - off_struct) return 0;
    if (off_strings > totalsize || size_strings > totalsize - off_strings) return 0;
    if (off_rsvmap >= totalsize || (off_rsvmap & 7u) != 0) return 0;
    if (ranges_overlap(off_struct, size_struct, off_strings, size_strings)) return 0;

    const uint8_t *dt_struct = blob + off_struct;
    const uint8_t *dt_strings = blob + off_strings;

    uint32_t addr_cells[MAX_DEPTH];
    uint32_t size_cells[MAX_DEPTH];
    uint8_t node_kind[MAX_DEPTH];
    enum {
        NODE_OTHER = 0,
        NODE_ROOT = 1,
        NODE_CHOSEN = 2,
        NODE_MEMORY = 3,
        NODE_RESERVED_ROOT = 4,
        NODE_RESERVED_CHILD = 5,
    };

    struct mem_range mem_ranges[MAX_MEM_RANGES];
    unsigned mem_count = 0;

    struct rsv_region rsv_regions[MAX_RSV_REGIONS];
    unsigned rsv_count = 0;

    int board_match = 0;
    int have_splash = 0;
    uint64_t splash_base = 0;
    uint64_t splash_size = 0;

    // Candidate simple-framebuffer properties for the best valid node seen.
    int have_simplefb = 0;
    struct selector_fb best_simplefb;
    best_simplefb.base = 0;
    best_simplefb.size = 0;
    best_simplefb.width = 0;
    best_simplefb.height = 0;
    best_simplefb.stride = 0;
    best_simplefb.swap_rb = 0;
    uint32_t best_simplefb_mem_phandle = 0;

    // Per-node scratch while inside a node.
    int cur_is_simplefb = 0;
    int cur_status_ok = 1;
    int cur_is_mem_type = 0;
    int cur_is_splash_name = 0;
    uint32_t cur_phandle = 0;
    uint32_t cur_mem_region_phandle = 0;
    const uint8_t *cur_reg = NULL;
    uint32_t cur_reg_len = 0;
    uint32_t cur_width = 0, cur_height = 0, cur_stride = 0;
    int cur_format_ok = 0;
    uint32_t cur_swap_rb = 0;

    int depth = -1;
    int saw_root = 0;
    int saw_end = 0;
    uint32_t pos = 0;

    while (pos + 4u <= size_struct) {
        uint32_t tag = be32(dt_struct + pos);
        pos += 4u;

        if (tag == FDT_NOP) {
            continue;
        }
        if (tag == FDT_BEGIN_NODE) {
            if (depth + 1 >= (int)MAX_DEPTH) return 0;
            const char *name = (const char *)(dt_struct + pos);
            size_t rem = size_struct - pos;
            size_t nlen = bounded_strlen(name, rem);
            if (nlen == rem) return 0;
            pos += (uint32_t)((nlen + 4u) & ~3u);

            ++depth;
            addr_cells[depth] = 2u;
            size_cells[depth] = (depth == 0) ? 2u : 1u;

            if (depth == 0) {
                if (name[0] != '\0') return 0;
                node_kind[depth] = NODE_ROOT;
                saw_root = 1;
            } else if (depth == 1) {
                if (str_eq(name, "chosen") || str_starts(name, "chosen@")) {
                    node_kind[depth] = NODE_CHOSEN;
                } else if (str_eq(name, "memory") || str_starts(name, "memory@")) {
                    node_kind[depth] = NODE_MEMORY;
                } else if (str_eq(name, "reserved-memory")) {
                    node_kind[depth] = NODE_RESERVED_ROOT;
                } else {
                    node_kind[depth] = NODE_OTHER;
                }
            } else if (depth == 2 && node_kind[1] == NODE_RESERVED_ROOT) {
                node_kind[depth] = NODE_RESERVED_CHILD;
            } else {
                node_kind[depth] = NODE_OTHER;
            }

            cur_is_simplefb = 0;
            cur_status_ok = 1;
            cur_is_mem_type = (node_kind[depth] == NODE_MEMORY);
            cur_is_splash_name = (node_kind[depth] == NODE_RESERVED_CHILD) &&
                                 (str_eq(name, "splash_region") || str_starts(name, "splash_region@") ||
                                  str_eq(name, "framebuffer") || str_starts(name, "framebuffer@"));
            cur_phandle = 0;
            cur_mem_region_phandle = 0;
            cur_reg = NULL;
            cur_reg_len = 0;
            cur_width = 0;
            cur_height = 0;
            cur_stride = 0;
            cur_format_ok = 0;
            cur_swap_rb = 0;
            continue;
        }
        if (tag == FDT_PROP) {
            if (depth < 0 || pos + 8u > size_struct) return 0;
            uint32_t plen = be32(dt_struct + pos);
            uint32_t nameoff = be32(dt_struct + pos + 4u);
            pos += 8u;
            if (plen > size_struct - pos) return 0;
            const uint8_t *val = dt_struct + pos;
            pos += (plen + 3u) & ~3u;

            const char *pname = NULL;
            if (!prop_name_at(dt_strings, size_strings, nameoff, &pname)) return 0;

            if (str_eq(pname, "#address-cells") && plen == 4u) {
                uint32_t c = be32(val);
                if (c >= 1u && c <= 2u) addr_cells[depth] = c;
            } else if (str_eq(pname, "#size-cells") && plen == 4u) {
                uint32_t c = be32(val);
                if (c <= 2u) size_cells[depth] = c;
            } else if (str_eq(pname, "status")) {
                cur_status_ok = status_enabled(val, plen);
            } else if ((str_eq(pname, "phandle") || str_eq(pname, "linux,phandle")) && plen == 4u) {
                cur_phandle = be32(val);
            } else if (str_eq(pname, "reg")) {
                cur_reg = val;
                cur_reg_len = plen;
            } else if (str_eq(pname, "device_type") && depth == 1 && stringlist_has(val, plen, "memory")) {
                cur_is_mem_type = 1;
            } else if (depth == 0 && str_eq(pname, "compatible")) {
                if (stringlist_has(val, plen, BOARD_COMPATIBLE)) board_match = 1;
            } else if (node_kind[depth] == NODE_CHOSEN && str_eq(pname, "bootargs")) {
                if (bootargs_should_skip(val, plen)) out->skip_menu = 1;
            } else if (str_eq(pname, "compatible") && stringlist_has(val, plen, "simple-framebuffer")) {
                cur_is_simplefb = 1;
            } else if (str_eq(pname, "memory-region") && plen >= 4u) {
                cur_mem_region_phandle = be32(val);
            } else if (str_eq(pname, "width") && plen == 4u) {
                cur_width = be32(val);
            } else if (str_eq(pname, "height") && plen == 4u) {
                cur_height = be32(val);
            } else if (str_eq(pname, "stride") && plen == 4u) {
                cur_stride = be32(val);
            } else if (str_eq(pname, "format") && plen > 0u && val[plen - 1u] == 0) {
                const char *fmt = (const char *)val;
                if (str_eq(fmt, "x8r8g8b8") || str_eq(fmt, "a8r8g8b8")) {
                    cur_format_ok = 1;
                    cur_swap_rb = 0;
                } else if (str_eq(fmt, "x8b8g8r8") || str_eq(fmt, "a8b8g8r8")) {
                    cur_format_ok = 1;
                    cur_swap_rb = 1;
                }
            }
            continue;
        }
        if (tag == FDT_END_NODE) {
            if (depth < 0) return 0;
            uint32_t pa = (depth > 0) ? addr_cells[depth - 1] : 2u;
            uint32_t ps = (depth > 0) ? size_cells[depth - 1] : 2u;
            uint32_t entry_bytes = (pa + ps) * 4u;

            if (cur_status_ok && cur_reg && ps >= 1u && entry_bytes > 0u) {
                if (depth == 1 && cur_is_mem_type) {
                    for (uint32_t off = 0; off + entry_bytes <= cur_reg_len && mem_count < MAX_MEM_RANGES;
                         off += entry_bytes) {
                        uint64_t b = read_cells(cur_reg + off, pa);
                        uint64_t s = read_cells(cur_reg + off + pa * 4u, ps);
                        if (s != 0) {
                            mem_ranges[mem_count].base = b;
                            mem_ranges[mem_count].size = s;
                            ++mem_count;
                        }
                    }
                } else if (node_kind[depth] == NODE_RESERVED_CHILD && cur_reg_len >= entry_bytes) {
                    uint64_t b = read_cells(cur_reg, pa);
                    uint64_t s = read_cells(cur_reg + pa * 4u, ps);
                    if (cur_phandle != 0 && s != 0 && rsv_count < MAX_RSV_REGIONS) {
                        rsv_regions[rsv_count].phandle = cur_phandle;
                        rsv_regions[rsv_count].base = b;
                        rsv_regions[rsv_count].size = s;
                        ++rsv_count;
                    }
                    if (cur_is_splash_name && s != 0 && !have_splash) {
                        have_splash = 1;
                        splash_base = b;
                        splash_size = s;
                    }
                }
            }

            if (cur_is_simplefb && cur_status_ok && cur_format_ok && !have_simplefb) {
                uint64_t b = 0, s = 0;
                if (cur_reg && ps >= 1u && entry_bytes > 0u && cur_reg_len >= entry_bytes) {
                    b = read_cells(cur_reg, pa);
                    s = read_cells(cur_reg + pa * 4u, ps);
                }
                if ((b != 0 && s != 0) || cur_mem_region_phandle != 0) {
                    have_simplefb = 1;
                    best_simplefb.base = b;
                    best_simplefb.size = s;
                    best_simplefb.width = cur_width;
                    best_simplefb.height = cur_height;
                    best_simplefb.stride = cur_stride ? cur_stride : cur_width * 4u;
                    best_simplefb.swap_rb = cur_swap_rb;
                    best_simplefb_mem_phandle = cur_mem_region_phandle;
                }
            }

            cur_is_simplefb = 0;
            cur_status_ok = 1;
            cur_is_mem_type = 0;
            cur_is_splash_name = 0;
            cur_phandle = 0;
            cur_mem_region_phandle = 0;
            cur_reg = NULL;
            cur_reg_len = 0;
            --depth;
            continue;
        }
        if (tag == FDT_END) {
            if (depth != -1 || !saw_root) return 0;
            saw_end = 1;
            break;
        }
        return 0;
    }

    if (!saw_end) return 0;
    out->valid = 1;

    if (have_simplefb) {
        if (best_simplefb.base == 0 && best_simplefb_mem_phandle != 0) {
            for (unsigned i = 0; i < rsv_count; ++i) {
                if (rsv_regions[i].phandle == best_simplefb_mem_phandle) {
                    best_simplefb.base = rsv_regions[i].base;
                    best_simplefb.size = rsv_regions[i].size;
                    break;
                }
            }
        }
        if (fb_geometry_valid(&best_simplefb, mem_ranges, mem_count, 0)) {
            out->have_fb = 1;
            out->fb = best_simplefb;
            return 1;
        }
    }

    if (have_splash) {
        struct selector_fb fb;
        fb.base = splash_base;
        fb.size = splash_size;
        fb.width = PANEL_WIDTH;
        fb.height = PANEL_HEIGHT;
        fb.stride = PANEL_STRIDE;
        fb.swap_rb = 0;
        if (fb_geometry_valid(&fb, mem_ranges, mem_count, 1)) {
            out->have_fb = 1;
            out->fb = fb;
            return 1;
        }
    }

    if (board_match) {
        struct selector_fb fb;
        fb.base = PANEL_FB_BASE;
        fb.size = PANEL_FB_SIZE;
        fb.width = PANEL_WIDTH;
        fb.height = PANEL_HEIGHT;
        fb.stride = PANEL_STRIDE;
        fb.swap_rb = 0;
        if (fb_geometry_valid(&fb, mem_ranges, mem_count, 1)) {
            out->have_fb = 1;
            out->fb = fb;
            return 1;
        }
    }

    return 1;
}
