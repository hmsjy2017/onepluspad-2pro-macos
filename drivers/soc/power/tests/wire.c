/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../BatteryWire.h"

int main(void)
{
    PbmState b;
    ErhaiExtProps ext;
    uint8_t q[28], r[528] = {0};
    uint32_t pdos[7], selected = 0;
    erhai_battery_init(&b);
    assert(b.layout == PbmLayoutOplus && pagani_bm_property(&b, PbmTemperature) == 12);
    assert(pagani_bm_enable_request(q) == 28 && !pbat_le32(q+24));
    pagani_bm_refresh(&b, 1);
    assert(pagani_bm_next(&b, q) == 24 && pbat_le32(q+16) == 0);
    memcpy(r, q, 24);
    pbat_put32(r+16, 3);
    assert(erhai_battery_receive(&b, r, 23) == PbmIgnored);
    assert(erhai_battery_receive(&b, r, 25) == PbmIgnored);
    pbat_put32(r, PBM_OWNER+1);
    assert(erhai_battery_receive(&b, r, 24) == PbmIgnored);
    pbat_put32(r, PBM_OWNER); pbat_put32(r+4, PBM_TYPE_NOTIFY);
    assert(erhai_battery_receive(&b, r, 24) == PbmIgnored);
    pbat_put32(r+4, PBM_TYPE_REQUEST); pbat_put32(r+8, PBM_OP_USB_GET);
    assert(erhai_battery_receive(&b, r, 24) == PbmIgnored);
    pbat_put32(r+8, PBM_OP_BATTERY_GET); pbat_put32(r+12, 1);
    assert(erhai_battery_receive(&b, r, 24) == PbmIgnored);
    pbat_put32(r+12, 0);
    assert(erhai_battery_receive(&b, r, 24) == PbmAnswer && b.value[PbmStatus] == 3);
    assert(erhai_battery_receive(&b, r, 24) == PbmIgnored);
    assert(pagani_bm_next(&b, q) == 24);
    pbat_put32(r+12, pbat_le32(q+16)); pbat_put32(r+20, 1);
    assert(erhai_battery_receive(&b, r, 24) == PbmAnswer && !pagani_bm_has(&b, PbmPresent));
    erhai_battery_init(&b);
    assert(erhai_battery_receive(&b, r, 24) == PbmIgnored && !b.valid);
    assert(!pagani_bm_set(&b, PBM_OP_USB_SET, PbmPropUsbInputLimit, 100, 42));
    assert(pagani_bm_next(&b, q) == 24);
    pbat_put32(r+8, PBM_OP_USB_SET); pbat_put32(r+12, 4);
    assert(erhai_battery_receive(&b, r, 24) == PbmIgnored && b.set_in_flight);
    pbat_put32(r+12, 5); pbat_put32(r+20, 7);
    assert(erhai_battery_receive(&b, r, 24) == PbmSetDone && b.last_set_result == 7 && !b.sets_ok);
    pbat_put32(r+8, PBM_OP_NOTIFY); pbat_put32(r+4, PBM_TYPE_NOTIFY);
    assert(erhai_battery_receive(&b, r, 12) == PbmIgnored);
    assert(erhai_battery_receive(&b, r, 16) == PbmNotified);
    pbat_put32(r+8, ERHAI_READ_PDOS); pbat_put32(r+4, PBM_TYPE_REQUEST);
    pbat_put32(r+524, 24);
    pbat_put32(r+20, (100 << 10) | 300); pbat_put32(r+24, (180 << 10) | 200);
    /* SPR PPS APDO 3.3V..11.0V @ 5.0A (100 * 50mA) and narrower 5.0V..9.0V @ 3.0A */
    pbat_put32(r+28, (3u << 30) | (90u << 17) | (50u << 8) | 60u);
    pbat_put32(r+32, (3u << 30) | (110u << 17) | (33u << 8) | 100u);
    assert(erhai_source_pdos(r, 527, pdos) == 0);
    assert(erhai_source_pdos(r, 528, pdos) == 4 && pdos[1] == ((180 << 10) | 200));
    assert(erhai_pps_apdo(pdos, 3, 6700, 9900, &selected) == 0 && selected == 0);
    assert(erhai_pps_apdo(pdos, 4, 6700, 9900, &selected) == 5000 && selected == pdos[3]);
    pbat_put32(r+524, 15); assert(erhai_source_pdos(r, 528, pdos) == 0);
    pbat_put32(r+524, 516); assert(erhai_source_pdos(r, 528, pdos) == 0);
    pbat_put32(r+524, 12); pbat_put32(r+20, 0);
    assert(erhai_source_pdos(r, 528, pdos) == 0);

    /* Verify OPLUS vendor write allowlists require confirmed PbmLayoutOplus. */
    erhai_battery_init(&b);
    assert(!pagani_bm_set(&b, PBM_OP_USB_SET, ERHAI_USB_PPS_ENABLE, 1, 1));
    assert(!pagani_bm_set(&b, PBM_OP_USB_SET, ERHAI_USB_PPS_VOLT, 8400, 2));
    assert(!pagani_bm_set(&b, PBM_OP_BATTERY_SET, ERHAI_BATT_SET_QC, 9000, 3));
    assert(!pagani_bm_set(&b, PBM_OP_BATTERY_SET, ERHAI_BATT_FASTCHG_ALLOW, 1, 4));
    erhai_battery_init(&b);
    b.layout_assumed = 1;
    assert(pagani_bm_set(&b, PBM_OP_USB_SET, ERHAI_USB_PPS_VOLT, 8400, 1) == -2);
    assert(pagani_bm_set(&b, PBM_OP_USB_SET, ERHAI_USB_RERUN_AICL, 0, 2) == -2);
    assert(pagani_bm_set(&b, PBM_OP_BATTERY_SET, ERHAI_BATT_SET_QC, 9000, 3) == -2);
    assert(!pagani_bm_set(&b, PBM_OP_BATTERY_SET, PbmPropChargeControlLimit, 6000000, 4));

    /* Auxiliary qualification / PPS max current scalar reader. */
    erhai_ext_init(&ext);
    assert(erhai_ext_next(&ext, q) == 0);
    erhai_ext_refresh(&ext);
    const uint32_t expected_op[4] = {PBM_OP_BATTERY_GET, PBM_OP_BATTERY_GET, PBM_OP_BATTERY_GET, PBM_OP_USB_GET};
    const uint32_t expected_prop[4] = {ERHAI_BATT_CHG_CTRL_MAX, ERHAI_BATT_AUTH, ERHAI_BATT_HMAC, ERHAI_USB_PPS_MAX_CURR};
    const int32_t sample_val[4] = {12200000, 1, 1, 4500};
    for (unsigned i = 0; i < 4; ++i) {
        assert(erhai_ext_next(&ext, q) == 24);
        assert(pbat_le32(q + 8) == expected_op[i] && pbat_le32(q + 16) == expected_prop[i]);
        memset(r, 0, 24);
        pbat_put32(r, PBM_OWNER); pbat_put32(r + 4, PBM_TYPE_REQUEST);
        pbat_put32(r + 8, expected_op[i]); pbat_put32(r + 12, expected_prop[i]);
        pbat_put32(r + 16, (uint32_t)sample_val[i]); pbat_put32(r + 20, 0);
        assert(erhai_ext_receive(&ext, r, 24) == 1);
        assert(erhai_ext_has(&ext, i) && ext.value[i] == sample_val[i]);
    }
    assert(erhai_ext_next(&ext, q) == 0);
    erhai_ext_refresh(&ext);
    assert(erhai_ext_next(&ext, q) == 24);
    erhai_ext_timeout(&ext);
    assert(!erhai_ext_has(&ext, ErhaiExtFccMax));
    puts("PASS board frame validation, scalar and SET correlation, OPLUS source/PPS PDOs and ext qualification");
    return 0;
}
