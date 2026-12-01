// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "ChargePolicy.h"
#include "PowerSourceMap.h"
#include "UsbcPan.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
using namespace erhaipower;

struct MockSc8547 {
    uint8_t regs[2][64] = {};
    int32_t vbusMv = 8400, vbatMv = 4000, masterMa = 2200, slaveMa = 2100;
    int32_t battMc = 31000, usbMc = 32000;
    MockSc8547() {
        regs[0][Sc8547aPump::kRegDevId] = Sc8547aPump::kDeviceId;
        regs[1][Sc8547aPump::kRegDevId] = Sc8547aPump::kDeviceId;
    }
    void syncAdc() {
        const uint16_t rawVbus = uint16_t((vbusMv * 100) / 375);
        const uint16_t rawVbat = uint16_t((vbatMv * 100) / 125);
        const uint16_t rawMaster = uint16_t((masterMa * 1000) / 1875);
        const uint16_t rawSlave = uint16_t((slaveMa * 1000) / 1875);
        regs[0][Sc8547aPump::kRegVbusAdc] = uint8_t((rawVbus >> 8) & 0x0f);
        regs[0][Sc8547aPump::kRegVbusAdc + 1] = uint8_t(rawVbus & 0xff);
        regs[0][Sc8547aPump::kRegVbatAdc] = uint8_t((rawVbat >> 8) & 0x0f);
        regs[0][Sc8547aPump::kRegVbatAdc + 1] = uint8_t(rawVbat & 0xff);
        regs[0][Sc8547aPump::kRegIbusAdc] = uint8_t((rawMaster >> 8) & 0x0f);
        regs[0][Sc8547aPump::kRegIbusAdc + 1] = uint8_t(rawMaster & 0xff);
        regs[1][Sc8547aPump::kRegIbusAdc] = uint8_t((rawSlave >> 8) & 0x0f);
        regs[1][Sc8547aPump::kRegIbusAdc + 1] = uint8_t(rawSlave & 0xff);
    }
    static bool read(void *ctx, bool slave, uint8_t reg, uint8_t *buf, unsigned len) {
        auto *m = static_cast<MockSc8547 *>(ctx);
        m->syncAdc();
        if (reg + len > 64) return false;
        memcpy(buf, &m->regs[slave ? 1 : 0][reg], len);
        return true;
    }
    static bool write(void *ctx, bool slave, uint8_t reg, uint8_t val) {
        auto *m = static_cast<MockSc8547 *>(ctx);
        if (reg >= 64) return false;
        m->regs[slave ? 1 : 0][reg] = val;
        return true;
    }
    static bool temp(void *ctx, int32_t *b, int32_t *u) {
        auto *m = static_cast<MockSc8547 *>(ctx);
        *b = m->battMc; *u = m->usbMc;
        return true;
    }
};

