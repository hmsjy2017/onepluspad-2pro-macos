/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Scalar and notification formats from qcom_battmgr.c and erhai_pps.c,
 * linux-sm8750 658c139dd9f3. The dispatcher also checks the channel epoch
 * and charger service generation. */
#pragma once
#include "BatteryBattmgr.h"
#include "BatteryText.h"

#ifdef __cplusplus
extern "C" {
#endif

/* OPLUS battery (0x30/0x31) and USB (0x32/0x33) property IDs on Erhai. */
enum {
    ERHAI_BATT_CHG_CTRL_MAX = 11u,
    ERHAI_BATT_SET_PDO = 25u,
    ERHAI_BATT_SET_QC = 26u,
    ERHAI_BATT_AUTH = 30u,
    ERHAI_BATT_HMAC = 40u,
    ERHAI_BATT_FASTCHG_ALLOW = 46u,
    ERHAI_USB_PPS_VOLT = 34u,
    ERHAI_USB_PPS_CURR = 35u,
    ERHAI_USB_PPS_MAX_CURR = 36u,
    ERHAI_USB_PPS_MOS_CTRL = 39u,
    ERHAI_USB_PPS_CP_INIT = 40u,
    ERHAI_USB_PPS_ENABLE = 49u,
    ERHAI_USB_RERUN_AICL = 67u,
};

#define ERHAI_ICL_UNSUSPEND 0xffffffffu
#define ERHAI_USB_REAL_HVDCP 4u
#define ERHAI_USB_REAL_QC2 5u
#define ERHAI_USB_REAL_QC3 6u
#define ERHAI_USB_REAL_PPS 8u

static inline void erhai_battery_init(PbmState *state)
{
    pagani_bm_init(state);
    state->layout = PbmLayoutOplus;
}

static inline int erhai_battery_receive(PbmState *state, const uint8_t *data, uint32_t length)
{
    if (data && length >= 12 && pbat_le32(data) == PBM_OWNER) {
        uint32_t op = pbat_le32(data + 8), type = pbat_le32(data + 4);
        if (op == PBM_OP_SET_NOTIFY && (type == PBM_TYPE_REQUEST || type == PBM_TYPE_NOTIFY)) {
            /* This acknowledgment carries no scalar payload in the board kernel ABI. */
            return pagani_bm_receive(state, data, length);
        }
        if (op == PBM_OP_NOTIFY && type == PBM_TYPE_NOTIFY && length == 16)
            return pagani_bm_receive(state, data, length);
        if (type == PBM_TYPE_REQUEST && length == PBM_REQUEST_BYTES) {
            if (op == PBM_OP_BATTERY_GET || op == PBM_OP_USB_GET)
                return pagani_bm_receive(state, data, length);
            if ((op == PBM_OP_BATTERY_SET || op == PBM_OP_USB_SET) &&
                state->set_in_flight && pbat_le32(data + 12) == state->flight.property)
                return pagani_bm_receive(state, data, length);
        }
    }
    ++state->ignored;
    return PbmIgnored;
}

/* OPLUS READ_PDOS. The first two words are PPS imax/vmax, followed by raw
 * source objects in wire order. The advertised list alone is never a contract. */
#define ERHAI_READ_PDOS 0x10004u
static inline unsigned erhai_source_pdos(const uint8_t *bytes, unsigned len, uint32_t out[7])
{
    if (len != 528 || pbat_le32(bytes) != PBM_OWNER || pbat_le32(bytes+4) != PBM_TYPE_REQUEST ||
        pbat_le32(bytes+8) != ERHAI_READ_PDOS) return 0;
    unsigned size = pbat_le32(bytes + 524);
    if (size < 12 || size > 512 || (size & 3)) return 0;
    unsigned count = size / 4 - 2;
    if (count > 7) count = 7;
    uint32_t first = pbat_le32(bytes + 20);
    if ((first >> 30) || ((first >> 10) & 1023) != 100 || !(first & 1023)) return 0;
    for (unsigned i = 0; i < count; i++) out[i] = pbat_le32(bytes + 20 + 4*i);
    return count;
}

/* Select the highest-current USB PD 3.0 SPR PPS APDO covering [min_mv, max_mv].
 * Returns maximum current in mA (capped at 5000 mA), or 0 when none qualifies. */
static inline uint32_t erhai_pps_apdo(const uint32_t *pdos, unsigned count,
                                      uint32_t min_mv, uint32_t max_mv, uint32_t *selected)
{
    uint32_t best_ma = 0, best_pdo = 0;
    if (selected) *selected = 0;
    if (!pdos || !count || count > 7 || min_mv > max_mv) return 0;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t pdo = pdos[i];
        if ((pdo >> 30) != 3u || ((pdo >> 28) & 3u) != 0u) continue;
        uint32_t lo_mv = ((pdo >> 8) & 0xffu) * 100u;
        uint32_t hi_mv = ((pdo >> 17) & 0xffu) * 100u;
        uint32_t ma = (pdo & 0x7fu) * 50u;
        if (lo_mv < 3000u || hi_mv > 21000u || lo_mv > hi_mv || !ma) continue;
        if (lo_mv <= min_mv && hi_mv >= max_mv && ma > best_ma) {
            best_ma = ma;
            best_pdo = pdo;
        }
    }
    if (best_ma > 5000u) best_ma = 5000u;
    if (selected && best_ma) *selected = best_pdo;
    return best_ma;
}

