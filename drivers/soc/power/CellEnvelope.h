// SPDX-License-Identifier: BSD-2-Clause-Patent
// Erhai 1S battery cell charging envelope hardware facts from
// oplus-chg-erhai-common.dtsi (linux-sm8750 658c139dd9f3).
// Table currents represent 2:1 charge-pump bus mA; buck converters apply 2x
// that value as the battery-side FCC ceiling (capped by BATT_CHG_CTRL_LIM_MAX).
#pragma once
#include <stdint.h>

namespace erhaipower {

struct CellStep {
    uint16_t maxMv;
    uint16_t busMa;
    bool terminal;
};

struct CellCurve {
    const CellStep *steps;
    uint8_t count;
};

namespace detail {
constexpr CellStep kLittleCold20[] = {
    {4150, 3800, false}, {4150, 3500, false}, {4150, 3000, false}, {4510, 2600, false},
    {4510, 2500, false}, {4510, 2000, false}, {4510, 1500, false}, {4520, 1000, true},
};
constexpr CellStep kCool20[] = {
    {4150, 4800, false}, {4150, 4500, false}, {4150, 4000, false}, {4150, 3500, false},
    {4150, 3000, false}, {4200, 2900, false}, {4535, 2500, false}, {4535, 2000, false},
    {4535, 1500, false}, {4545, 1000, true},
};
constexpr CellStep kLittleCoolHigh20[] = {
    {4230, 6100, false}, {4230, 5000, false}, {4230, 4000, false}, {4380, 3900, false},
    {4380, 3500, false}, {4380, 3000, false}, {4535, 2900, false}, {4535, 2500, false},
    {4535, 2000, false}, {4535, 1500, false}, {4545, 1000, true},
};
constexpr CellStep kNormalHigh20[] = {
    {4200, 6100, false}, {4200, 6000, false}, {4200, 5000, false}, {4230, 4800, false},
    {4230, 4500, false}, {4230, 4000, false}, {4380, 3900, false}, {4380, 3500, false},
    {4380, 3000, false}, {4535, 2900, false}, {4535, 2500, false}, {4535, 2000, false},
    {4535, 1500, false}, {4545, 1400, true},
};
constexpr CellStep kWarm20[] = {
    {4120, 3200, false}, {4120, 3000, false}, {4120, 2500, false},
    {4120, 2000, false}, {4120, 1500, false}, {4130, 1000, true},
};
constexpr CellStep kLittleCold55[] = {
    {4510, 2000, false}, {4510, 1500, false}, {4520, 1000, true},
};
constexpr CellStep kCool55[] = {
    {4535, 2500, false}, {4535, 2000, false}, {4535, 1500, false}, {4545, 1000, true},
};
constexpr CellStep kLittleCool55[] = {
    {4150, 4000, false}, {4150, 3500, false}, {4150, 3000, false}, {4200, 2900, false},
    {4535, 2500, false}, {4535, 2000, false}, {4535, 1500, false}, {4545, 1000, true},
};
constexpr CellStep kLittleCoolHigh55[] = {
    {4230, 4000, false}, {4380, 3900, false}, {4380, 3500, false}, {4380, 3000, false},
    {4535, 2900, false}, {4535, 2500, false}, {4535, 2000, false}, {4535, 1500, false},
    {4545, 1000, true},
};
constexpr CellStep kLittleCold75[] = {{4510, 1500, false}, {4520, 1000, true}};
constexpr CellStep kCool75[] = {{4535, 1500, false}, {4545, 1000, true}};
constexpr CellStep kLittleCoolHigh75[] = {
    {4380, 3000, false}, {4535, 2900, false}, {4535, 2500, false},
    {4535, 2000, false}, {4535, 1500, false}, {4545, 1000, true},
};
constexpr CellStep kNormalHigh75[] = {
    {4380, 3500, false}, {4380, 3000, false}, {4535, 2900, false},
    {4535, 2500, false}, {4535, 2000, false}, {4535, 1500, false}, {4545, 1400, true},
};
constexpr CellStep kWarm75[] = {{4130, 1000, true}};
constexpr CellStep kLittleCold85[] = {{4520, 1000, true}};
constexpr CellStep kLittleCool85[] = {{4535, 2000, false}, {4535, 1500, false}, {4545, 1000, true}};
constexpr CellStep kNormalLow85[] = {
    {4535, 2900, false}, {4535, 2500, false}, {4535, 2000, false}, {4535, 1500, false}, {4545, 1000, true},
};
constexpr CellStep kNormalHigh85[] = {
    {4380, 3000, false}, {4535, 2900, false}, {4535, 2500, false},
    {4535, 2000, false}, {4535, 1500, false}, {4545, 1400, true},
};
constexpr CellStep kCool90[] = {{4545, 1000, true}};

#define ERHAI_CELL_ROW(a) CellCurve{a, uint8_t(sizeof(a) / sizeof((a)[0]))}

constexpr CellCurve kGrid[6][7] = {
    {ERHAI_CELL_ROW(kLittleCold20), ERHAI_CELL_ROW(kCool20), ERHAI_CELL_ROW(kCool20),
     ERHAI_CELL_ROW(kLittleCoolHigh20), ERHAI_CELL_ROW(kLittleCoolHigh20),
     ERHAI_CELL_ROW(kNormalHigh20), ERHAI_CELL_ROW(kWarm20)},
    {ERHAI_CELL_ROW(kLittleCold20), ERHAI_CELL_ROW(kCool20), ERHAI_CELL_ROW(kCool20),
     ERHAI_CELL_ROW(kLittleCoolHigh20), ERHAI_CELL_ROW(kLittleCoolHigh20),
     ERHAI_CELL_ROW(kNormalHigh20), ERHAI_CELL_ROW(kWarm20)},
    {ERHAI_CELL_ROW(kLittleCold55), ERHAI_CELL_ROW(kCool55), ERHAI_CELL_ROW(kLittleCool55),
     ERHAI_CELL_ROW(kLittleCoolHigh55), ERHAI_CELL_ROW(kLittleCoolHigh20),
     ERHAI_CELL_ROW(kNormalHigh20), ERHAI_CELL_ROW(kWarm20)},
    {ERHAI_CELL_ROW(kLittleCold75), ERHAI_CELL_ROW(kCool75), ERHAI_CELL_ROW(kCool55),
     ERHAI_CELL_ROW(kLittleCoolHigh75), ERHAI_CELL_ROW(kLittleCoolHigh75),
     ERHAI_CELL_ROW(kNormalHigh75), ERHAI_CELL_ROW(kWarm75)},
    {ERHAI_CELL_ROW(kLittleCold85), ERHAI_CELL_ROW(kCool75), ERHAI_CELL_ROW(kLittleCool85),
     ERHAI_CELL_ROW(kCool55), ERHAI_CELL_ROW(kNormalLow85),
     ERHAI_CELL_ROW(kNormalHigh85), ERHAI_CELL_ROW(kWarm75)},
    {ERHAI_CELL_ROW(kLittleCold85), ERHAI_CELL_ROW(kCool90), ERHAI_CELL_ROW(kCool75),
     ERHAI_CELL_ROW(kLittleCool85), ERHAI_CELL_ROW(kLittleCool85),
     ERHAI_CELL_ROW(kCool55), ERHAI_CELL_ROW(kWarm75)},
};

#undef ERHAI_CELL_ROW
} // namespace detail

inline uint32_t cellCvMv(int32_t tempDeciC) {
    if (tempDeciC >= 440) return 4130u;
    if (tempDeciC < 50) return 4520u;
    if (tempDeciC >= 210 && tempDeciC < 350) return 4550u;
    return 4545u;
}

inline const CellStep *cellEnvelopeStep(uint32_t socPct, int32_t tempDeciC, uint32_t vbatMv, bool inclusive = true) {
    static constexpr uint32_t socBounds[6] = {20, 35, 55, 75, 85, 90};
    static constexpr int32_t tempBounds[7] = {50, 120, 160, 210, 350, 440, 510};
    if (socPct > 100u || tempDeciC < 0 || !vbatMv || vbatMv >= cellCvMv(tempDeciC))
        return nullptr;
    unsigned s = 0, t = 0;
    while (s + 1 < 6 && socPct > socBounds[s]) ++s;
    while (t < 7 && tempDeciC >= tempBounds[t]) ++t;
    if (t >= 7) return nullptr;
    const CellCurve &curve = detail::kGrid[s][t];
    unsigned idx = 0;
    while (idx + 1 < curve.count) {
        if (vbatMv < curve.steps[idx].maxMv || (inclusive && vbatMv == curve.steps[idx].maxMv))
            break;
        ++idx;
    }
    return &curve.steps[idx];
}

inline uint32_t packFccUa(uint32_t socPct, int32_t tempDeciC, uint32_t vbatMv, uint32_t maxFccUa) {
    if (!maxFccUa || maxFccUa > 0x7fffffffu) return 0;
    const CellStep *step = cellEnvelopeStep(socPct, tempDeciC, vbatMv, true);
    if (!step) return 0;
    const uint32_t want = uint32_t(step->busMa) * 2000u;
    return want < maxFccUa ? want : maxFccUa;
}

} // namespace erhaipower