struct Test {
    PbmState b; ChargePolicy p; ChargeInput i; uint64_t now=1;
    Test() {
        erhai_battery_init(&b);
        i.known=i.online=i.pd=i.fixed9=i.contractKnown=i.voltageKnown=i.inputKnown=i.enableKnown=i.enabled=true;
        i.sdp=false; i.sourceUA=5000000; i.contractUA=3000000; i.contractMV=5000;
        i.currentMaxUA=3000000; i.hardwareUA=3000000; i.inputUA=1500000; i.capacity=5000; i.voltageUV=5000000;
        i.voltageSample=i.inputSample=i.enableSample=i.contractSample=i.fccSample=1;
    }
    void tick(){p.tick(b,i,now++);}
    void input(uint32_t ua){i.inputUA=ua;++i.inputSample;}
    void voltage(uint32_t uv){i.voltageUV=uv;++i.voltageSample;}
    void contract(uint32_t mv,uint32_t ua){i.contractMV=mv;i.contractUA=ua;++i.contractSample;}
    void enabled(bool value){i.enabled=value;++i.enableSample;}
    void fcc(uint32_t ua){i.fccUA=ua;++i.fccSample;}
    void ack(unsigned op,unsigned property,uint32_t value,int error=0) {
        uint8_t wire[24],reply[24]={};
        assert(pagani_bm_next(&b,wire)==24);
        if (pbat_le32(wire+8)!=op || pbat_le32(wire+16)!=property || pbat_le32(wire+20)!=value) {
            fprintf(stderr, "ack mismatch: got op=%#x prop=%u val=%u, expected op=%#x prop=%u val=%u (stage=%d pending=%d)\n",
                    pbat_le32(wire+8), pbat_le32(wire+16), pbat_le32(wire+20), op, property, value, p.stage, p.pending);
        }
        assert(pbat_le32(wire+8)==op && pbat_le32(wire+16)==property && pbat_le32(wire+20)==value);
        pbat_put32(reply,PBM_OWNER);pbat_put32(reply+4,1);pbat_put32(reply+8,op);
        pbat_put32(reply+12,property);pbat_put32(reply+20,uint32_t(error));
        assert(erhai_battery_receive(&b,reply,24)==PbmSetDone);
        tick();
    }
    void nine() {
        tick(); assert(p.pending==ChargePolicy::InputFor9);
        ack(PBM_OP_USB_SET,5,500000); assert(p.stage==ChargePolicy::CheckLimit9);
        tick(); assert(!b.queued); // ACK alone is not the input limit readback.
        input(500000);tick();tick();
        ack(PBM_OP_BATTERY_SET,25,9000); assert(p.stage==ChargePolicy::Wait9);
        voltage(9000000);tick();assert(!b.queued); // 9V without its matching RDO is insufficient.
        contract(9000,2000000);tick();tick();
        ack(PBM_OP_USB_SET,5,2000000);input(2000000);tick();assert(p.stage==ChargePolicy::Active);
    }
    void recover(uint32_t restore=1500000,bool ack5Error=false) {
        tick(); // Recover selects Limit5.
        if(p.stage==ChargePolicy::Limit5)tick();
        assert(p.pending==ChargePolicy::InputFor5);
        ack(PBM_OP_USB_SET,5,500000); assert(p.stage==ChargePolicy::CheckLimit5);
        tick();assert(!b.queued);
        input(500000);tick();tick();
        ack(PBM_OP_BATTERY_SET,25,5000,ack5Error?-60:0);
        assert(p.stage==ChargePolicy::Wait5);tick();assert(!b.queued);
        voltage(5000000);tick();assert(!b.queued); // Still the old 9V RDO.
        contract(5000,1000000);tick();tick();
        ack(PBM_OP_USB_SET,5,restore<1000000?restore:1000000);
        assert(p.stage==ChargePolicy::CheckRestore);
        input(restore<1000000?restore:1000000);tick();
        assert(!p.ownsInput && !p.ownsVoltage && !p.restoreFailed);
    }
};