/* Auxiliary OPLUS qualification and PPS scalar reader, serialized by the caller
 * whenever pagani_bm_busy() is false so the pinned PbmState ABI stays intact. */
enum {
    ErhaiExtFccMax = 0,
    ErhaiExtAuth = 1,
    ErhaiExtHmac = 2,
    ErhaiExtPpsMaxMa = 3,
    ErhaiExtFields = 4,
};

typedef struct {
    int32_t value[ErhaiExtFields];
    uint32_t valid;
    uint8_t cursor, in_flight, wanted;
} ErhaiExtProps;

static inline void erhai_ext_init(ErhaiExtProps *e)
{
    pbat_zero(e, sizeof(*e));
    e->cursor = ErhaiExtFields;
}

static inline int erhai_ext_has(const ErhaiExtProps *e, unsigned field)
{
    return field < ErhaiExtFields && ((e->valid >> field) & 1u);
}

static inline void erhai_ext_refresh(ErhaiExtProps *e)
{
    if (e->cursor < ErhaiExtFields) { e->wanted = 1; return; }
    e->cursor = 0;
    e->in_flight = 0;
}

static inline void erhai_ext_spec(unsigned field, uint32_t *op, uint32_t *prop)
{
    switch (field) {
    case ErhaiExtFccMax: *op = PBM_OP_BATTERY_GET; *prop = ERHAI_BATT_CHG_CTRL_MAX; break;
    case ErhaiExtAuth: *op = PBM_OP_BATTERY_GET; *prop = ERHAI_BATT_AUTH; break;
    case ErhaiExtHmac: *op = PBM_OP_BATTERY_GET; *prop = ERHAI_BATT_HMAC; break;
    default: *op = PBM_OP_USB_GET; *prop = ERHAI_USB_PPS_MAX_CURR; break;
    }
}

static inline uint32_t erhai_ext_next(ErhaiExtProps *e, uint8_t out[PBM_REQUEST_BYTES])
{
    uint32_t op = 0, prop = 0;
    if (e->in_flight || e->cursor >= ErhaiExtFields) return 0;
    erhai_ext_spec(e->cursor, &op, &prop);
    pbat_put32(out, PBM_OWNER);
    pbat_put32(out + 4, PBM_TYPE_REQUEST);
    pbat_put32(out + 8, op);
    pbat_put32(out + 12, 0);
    pbat_put32(out + 16, prop);
    pbat_put32(out + 20, 0);
    e->in_flight = 1;
    return PBM_REQUEST_BYTES;
}

static inline void erhai_ext_step(ErhaiExtProps *e)
{
    e->in_flight = 0;
    if (++e->cursor >= ErhaiExtFields && e->wanted) {
        e->wanted = 0;
        e->cursor = 0;
    }
}

static inline void erhai_ext_timeout(ErhaiExtProps *e)
{
    if (!e->in_flight || e->cursor >= ErhaiExtFields) return;
    e->valid &= ~(1u << e->cursor);
    erhai_ext_step(e);
}

static inline int erhai_ext_receive(ErhaiExtProps *e, const uint8_t *data, uint32_t length)
{
    uint32_t op = 0, prop = 0;
    if (!e->in_flight || e->cursor >= ErhaiExtFields || !data || length != PBM_REQUEST_BYTES)
        return 0;
    erhai_ext_spec(e->cursor, &op, &prop);
    if (pbat_le32(data) != PBM_OWNER || pbat_le32(data + 4) != PBM_TYPE_REQUEST ||
        pbat_le32(data + 8) != op || pbat_le32(data + 12) != prop)
        return 0;
    if (pbat_le32(data + 20) == 0) {
        e->value[e->cursor] = (int32_t)pbat_le32(data + 16);
        e->valid |= 1u << e->cursor;
    } else {
        e->valid &= ~(1u << e->cursor);
    }
    erhai_ext_step(e);
    return 1;
}

#ifdef __cplusplus
}
#endif
