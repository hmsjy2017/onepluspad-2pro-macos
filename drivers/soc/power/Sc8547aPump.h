// SPDX-License-Identifier: BSD-2-Clause-Patent
// Southchip SC8547A dual 2:1 direct-charge pump controller (opt-in erhai-pps-cp=1).
// Hardware register map, OVP/OCP thresholds, 5 s REG_09 watchdog, 110..700 mV
// 2:1 window, and parallel slave load-sharing thresholds from sc8547a.c and
// sm8750-erhai.dts (linux-sm8750 658c139dd9f3).
#pragma once
#include <stdint.h>

namespace erhaipower {

class OpenDrainI2c {
public:
    struct Pins {
        void *ctx;
        void (*sdaOut)(void *, bool);
        void (*sclOut)(void *, bool);
        bool (*sdaIn)(void *);
        bool (*sclIn)(void *);
        void (*delayUs)(void *, unsigned);
    };
    void configure(const Pins &p, unsigned halfUs = 5, unsigned stretchLimit = 2000) {
        pins = p; half = halfUs; stretch = stretchLimit;
    }
    bool writeReg(uint8_t addr7, uint8_t reg, uint8_t val) const {
        if (!start()) return false;
        const bool ok = sendByte(uint8_t(addr7 << 1)) && sendByte(reg) && sendByte(val);
        stop();
        return ok;
    }
    bool readBytes(uint8_t addr7, uint8_t reg, uint8_t *out, unsigned len) const {
        if (!len || !start()) return false;
        if (!sendByte(uint8_t(addr7 << 1)) || !sendByte(reg) || !start() || !sendByte(uint8_t((addr7 << 1) | 1u))) {
            stop();
            return false;
        }
        for (unsigned i = 0; i < len; ++i) out[i] = recvByte(i + 1 < len);
        stop();
        return true;
    }
private:
    Pins pins = {};
    unsigned half = 5, stretch = 2000;
    bool raiseScl() const {
        pins.sclOut(pins.ctx, true);
        for (unsigned i = 0; i < stretch; ++i) {
            if (pins.sclIn(pins.ctx)) { pins.delayUs(pins.ctx, half); return true; }
            pins.delayUs(pins.ctx, 1);
        }
        return false;
    }
    bool start() const {
        if (!pins.sdaOut) return false;
        pins.sdaOut(pins.ctx, true);
        if (!raiseScl()) return false;
        if (!pins.sdaIn(pins.ctx)) return false;
        pins.sdaOut(pins.ctx, false); pins.delayUs(pins.ctx, half);
        pins.sclOut(pins.ctx, false); pins.delayUs(pins.ctx, half);
        return true;
    }
    void stop() const {
        if (!pins.sdaOut) return;
        pins.sdaOut(pins.ctx, false); pins.delayUs(pins.ctx, half);
        (void)raiseScl();
        pins.sdaOut(pins.ctx, true); pins.delayUs(pins.ctx, half);
    }
    bool sendByte(uint8_t b) const {
        for (unsigned i = 0; i < 8; ++i) {
            pins.sdaOut(pins.ctx, (b & 0x80u) != 0);
            pins.delayUs(pins.ctx, half);
            if (!raiseScl()) return false;
            pins.sclOut(pins.ctx, false);
            pins.delayUs(pins.ctx, half);
            b <<= 1;
        }
        pins.sdaOut(pins.ctx, true); pins.delayUs(pins.ctx, half);
        if (!raiseScl()) return false;
        const bool ack = !pins.sdaIn(pins.ctx);
        pins.sclOut(pins.ctx, false); pins.delayUs(pins.ctx, half);
        return ack;
    }
    uint8_t recvByte(bool ack) const {
        uint8_t b = 0;
        pins.sdaOut(pins.ctx, true);
        for (unsigned i = 0; i < 8; ++i) {
            pins.delayUs(pins.ctx, half);
            (void)raiseScl();
            b = uint8_t((b << 1) | unsigned(pins.sdaIn(pins.ctx)));
            pins.sclOut(pins.ctx, false);
        }
        pins.sdaOut(pins.ctx, !ack); pins.delayUs(pins.ctx, half);
        (void)raiseScl();
        pins.sclOut(pins.ctx, false); pins.sdaOut(pins.ctx, true); pins.delayUs(pins.ctx, half);
        return b;
    }
};

struct Sc8547aPump {
    static constexpr uint8_t kRegVbatOvp = 0x00, kRegBatOcp = 0x01, kRegVacOvp = 0x02;
    static constexpr uint8_t kRegVbusOvp = 0x04, kRegIbusOcp = 0x05, kRegStatus = 0x06;
    static constexpr uint8_t kRegChgCtrl = 0x07, kRegSsTimeout = 0x08, kRegModeWdt = 0x09;
    static constexpr uint8_t kReg0d = 0x0d, kRegIntFlag = 0x0f, kRegIntMask = 0x10;
    static constexpr uint8_t kRegAdcCtrl = 0x11, kRegIbusAdc = 0x13, kRegVbusAdc = 0x15;
    static constexpr uint8_t kRegVbatAdc = 0x1b, kRegVoocCtrl = 0x2b, kRegLoose = 0x33;
    static constexpr uint8_t kRegDevId = 0x36, kReg3a = 0x3a, kRegOtgEn = 0x3b, kRegSlaveVooc = 0x3c;
    static constexpr uint8_t kDeviceId = 0x67, kPpsWatchdog = 0x14;
    static constexpr int32_t kMarginMinMv = 110, kMarginMaxMv = 700, kEntryMarginMv = 450;
    static constexpr int32_t kBtbHotMc = 58000;