static void testFastChargePaths() {
    // 1. Cell envelope bounds: cold/normal/warm/CV cutoffs.
    assert(packFccUa(20, 250, 3900, 13000000) == 12200000); // 6100 mA * 2000 = 12.2 A
    assert(packFccUa(20, 250, 3900, 8000000) == 8000000);   // Capped by firmware maxFccUa
    assert(packFccUa(20, -10, 3900, 13000000) == 0);        // Below 0 C refused
    assert(packFccUa(20, 510, 3900, 13000000) == 0);        // >= 51 C refused
    assert(packFccUa(20, 450, 4130, 13000000) == 0);        // Warm CV 4130 mV reached

    // 2. Fixed-PD 9 V with AUTH+HMAC pack FCC unlock, taper, and restore before 5 V revert.
    {
        Test t;
        t.i.fccKnown = true; t.i.fccUA = 2000000; t.i.maxFccUA = 12200000;
        t.i.vbatUV = 3900000; t.i.tempCentiC = 2500; t.i.capacity = 2000;
        t.nine();
        assert(!t.b.queued && !t.p.ownsFcc); // Unqualified (AUTH/HMAC false): FCC untouched!
        t.i.qualified = true;
        t.tick();
        assert(t.p.pending == ChargePolicy::SetFcc && t.p.ownsFcc && t.p.savedFccUA == 2000000);
        t.ack(PBM_OP_BATTERY_SET, 10, 12200000);
        t.fcc(12200000);
        // Cell voltage rises into next curve step (4250 mV -> 3900 mA * 2 = 7.8 A).
        t.i.vbatUV = 4250000;
        t.tick();
        t.ack(PBM_OP_BATTERY_SET, 10, 7800000);
        t.fcc(7800000);
        // Stop restores savedFccUA (2.0 A) BEFORE Limit5/5 V revert!
        t.p.stop = true;
        t.tick(); // Active -> Recover
        t.tick(); // Issues RestoreFcc
        assert(t.p.pending == ChargePolicy::RestoreFcc);
        t.ack(PBM_OP_BATTERY_SET, 10, 2000000);
        t.fcc(2000000);
        assert(!t.p.ownsFcc);
        t.recover();
    }

    // 3. Buck-PPS (8.4 V, load-bearing ADSP entry order, 500 mA current ramp, VBUS OVP exit).
    {
        Test t;
        t.i.ppsEnabled = true; t.i.ppsApdoMA = 3000; t.i.ppsMaxCurrMA = 3000;
        t.i.qualified = true; t.i.fccKnown = true; t.i.fccUA = 2000000; t.i.maxFccUA = 10000000;
        t.i.capacity = 3000; t.i.vbatUV = 3900000; t.i.tempCentiC = 2500;
        t.tick();
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_ENABLE, 1);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_VOLT, 8400);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 1000);
        t.ack(PBM_OP_USB_SET, PbmPropUsbInputLimit, 3000000);
        t.input(3000000);
        t.ack(PBM_OP_BATTERY_SET, ERHAI_BATT_FASTCHG_ALLOW, 1);
        t.ack(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 1);
        t.enabled(true);
        t.ack(PBM_OP_BATTERY_SET, PbmPropChargeControlLimit, 10000000);
        t.fcc(10000000);
        assert(t.p.stage == ChargePolicy::PpsRamp);
        t.voltage(8400000);
        t.tick(); // PpsRamp -> PpsActive and issues first +500 mA step -> 1500 mA
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 1500);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 2000);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 2500);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 3000);
        assert(t.p.stage == ChargePolicy::PpsActive && t.p.ppsSetCurrMA == 3000 && !t.b.queued);

        // VBUS >= 10.0 V triggers immediate SC8547A OVP guard exit!
        t.voltage(10000000);
        t.tick();
        assert(t.p.pending == ChargePolicy::ClearPpsCurr);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 2000);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_VOLT, 5000);
        t.ack(PBM_OP_BATTERY_SET, ERHAI_BATT_FASTCHG_ALLOW, 0);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_ENABLE, 0);
        t.ack(PBM_OP_BATTERY_SET, ERHAI_BATT_SET_PDO, 5000);
        assert(t.p.stage == ChargePolicy::Wait5);
        // Restores FCC while waiting for 5 V readback, then restores savedInput!
        t.ack(PBM_OP_BATTERY_SET, PbmPropChargeControlLimit, 2000000);
        t.fcc(2000000);
        t.voltage(5000000); t.contract(5000, 2000000);
        t.tick(); t.tick();
        t.ack(PBM_OP_USB_SET, PbmPropUsbInputLimit, 1500000);
        t.input(1500000); t.tick();
        assert(t.p.stage == ChargePolicy::Idle && !t.p.ownsInput && !t.p.ownsFcc && !t.p.ownsPps);
    }

    // 4. Opt-in Dual SC8547A 2:1 direct-charge pump engage, slave sharing, BTB trip, and 0xFFFFFFFF unsuspend!
    {
        MockSc8547 hw;
        Sc8547aPump pump;
        pump.ops = {&hw, MockSc8547::read, MockSc8547::write, MockSc8547::temp};
        Test t;
        t.p.pump = &pump;
        t.i.ppsEnabled = true; t.i.ppsCpEnabled = true;
        t.i.ppsApdoMA = 5000; t.i.ppsMaxCurrMA = 5000;
        t.i.capacity = 2500; t.i.vbatUV = 4000000; t.i.tempCentiC = 2500;
        t.tick();
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_ENABLE, 1);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_VOLT, 8400);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 1000);
        t.ack(PBM_OP_USB_SET, PbmPropUsbInputLimit, 3000000);
        t.ack(PBM_OP_BATTERY_SET, ERHAI_BATT_FASTCHG_ALLOW, 1);
        t.ack(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 1);
        t.enabled(true);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CP_INIT, 1);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_MOS_CTRL, 1);
        t.voltage(8450000);
        t.tick();
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 1500);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 2000);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 2500);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 3000);
        // Suspends buck (ICL=0), servos entry voltage 2*4000+450 = 8450 mV, engages master + slave!
        assert(t.p.pending == ChargePolicy::InputSuspend);
        t.ack(PBM_OP_USB_SET, PbmPropUsbInputLimit, 0);
        assert(t.p.buckSuspended);
        assert(t.p.pending == ChargePolicy::SetPpsVolt);
        hw.vbusMv = 8450; hw.vbatMv = 4000;
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_VOLT, 8450);
        assert(pump.masterEngaged && (hw.regs[0][Sc8547aPump::kRegChgCtrl] & 0x80));
        // Next poll recomputes ppsTargetMA = 4000 mA (single-pump cap until slave shares).
        t.tick();
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 3500);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 4000);
        assert(pump.slaveEngaged && hw.regs[1][Sc8547aPump::kRegChgCtrl] == 0x81);
        // Next poll recomputes ppsTargetMA = 5000 mA with slave engaged (~42-45 W PPS-CP!).
        t.tick();
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 4500);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 5000);
        // BTB connector thermal trip (>= 58 C) disengages BOTH pumps and unsuspends buck via 0xFFFFFFFF!
        hw.usbMc = 59000;
        t.tick();
        assert(!pump.masterEngaged && !pump.slaveEngaged);
        assert(hw.regs[0][Sc8547aPump::kRegChgCtrl] == 0x00 && hw.regs[1][Sc8547aPump::kRegChgCtrl] == 0x01);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_CURR, 2000);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_VOLT, 5000);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_MOS_CTRL, 0);
        t.ack(PBM_OP_BATTERY_SET, ERHAI_BATT_FASTCHG_ALLOW, 0);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_PPS_ENABLE, 0);
        t.ack(PBM_OP_BATTERY_SET, ERHAI_BATT_SET_PDO, 5000);
        assert(t.p.stage == ChargePolicy::PpsExitUnsuspend);
        t.ack(PBM_OP_USB_SET, PbmPropUsbInputLimit, ERHAI_ICL_UNSUSPEND);
        assert(!t.p.buckSuspended && t.p.stage == ChargePolicy::Wait5);
    }

    // 5. QC 2.0/3.0 HVDCP probe, 9 V negotiation, and 5 V DCP RERUN_AICL.
    {
        Test t;
        t.i.pd = false; t.i.fixed9 = false; t.i.qcEnabled = true; t.i.aiclEnabled = true;
        t.i.dcp = true; t.i.hvdcp = false; t.i.currentMaxUA = 2000000;
        t.tick();
        assert(t.p.pending == ChargePolicy::QcProbe);
        t.ack(PBM_OP_BATTERY_SET, ERHAI_BATT_SET_QC, 0);
        // Still plain 5 V DCP -> issues RERUN_AICL once.
        assert(t.p.pending == ChargePolicy::RerunAicl);
        t.ack(PBM_OP_USB_SET, ERHAI_USB_RERUN_AICL, 0);
        assert(!t.b.queued);
        // Adapter now identifies as HVDCP -> negotiates 9 V QC!
        t.i.hvdcp = true;
        t.tick();
        t.ack(PBM_OP_USB_SET, PbmPropUsbInputLimit, 500000);
        t.input(500000); t.tick(); t.tick();
        t.ack(PBM_OP_BATTERY_SET, ERHAI_BATT_SET_QC, 9000);
        t.voltage(9000000); t.tick(); t.tick();
        t.ack(PBM_OP_USB_SET, PbmPropUsbInputLimit, 2000000);
        t.input(2000000); t.tick();
        assert(t.p.stage == ChargePolicy::Active && t.p.qcContract);
        // Revert QC 9 V -> 5 V via BATT_SET_QC = 5000.
        t.p.stop = true; t.tick(); t.tick();
        t.ack(PBM_OP_USB_SET, PbmPropUsbInputLimit, 500000);
        t.input(500000); t.tick(); t.tick();
        t.ack(PBM_OP_BATTERY_SET, ERHAI_BATT_SET_QC, 5000);
        t.voltage(5000000); t.tick(); t.tick();
        t.ack(PBM_OP_USB_SET, PbmPropUsbInputLimit, 1500000);
        t.input(1500000); t.tick();
        assert(t.p.stage == ChargePolicy::Idle && !t.p.qcContract && !t.p.ownsInput);
    }

    // 6. PowerSourceMap: inhibited BATT_CHG_EN=0 clears latched charging; live PPS watts & 0xFFFFFFFF ICL handled.
    {
        PbmState b; erhai_battery_init(&b);
        PianoChargeContract c = {};
        b.valid = (1u << PbmChargeEnable);
        b.value[PbmCapacity] = 8000; b.value[PbmFull] = 12000000; b.value[PbmDesign] = 12140000;
        b.value[PbmChargeCounter] = 9600000; b.value[PbmVoltage] = 4200000;
        b.value[PbmUsbOnline] = 1; b.value[PbmStatus] = 1; b.value[PbmCurrent] = -500000;
        b.value[PbmChargeEnable] = 0; b.value[PbmUsbVoltage] = 8400000;
        b.value[PbmUsbCurrentMax] = 3000000; b.value[PbmUsbInputLimit] = int32_t(ERHAI_ICL_UNSUSPEND);
        const auto m = mapPower(b, c, 100);
        assert(m.valid && m.online && !m.charging && m.mv == 8400 && m.ma == 3000 && m.watts == 25);
    }
}

