// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "BatteryWire.h"
#include "ChargeContract.h"
namespace erhaipower {
struct PowerValues {
    int64_t percent, fullMah, designMah, rawMah, voltageMv;
    int amperageMa;
    bool valid, online, charging, full, contractKnown;
    unsigned toEmpty, toFull, remaining;
    uint32_t mv, ma, watts;
};
inline unsigned minutes(int64_t mah, int64_t ma) {
    if (mah <= 0 || ma <= 0) return 65535;
    const int64_t m = mah * 60 / ma;
    return m > 65534 ? 65534 : unsigned(m);
}
inline PowerValues mapPower(const PbmState &b, const PianoChargeContract &c, uint64_t now) {
    const int32_t *v = b.value;
    PowerValues p = {};
    p.percent = (int64_t(v[PbmCapacity]) + 50) / 100;
    p.fullMah = v[PbmFull] / 1000; p.designMah = v[PbmDesign] / 1000;
    p.rawMah = v[PbmChargeCounter] / 1000; p.voltageMv = v[PbmVoltage] / 1000;
    p.valid = p.percent >= 0 && p.percent <= 100 && p.fullMah >= 4000 && p.fullMah <= 20000 &&
        p.designMah >= 4000 && p.designMah <= 20000 && p.rawMah >= 0 &&
        p.rawMah <= p.fullMah + p.fullMah / 20 && p.voltageMv >= 2500 && p.voltageMv <= 5000;
    p.online = v[PbmUsbOnline] != 0;
    p.amperageMa = int(-int64_t(v[PbmCurrent]) / 1000);
    const bool inhibited = pagani_bm_has(&b, PbmChargeEnable) && v[PbmChargeEnable] == 0;
    p.charging = p.online && !inhibited && v[PbmStatus] == 1 && -int64_t(v[PbmCurrent]) > 0;
    p.full = p.online && (v[PbmStatus] == 4 || p.percent >= 100);
    p.toEmpty = p.amperageMa < 0 ? minutes(p.rawMah, -int64_t(p.amperageMa)) : 65535;
    p.toFull = p.charging && p.fullMah > p.rawMah ? minutes(p.fullMah - p.rawMah, p.amperageMa) : 65535;
    p.remaining = p.charging ? p.toFull : !p.online ? p.toEmpty : 65535;
    p.contractKnown = p.online && piano_contract_fresh(&c, now);
    if (p.online) {
        const uint32_t liveMv = v[PbmUsbVoltage] >= 3500000 ? uint32_t(v[PbmUsbVoltage] / 1000) : 5000u;
        const bool liveHighV = liveMv >= 5500u && (!p.contractKnown || c.mv <= 5000u);
        p.mv = liveHighV ? liveMv : (p.contractKnown && c.mv > 0 ? c.mv : liveMv);
        const uint32_t inLimitMa = (v[PbmUsbInputLimit] > 0 && uint32_t(v[PbmUsbInputLimit]) != ERHAI_ICL_UNSUSPEND)
            ? uint32_t(v[PbmUsbInputLimit] / 1000) : 0u;
        p.ma = p.contractKnown && c.ma > 0 && !liveHighV ? c.ma :
            v[PbmUsbCurrentMax] > 0 ? uint32_t(v[PbmUsbCurrentMax] / 1000) :
            inLimitMa ? inLimitMa : 500u;
        p.watts = (uint64_t(p.mv) * p.ma + 500000ULL) / 1000000ULL;
    }
    return p;
}
}