    struct Ops {
        void *ctx;
        bool (*read)(void *ctx, bool slave, uint8_t reg, uint8_t *buf, unsigned len);
        bool (*write)(void *ctx, bool slave, uint8_t reg, uint8_t val);
        bool (*connectorTempMc)(void *ctx, int32_t *battMc, int32_t *usbMc);
    };

    Ops ops = {};
    uint8_t ovpCode = 0x36; // (4850 mV - 3500 mV) / 25 mV
    uint8_t ocpCode = 0x0b; // (4500 mA - 1200 mA) / 300 mA
    bool masterPresent = false, slavePresent = false, probed = false;
    bool adcHeld = false, masterEngaged = false, slaveEngaged = false, btbTripped = false;
    unsigned hotSamples = 0;
    uint8_t latchedFaults = 0;
    int32_t lastVbusMv = 0, lastVbatMv = 0, lastMasterMa = 0, lastSlaveMa = 0;

    bool readByte(bool slave, uint8_t reg, uint8_t &val) const {
        return ops.read && ops.read(ops.ctx, slave, reg, &val, 1);
    }
    bool writeByte(bool slave, uint8_t reg, uint8_t val) const {
        return ops.write && ops.write(ops.ctx, slave, reg, val);
    }
    bool updateBits(bool slave, uint8_t reg, uint8_t mask, uint8_t val) const {
        uint8_t cur = 0;
        if (!readByte(slave, reg, cur)) return false;
        const uint8_t next = uint8_t((cur & ~mask) | (val & mask));
        return next == cur || writeByte(slave, reg, next);
    }
    bool initChip(bool slave) const {
        return writeByte(slave, kRegAdcCtrl, 0x00) &&
            writeByte(slave, kRegVacOvp, 0x01) &&
            writeByte(slave, kRegVbusOvp, 0x50) &&
            writeByte(slave, kRegVbatOvp, uint8_t(0x20u | (ovpCode & 0x1fu))) &&
            writeByte(slave, kRegIbusOcp, uint8_t(0x10u | (ocpCode & 0x0fu))) &&
            writeByte(slave, kRegBatOcp, 0xbf) &&
            writeByte(slave, slave ? kRegSlaveVooc : kRegVoocCtrl, slave ? 0x40 : 0x00) &&
            writeByte(slave, kReg3a, 0x60) &&
            writeByte(slave, kRegIntMask, 0x02) &&
            writeByte(slave, kRegOtgEn, 0x04) &&
            writeByte(slave, kRegChgCtrl, slave ? 0x01 : 0x00);
    }
    bool probe() {
        if (probed) return masterPresent;
        probed = true;
        uint8_t id = 0;
        if (readByte(false, kRegDevId, id) && id == kDeviceId && initChip(false))
            masterPresent = true;
        if (masterPresent && readByte(true, kRegDevId, id) && id == kDeviceId && initChip(true))
            slavePresent = true;
        return masterPresent;
    }
    bool connectorAllows() {
        if (!ops.connectorTempMc) return false;
        int32_t battMc = 0, usbMc = 0;
        if (!ops.connectorTempMc(ops.ctx, &battMc, &usbMc) ||
            battMc <= -40960 || battMc >= 130048 || usbMc <= -40960 || usbMc >= 130048) {
            hotSamples = 0;
            return false;
        }
        if (battMc >= kBtbHotMc || usbMc >= kBtbHotMc) {
            if (++hotSamples >= 3) btbTripped = true;
            return false;
        }
        hotSamples = 0;
        btbTripped = false;
        return true;
    }
    bool readAdc12(bool slave, uint8_t reg, uint16_t &raw) const {
        uint8_t buf[2] = {};
        if (!ops.read || !ops.read(ops.ctx, slave, reg, buf, 2)) return false;
        raw = uint16_t(((buf[0] & 0x0fu) << 8) | buf[1]);
        return true;
    }
    bool snapshot(int32_t &vbusMv, int32_t &vbatMv, int32_t &ibusMa) {
        if (!probe()) return false;
        if (!adcHeld) {
            if (!writeByte(false, kRegAdcCtrl, 0x80)) return false;
            adcHeld = true;
        }
        uint16_t rawVbus = 0, rawVbat = 0, rawIbus = 0;
        if (!readAdc12(false, kRegVbusAdc, rawVbus) ||
            !readAdc12(false, kRegVbatAdc, rawVbat) ||
            !readAdc12(false, kRegIbusAdc, rawIbus)) return false;
        vbusMv = int32_t((uint32_t(rawVbus) * 375u) / 100u);
        vbatMv = int32_t((uint32_t(rawVbat) * 125u) / 100u);
        ibusMa = int32_t((uint32_t(rawIbus) * 1875u) / 1000u);
        lastVbusMv = vbusMv; lastVbatMv = vbatMv; lastMasterMa = ibusMa;
        return true;
    }
    uint8_t collectFaults() {
        uint8_t f = 0;
        if (masterPresent && readByte(false, kRegIntFlag, f)) latchedFaults |= uint8_t(f & 0xf8u);
        if (slavePresent && readByte(true, kRegIntFlag, f)) latchedFaults |= uint8_t(f & 0xf8u);
        const uint8_t out = latchedFaults;
        latchedFaults = 0;
        return out;
    }
    bool prepare2to1(bool slave) const {
        return writeByte(slave, kRegVacOvp, 0x01) &&
            writeByte(slave, kRegVbusOvp, 0x50) &&
            writeByte(slave, kRegIbusOcp, uint8_t(0x90u | (ocpCode & 0x0fu))) &&
            writeByte(slave, kRegAdcCtrl, 0x80) &&
            writeByte(slave, kReg0d, 0x70) &&
            (slave ? writeByte(true, kRegSlaveVooc, 0x40)
                   : (writeByte(false, kRegLoose, 0xd1) && writeByte(false, kReg3a, 0x60))) &&
            updateBits(slave, kRegSsTimeout, 0xe0u, 0x00u);
    }
    int engage(int32_t &needMv) {
        needMv = 0;
        if (!probe() || !connectorAllows() || btbTripped) return -1;
        if (masterEngaged) return 0;
        int32_t vbus = 0, vbat = 0, ibus = 0;
        if (!snapshot(vbus, vbat, ibus) || vbus >= 10000 || vbat >= 4800 || vbat < 3300) return -1;
        const int32_t diff = vbus - vbat * 2;
        if (diff < kMarginMinMv || diff > kMarginMaxMv) {
            needMv = ((kMarginMinMv + kMarginMaxMv) / 2) - diff;
            return 1; // EAGAIN: servo PPS VBUS into the 2:1 window first
        }
        if (!prepare2to1(false) || !writeByte(false, kRegModeWdt, kPpsWatchdog)) return -1;
        masterEngaged = true;
        if (!writeByte(false, kRegChgCtrl, 0x80)) {
            (void)disengage();
            return -1;
        }
        return 0;
    }
    int feed(uint32_t demandMa, int32_t &totalIbusMa) {
        totalIbusMa = 0;
        if (!masterEngaged) return -1;
        if (!connectorAllows() || collectFaults()) { (void)disengage(); return -1; }
        uint8_t ctrl = 0;
        int32_t vbus = 0, vbat = 0, masterMa = 0;
        if (!readByte(false, kRegChgCtrl, ctrl) || !(ctrl & 0x80u) ||
            !snapshot(vbus, vbat, masterMa) || vbus >= 10000 || vbat >= 4800) {
            (void)disengage();
            return -1;
        }
        const int32_t diff = vbus - vbat * 2;
        if (diff < kMarginMinMv || diff > kMarginMaxMv) {
            (void)disengage();
            return 1;
        }
        if (!writeByte(false, kRegModeWdt, kPpsWatchdog) || !writeByte(false, kRegChgCtrl, 0x80)) {
            (void)disengage();
            return -1;
        }
        lastSlaveMa = 0;
        if (slavePresent) {
            if (demandMa <= 1600u) {
                if (slaveEngaged) {
                    (void)writeByte(true, kRegChgCtrl, 0x01);
                    (void)writeByte(true, kRegAdcCtrl, 0x00);
                    slaveEngaged = false;
                }
            } else if (!slaveEngaged) {
                if (demandMa >= 1900u && masterMa >= 1900 && diff >= 200 &&
                    prepare2to1(true) && writeByte(true, kRegModeWdt, kPpsWatchdog)) {
                    slaveEngaged = true;
                    if (!writeByte(true, kRegChgCtrl, 0x81)) slaveEngaged = false;
                }
            } else {
                uint8_t sctrl = 0;
                uint16_t rawSlaveIbus = 0;
                if (readByte(true, kRegChgCtrl, sctrl) && (sctrl & 0x80u) &&
                    writeByte(true, kRegModeWdt, kPpsWatchdog) &&
                    writeByte(true, kRegAdcCtrl, 0x80) &&
                    readAdc12(true, kRegIbusAdc, rawSlaveIbus)) {
                    lastSlaveMa = int32_t((uint32_t(rawSlaveIbus) * 1875u) / 1000u);
                } else {
                    (void)writeByte(true, kRegChgCtrl, 0x01);
                    (void)writeByte(true, kRegAdcCtrl, 0x00);
                    slaveEngaged = false;
                }
            }
        }
        totalIbusMa = masterMa + lastSlaveMa;
        return 0;
    }
    bool disengage() {
        bool ok = true;
        if (slavePresent && slaveEngaged) {
            ok = writeByte(true, kRegChgCtrl, 0x01) && ok;
            (void)updateBits(true, kRegModeWdt, 0x07u, 0x00u);
            (void)writeByte(true, kRegAdcCtrl, 0x00);
            slaveEngaged = false;
        }
        if (masterPresent && masterEngaged) {
            ok = writeByte(false, kRegChgCtrl, 0x00) && ok;
            (void)updateBits(false, kRegModeWdt, 0x07u, 0x00u);
            masterEngaged = false;
        }
        if (masterPresent && adcHeld) {
            (void)writeByte(false, kRegAdcCtrl, 0x00);
            adcHeld = false;
        }
        lastSlaveMa = 0;
        return ok;
    }
    void detached() {
        (void)disengage();
        btbTripped = false;
        hotSamples = 0;
        latchedFaults = 0;
    }
};

} // namespace erhaipower