int main() {
    { Test t;t.i.sdp=true;t.p.limit=80;t.i.capacity=9000;
      for(unsigned j=0;j<20;++j) { t.tick(); }
      assert(!t.b.queued && !t.p.ownsInput); }
    { Test t;t.i.fixed9=false;t.tick();assert(!t.b.queued); }
    { Test t;t.i.hardwareUA=0;t.tick();assert(!t.b.queued); }
    { Test t;t.nine();t.p.stop=true;t.tick();t.recover(); }
    { Test t;t.nine();t.contract(9000,1000000);t.tick();
      t.ack(PBM_OP_USB_SET,5,1000000);t.input(1000000);t.tick();
      assert(t.p.stage==ChargePolicy::Active && t.p.requestedUA==1000000 && !t.b.queued);
      t.contract(9000,5000000);t.tick();t.ack(PBM_OP_USB_SET,5,3000000);
      assert(t.p.stage==ChargePolicy::Active); } // A valid 9V contract changes ICL directly, respecting the board HAL maximum.
    { Test t;t.nine();t.voltage(11000000);t.tick();t.recover(); } // Active voltage fault, not just initial Wait9.
    { Test t;t.nine();t.p.stop=true;t.tick();t.recover(1500000,true); } // A lost SET ACK can be resolved by fresh 5V readback.
    { Test t;t.tick();t.ack(PBM_OP_USB_SET,5,500000);t.input(500000);t.tick();t.tick();
      t.ack(PBM_OP_BATTERY_SET,25,9000);t.now+=15000;t.tick();assert(t.p.stage==ChargePolicy::Recover && t.p.failed);
      t.voltage(9000000);t.contract(9000,3000000);t.recover();t.tick();assert(!t.b.queued); } // No blind renegotiation.
    { Test t;t.tick();t.ack(PBM_OP_USB_SET,5,500000,7);assert(t.p.stage==ChargePolicy::RestoreInput);
      t.tick();t.ack(PBM_OP_USB_SET,5,1500000);t.input(1500000);t.tick();t.tick();assert(!t.b.queued); } // Explicit first-set failure.
    { Test t;t.nine();t.p.transportReset();erhai_battery_init(&t.b);
      t.i.inputSample=t.i.enableSample=t.i.voltageSample=t.i.contractSample=1;
      t.tick();assert(t.p.stage==ChargePolicy::Limit5 && t.p.ownsInput);t.recover(); } // New generation retains ownership.
    { Test t;t.nine();t.i.online=false;t.tick();t.i.online=true;t.i.sdp=true;t.i.pd=false;
      t.input(900000);t.voltage(5000000);t.enabled(true);t.tick();
      assert(!t.b.queued && !t.p.ownsInput && t.p.stage==ChargePolicy::Idle); } // Firmware changed ICL: ownership ends on SDP.
    { Test t;t.nine();t.p.transportReset();erhai_battery_init(&t.b);t.i.sdp=true;t.i.pd=false;
      t.i.inputSample=t.i.voltageSample=t.i.enableSample=1;t.i.voltageUV=5000000;
      t.tick();assert(!t.b.queued && t.p.ownsInput && !t.p.ownsVoltage); } // Same ICL is ambiguous: keep intent, no SDP writes.
    { Test t;t.nine();t.p.limit=80;t.i.capacity=8000;t.tick();
      t.ack(PBM_OP_BATTERY_SET,24,0);t.enabled(false);t.tick();assert(t.p.held);
      t.i.capacity=7600;t.tick();assert(!t.b.queued);
      t.i.capacity=7500;t.tick();t.ack(PBM_OP_BATTERY_SET,24,1);assert(t.p.ownsCharge);t.enabled(true);t.tick();assert(!t.p.ownsCharge);
      t.p.limit=0;t.i.capacity=9500;t.tick();assert(!t.b.queued); }
    { Test t;t.nine();t.p.limit=80;t.i.capacity=8000;t.tick();t.ack(PBM_OP_BATTERY_SET,24,0);t.enabled(false);t.tick();
      t.p.transportReset();erhai_battery_init(&t.b);t.p.limit=0;t.i.sdp=true;t.i.pd=false;t.i.inputSample=t.i.enableSample=t.i.voltageSample=1;
      t.i.voltageUV=5000000;t.tick();assert(t.p.pending==ChargePolicy::ResumeCharge);
      t.ack(PBM_OP_BATTERY_SET,24,1);assert(t.p.ownsCharge);t.enabled(true);t.tick();assert(!t.b.queued && !t.p.held && !t.p.ownsCharge); } // Stop hold survives transport loss, no SDP ICL/PDO.
    { Test t;t.nine();t.p.stop=true;t.tick();t.tick();t.tick();t.ack(PBM_OP_USB_SET,5,500000);
      t.input(500000);t.tick();t.tick();t.ack(PBM_OP_BATTERY_SET,25,5000,9);
      t.now+=15000;t.tick();assert(t.p.stage==ChargePolicy::Fault && t.p.restoreFailed);
      t.tick();assert(!t.b.queued && t.p.ownsInput); } // No claimed restore on failed 5V and no voltage change.
    { Test t;t.tick();t.ack(PBM_OP_USB_SET,5,500000);t.input(500000);t.tick();t.tick();
      t.ack(PBM_OP_BATTERY_SET,25,9000,7);
      assert(t.p.stage==ChargePolicy::Limit5 && t.p.ownsVoltage && !t.b.queued);
      t.recover(); } // Failed 9V ACK cannot reuse the cached pre-request 5V measurement.
    { Test t;t.nine();t.p.limit=80;t.i.capacity=8000;t.tick();t.ack(PBM_OP_BATTERY_SET,24,0);
      t.enabled(true);t.tick();t.tick();assert(!t.b.queued && t.p.chargeFailed && !t.p.ownsCharge); }
    { Test t;t.nine();t.p.limit=80;t.i.capacity=8000;t.tick();t.ack(PBM_OP_BATTERY_SET,24,0,-60);
      t.enabled(false);t.tick();t.p.stop=true;t.tick();
      assert(t.p.pending==ChargePolicy::ResumeCharge);t.ack(PBM_OP_BATTERY_SET,24,1);
      assert(t.p.ownsCharge);t.enabled(true);t.tick();assert(!t.p.ownsCharge); }
    { Test t;t.tick();t.p.transportReset();erhai_battery_init(&t.b);t.input(500000);t.tick();
      assert(t.p.ownsInput && t.p.stage==ChargePolicy::RestoreInput);
      t.tick();t.ack(PBM_OP_USB_SET,5,1500000);t.input(1500000);t.tick();assert(!t.p.ownsInput); }
    UsbcPanState pan={1,0,0,0};uint8_t wire[32]={};assert(usbc_pan_next(&pan,wire)==24);
    pbat_put32(wire,USBC_PAN_OWNER);pbat_put32(wire+4,2);pbat_put32(wire+8,0x16);assert(usbc_pan_receive(&pan,wire,32)==UsbcPanNotified);
    testFastChargePaths();
    puts("PASS: fixed-PD, pack FCC unlock, Buck-PPS, Dual SC8547A 2:1 CP, QC 9V, 5V AICL and 80/75 control");
}
