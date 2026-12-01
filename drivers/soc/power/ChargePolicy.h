// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPLUS ABI, Fixed-PD 9 V, Buck-PPS, QC 9 V, 5 V AICL, pack FCC envelope, and
// opt-in Dual SC8547A 2:1 direct-charge policy.
// Hardware facts: linux-sm8750@658c139dd9f3 (qcom_battmgr.c, erhai_pps.c, sc8547a.c).
#pragma once
#include "BatteryWire.h"
#include "CellEnvelope.h"
#include "Sc8547aPump.h"

namespace erhaipower {

struct ChargeInput {
    bool known=false, online=false, sdp=true, pd=false, fixed9=false;
    bool contractKnown=false, voltageKnown=false, inputKnown=false, enableKnown=false, enabled=false;
    bool ppsEnabled=false, qcEnabled=false, aiclEnabled=false, ppsCpEnabled=false;
    bool dcp=false, hvdcp=false, qualified=false, fccKnown=false;
    uint32_t sourceUA=0, contractUA=0, contractMV=0, currentMaxUA=0, inputUA=0, capacity=0, voltageUV=0;
    uint32_t hardwareUA=0; // Board HAL input-current ceiling, supplied by board.toml.
    uint32_t ppsApdoMA=0, ppsMaxCurrMA=0, ppsTargetMV=8400, ppsStartMV=5500;
    uint32_t ppsStartMA=1000, ppsCableSafeMA=3000, ppsMaxMA=5000, qcTargetMV=9000;
    uint32_t vbatMinMV=3300, vbusCollapseMV=3800, vbusOvpMV=10000;
    uint32_t vbatUV=3850000, fccUA=0, maxFccUA=0;
    int32_t tempCentiC=2500;
    uint32_t voltageSample=0, inputSample=0, enableSample=0, contractSample=0, fccSample=0;
};

struct ChargePolicy {
    enum Stage {
        Idle, Request9, Wait9, RaiseInput, Active, Return5, RestoreInput,
        Limit9, CheckLimit9, Limit5, CheckLimit5, Wait5, CheckRestore, Recover, Fault,
        PpsEnable, PpsVolt, PpsCurr, PpsIcl, PpsAllow, PpsChgEn, PpsFcc,
        PpsCpInit, PpsMos, PpsRamp, PpsActive,
        PpsExitCurr, PpsExitVolt, PpsExitMos, PpsExitAllow, PpsExitDisable, PpsExitPdo, PpsExitUnsuspend
    } stage=Idle;

    enum Setter {
        None, InputFor9, Select9, InputActive, InputFor5, Select5, InputRestore,
        PauseCharge, ResumeCharge,
        SelectQc9, SelectQc5, QcProbe, RerunAicl,
        SetFcc, RestoreFcc, InputUnsuspend, InputSuspend,
        SetPpsEnable, SetPpsVolt, SetPpsCurr, SetPpsIcl, SetPpsAllow, SetPpsChgEn,
        SetPpsCpInit, SetPpsMos,
        ClearPpsCurr, ClearPpsVolt, ClearPpsMos, ClearPpsAllow, ClearPpsEnable, ClearPpsPdo
    } pending=None;

    static constexpr uint32_t transitionUA=500000;
    static constexpr uint64_t transitionMS=15000;
    static constexpr uint64_t ppsRampMS=2000;

    uint32_t savedInput=0, requestedUA=0, lastInput=0, appliedInput=0, pendingValue=0, done=0;
    uint32_t savedFccUA=0, appliedFccUA=0, ppsSetVoltMV=0, ppsSetCurrMA=0, ppsTargetMA=0;
    uint32_t inputMark=0, voltageMark=0, contractMark=0, enableMark=0, fccMark=0;
    bool ownsInput=false, ownsVoltage=false, ownsCharge=false, ownsFcc=false, ownsPps=false;
    bool qcContract=false, qcProbed=false, aiclDone=false, ppsCpInitSent=false, buckSuspended=false;
    bool held=false, stop=false;
    bool failed=false, restoreFailed=false, chargeFailed=false, ppsFailed=false;
    bool recheckInput=false, recheckEnable=false, wasOnline=false;
    unsigned limit=0, previousLimit=0, failedChargeValue=0, ppsLowSamples=0;
    int expectedEnable=-1;
    uint64_t voltageDeadline=0, ppsRampDeadline=0;
    Sc8547aPump *pump=nullptr;

    static bool validLimit(unsigned n) { return n==0 || n==80; }
    static uint32_t lower(uint32_t a,uint32_t b) { return a<b?a:b; }
    static uint32_t clampU32(uint32_t v,uint32_t lo,uint32_t hi) { return v<lo?lo:(v>hi?hi:v); }
    static bool voltage9(const ChargeInput &i) { return i.voltageKnown && i.voltageUV>=7500000 && i.voltageUV<10000000; }
    static bool voltage5(const ChargeInput &i) { return i.voltageKnown && i.voltageUV>=4000000 && i.voltageUV<6000000; }

    static uint32_t budget(const ChargeInput &i) {
        if (!i.known || !i.online || i.sdp) return 0;
        if (i.pd) return lower(i.contractKnown ? i.contractUA : 0, i.hardwareUA);
        return lower(i.currentMaxUA, i.hardwareUA);
    }
    static bool contract9(const ChargeInput &i) { return i.pd && i.contractKnown && i.contractMV==9000 && i.fixed9; }

    static uint32_t ppsSourceMa(const ChargeInput &i) {
        if (!i.ppsEnabled || !i.pd || !i.ppsApdoMA) return 0;
        const uint32_t grant = i.ppsMaxCurrMA ? i.ppsMaxCurrMA : lower(i.ppsCableSafeMA, 3000u);
        return lower(lower(grant, i.ppsApdoMA), lower(i.ppsMaxMA, 5000u));
    }
    static uint32_t nextPpsCurrent(uint32_t cur, uint32_t target) {
        const uint32_t delta = cur > target ? cur - target : target - cur;
        const uint32_t step = delta >= 500 ? 500 : delta >= 300 ? 300 : delta >= 100 ? 100 : 50;
        if (delta < step) return target;
        return cur > target ? cur - step : cur + step;
    }
    static void setterSpec(Setter kind, unsigned &op, unsigned &prop, bool &isInput, bool &isCharge) {
        isInput = kind==InputFor9 || kind==InputActive || kind==InputFor5 || kind==InputRestore ||
                  kind==InputUnsuspend || kind==InputSuspend || kind==SetPpsIcl;
        isCharge = kind==PauseCharge || kind==ResumeCharge || kind==SetPpsChgEn;
        switch (kind) {
        case InputFor9: case InputActive: case InputFor5: case InputRestore:
        case InputUnsuspend: case InputSuspend: case SetPpsIcl:
            op = PBM_OP_USB_SET; prop = PbmPropUsbInputLimit; return;
        case PauseCharge: case ResumeCharge: case SetPpsChgEn:
            op = PBM_OP_BATTERY_SET; prop = PbmPropOplusChargeEnable; return;
        case Select9: case Select5: case ClearPpsPdo:
            op = PBM_OP_BATTERY_SET; prop = ERHAI_BATT_SET_PDO; return;
        case SelectQc9: case SelectQc5: case QcProbe:
            op = PBM_OP_BATTERY_SET; prop = ERHAI_BATT_SET_QC; return;
        case RerunAicl:
            op = PBM_OP_USB_SET; prop = ERHAI_USB_RERUN_AICL; return;
        case SetFcc: case RestoreFcc:
            op = PBM_OP_BATTERY_SET; prop = PbmPropChargeControlLimit; return;
        case SetPpsEnable: case ClearPpsEnable:
            op = PBM_OP_USB_SET; prop = ERHAI_USB_PPS_ENABLE; return;
        case SetPpsVolt: case ClearPpsVolt:
            op = PBM_OP_USB_SET; prop = ERHAI_USB_PPS_VOLT; return;
        case SetPpsCurr: case ClearPpsCurr:
            op = PBM_OP_USB_SET; prop = ERHAI_USB_PPS_CURR; return;
        case SetPpsAllow: case ClearPpsAllow:
            op = PBM_OP_BATTERY_SET; prop = ERHAI_BATT_FASTCHG_ALLOW; return;
        case SetPpsCpInit:
            op = PBM_OP_USB_SET; prop = ERHAI_USB_PPS_CP_INIT; return;
        case SetPpsMos: case ClearPpsMos:
            op = PBM_OP_USB_SET; prop = ERHAI_USB_PPS_MOS_CTRL; return;
        default:
            op = 0; prop = 0; return;
        }
    }

    uint32_t desiredFccUa(const ChargeInput &i, bool wantHold) const {
        if (!i.fccKnown || !i.qualified || !i.maxFccUA || stop || wantHold || !i.online || i.sdp)
            return savedFccUA;
        const uint32_t fcc = packFccUa(i.capacity / 100u, i.tempCentiC / 10, i.vbatUV / 1000u, i.maxFccUA);
        return fcc ? fcc : savedFccUA;
    }

    void disengagePump() {
        if (pump) (void)pump->disengage();
        ppsLowSamples = 0;
    }

    void beginPpsExit() {
        disengagePump();
        stage = PpsExitCurr;
    }
    void beginPpsExitNow(PbmState &b, const ChargeInput &i, uint64_t now) {
        beginPpsExit();
        issue(b, ClearPpsCurr, lower(ppsSetCurrMA ? ppsSetCurrMA : 1000u, 2000u), i, now);
    }

    void transportReset() {
        disengagePump();
        pending=None; recheckInput=ownsInput; recheckEnable=ownsCharge;
        inputMark=voltageMark=contractMark=enableMark=fccMark=0;
        chargeFailed=false; failed=false; expectedEnable=-1;
        if (ownsPps) stage=PpsExitCurr;
        else stage=(ownsInput || ownsVoltage || ownsFcc)?Recover:Idle;
    }

    void slept(uint64_t ms) {
        if (voltageDeadline) voltageDeadline+=ms;
        if (ppsRampDeadline) ppsRampDeadline+=ms;
    }

    bool issue(PbmState &b,Setter kind,uint32_t value,const ChargeInput &i,uint64_t now) {
        if (pending!=None || pagani_bm_busy(&b) || b.queued) return false;
        unsigned op=0, prop=0; bool isInput=false, isCharge=false;
        setterSpec(kind,op,prop,isInput,isCharge);
        if (!op || pagani_bm_set(&b,op,prop,value,unsigned(kind))) return false;
        pending=kind; pendingValue=value; done=b.last_set_done;
        if (isInput) {
            lastInput=value; inputMark=i.inputSample; ownsInput=true;
            if (value==0) buckSuspended=true;
            else if (value==ERHAI_ICL_UNSUSPEND) buckSuspended=false;
        }
        if (isCharge) { enableMark=i.enableSample; ownsCharge=true; expectedEnable=int(value); }
        if (kind==InputActive || kind==SetPpsIcl) requestedUA=value;
        if (kind==Select9 || kind==SelectQc9) { ownsVoltage=true; qcContract=(kind==SelectQc9); }
        if (kind==SetPpsEnable) ownsPps=true;
        if (kind==SetFcc) { if (!ownsFcc) savedFccUA=i.fccUA; ownsFcc=true; fccMark=i.fccSample; }
        if (kind==RestoreFcc) fccMark=i.fccSample;
        if (!isCharge && kind!=QcProbe && kind!=RerunAicl && kind!=SetFcc && kind!=RestoreFcc)
            voltageDeadline=now+transitionMS;
        if (kind==Select9 || kind==Select5 || kind==SelectQc9 || kind==SelectQc5 || kind==ClearPpsPdo) {
            voltageMark=i.voltageSample; contractMark=i.contractSample;
        }
        return true;
    }

    void consume(PbmState &b, uint64_t now) {
        const Setter kind=pending;
        unsigned op=0, prop=0; bool isInput=false, isCharge=false;
        setterSpec(kind,op,prop,isInput,isCharge);
        const bool match=b.last_set.tag==unsigned(kind) && b.last_set.value==pendingValue &&
            b.last_set.opcode==op && b.last_set.property==prop;
        pending=None;
        if (!match || b.last_set_result) {
            if (isCharge && kind!=SetPpsChgEn) { chargeFailed=true; failedChargeValue=pendingValue; recheckEnable=true; return; }
            if (kind==QcProbe || kind==RerunAicl) return;
            if (kind==SetFcc) return;
            if (kind==RestoreFcc) { restoreFailed=true; return; }
            if (ownsPps) {
                ppsFailed=true;
                switch (kind) {
                case ClearPpsCurr: stage=PpsExitVolt; break;
                case ClearPpsVolt: stage=ppsCpInitSent?PpsExitMos:PpsExitAllow; break;
                case ClearPpsMos: stage=PpsExitAllow; break;
                case ClearPpsAllow: stage=PpsExitDisable; break;
                case ClearPpsEnable: stage=PpsExitPdo; break;
                case ClearPpsPdo: ownsPps=false; ownsVoltage=true; stage=buckSuspended?PpsExitUnsuspend:Wait5; break;
                case InputUnsuspend: buckSuspended=false; stage=RestoreInput; break;
                default: beginPpsExit(); break;
                }
                return;
            }
            failed=true;
            if (kind==InputFor5) { restoreFailed=true; stage=CheckLimit5; }
            else if (kind==Select5 || kind==SelectQc5) { restoreFailed=true; stage=Wait5; }
            else if (kind==InputRestore) { restoreFailed=true; stage=CheckRestore; }
            else stage=Recover;
            return;
        }
        if (isInput) appliedInput=pendingValue;
        switch (kind) {
        case InputFor9: stage=CheckLimit9; break;
        case Select9: case SelectQc9: stage=Wait9; break;
        case InputActive: stage=Active; break;
        case InputFor5: stage=CheckLimit5; break;
        case Select5: case SelectQc5: stage=Wait5; break;
        case InputRestore: stage=CheckRestore; break;
        case PauseCharge: case ResumeCharge: recheckEnable=true; break;
        case SetFcc: appliedFccUA=pendingValue; break;
        case RestoreFcc: appliedFccUA=pendingValue; ownsFcc=false; break;
        case SetPpsEnable: stage=PpsVolt; break;
        case SetPpsVolt: ppsSetVoltMV=pendingValue; if (stage==PpsVolt) stage=PpsCurr; break;
        case SetPpsCurr: ppsSetCurrMA=pendingValue; if (stage==PpsCurr) stage=PpsIcl; break;
        case SetPpsIcl: stage=PpsAllow; break;
        case SetPpsAllow: stage=PpsChgEn; break;
        case SetPpsChgEn: recheckEnable=true; stage=PpsFcc; break;
        case SetPpsCpInit: ppsCpInitSent=true; stage=PpsMos; break;
        case SetPpsMos: stage=PpsRamp; ppsRampDeadline=now+ppsRampMS; break;
        case ClearPpsCurr: stage=PpsExitVolt; break;
        case ClearPpsVolt: stage=ppsCpInitSent?PpsExitMos:PpsExitAllow; break;
        case ClearPpsMos: ppsCpInitSent=false; stage=PpsExitAllow; break;
        case ClearPpsAllow: stage=PpsExitDisable; break;
        case ClearPpsEnable: stage=PpsExitPdo; break;
        case ClearPpsPdo: ownsPps=false; ownsVoltage=true; stage=buckSuspended?PpsExitUnsuspend:Wait5; break;
        case InputUnsuspend: buckSuspended=false; if (stage==PpsExitUnsuspend) stage=Wait5; break;
        default: break;
        }
    }

    bool ppsStage() const {
        return stage>=PpsEnable && stage<=PpsExitUnsuspend;
    }

    void tick(PbmState &b,const ChargeInput &i,uint64_t now) {
        if (pending!=None) { if (b.last_set_done==done) return; consume(b,now); }
        if (limit!=previousLimit) { chargeFailed=false; previousLimit=limit; }
        if (!i.known) return;
        if (wasOnline && !i.online) {
            if (pump) pump->detached();
            ownsVoltage=false; ownsPps=false; qcContract=false; qcProbed=false; aiclDone=false; ppsCpInitSent=false;
            recheckInput=ownsInput; recheckEnable=ownsCharge;
            inputMark=i.inputSample; enableMark=i.enableSample;
            failed=false; ppsFailed=false; chargeFailed=false;
            stage=(ownsInput || ownsFcc)?Recover:Idle;
        }
        wasOnline=i.online;
        if (recheckInput && i.online && i.inputKnown && i.inputSample!=inputMark) {
            if (i.inputUA!=lastInput && i.inputUA!=appliedInput) ownsInput=false;
            recheckInput=false;
        }
        if (ownsCharge && i.enableKnown && i.enableSample!=enableMark) {
            held=!i.enabled;
            if (expectedEnable>=0 && i.enabled!=(expectedEnable!=0)) {
                chargeFailed=true; failedChargeValue=unsigned(expectedEnable);
            }
            expectedEnable=-1;
            if (i.enabled) ownsCharge=false;
            recheckEnable=false;
        }
        const bool highVoltCapable = i.pd || i.hvdcp;
        const bool wantHold=limit==80 && i.online && highVoltCapable && !i.sdp && !stop &&
            (held?i.capacity>7500:i.capacity>=8000);
        // Restoring our own disabled charger or pack FCC is allowed; no PDO or
        // input-current write is ever allowed on an SDP.
        if (ownsCharge && !wantHold && i.enableKnown && !recheckEnable && !(chargeFailed && failedChargeValue==1)) {
            if (i.enabled && i.enableSample!=enableMark) { ownsCharge=false; held=false; }
            else if (!i.enabled && i.enableSample!=enableMark) { issue(b,ResumeCharge,1,i,now); return; }
        }
        const bool inFastStage = stage==Active || (stage>=PpsFcc && stage<=PpsActive);
        if (ownsFcc && (!inFastStage || stop || wantHold) && stage<PpsExitCurr) {
            if (!i.sdp && i.online) { issue(b,RestoreFcc,savedFccUA,i,now); return; }
        }
        if (stage==Recover && ownsVoltage && i.voltageSample!=voltageMark && voltage5(i) &&
            (!i.pd || (i.contractKnown && i.contractSample!=contractMark && i.contractMV==5000))) ownsVoltage=false;
        if (stage==Recover && !ownsInput && !ownsVoltage && !ownsFcc) { stage=Idle; restoreFailed=false; }
        if (!i.online || i.sdp) return;

        // PPS exit sequence always runs to completion before Idle/Recover.
        if (stage>=PpsExitCurr && stage<=PpsExitUnsuspend) {
            switch (stage) {
            case PpsExitCurr: issue(b,ClearPpsCurr,lower(ppsSetCurrMA?ppsSetCurrMA:1000u,2000u),i,now); return;
            case PpsExitVolt: issue(b,ClearPpsVolt,5000,i,now); return;
            case PpsExitMos: issue(b,ClearPpsMos,0,i,now); return;
            case PpsExitAllow: issue(b,ClearPpsAllow,0,i,now); return;
            case PpsExitDisable: issue(b,ClearPpsEnable,0,i,now); return;
            case PpsExitPdo: issue(b,ClearPpsPdo,5000,i,now); return;
            case PpsExitUnsuspend: issue(b,InputUnsuspend,ERHAI_ICL_UNSUSPEND,i,now); return;
            default: break;
            }
        }

        // Active PPS session monitoring and ramp.
        if (stage>=PpsEnable && stage<=PpsActive) {
            const uint32_t vbusMv = i.voltageUV / 1000u;
            const uint32_t vbatMv = i.vbatUV / 1000u;
            const CellStep *cell = cellEnvelopeStep(i.capacity / 100u, i.tempCentiC / 10, vbatMv, false);
            const uint32_t srcMa = ppsSourceMa(i);
            if (stop || !srcMa || !cell || vbatMv < i.vbatMinMV ||
                (i.voltageKnown && (vbusMv >= i.vbusOvpMV || (stage>=PpsRamp && vbusMv < i.vbusCollapseMV)))) {
                beginPpsExitNow(b, i, now);
                return;
            }
            const uint32_t pumpCapMa = (i.ppsCpEnabled && pump && pump->masterEngaged)
                ? (pump->slaveEngaged ? 5000u : 4000u) : lower(i.hardwareUA / 1000u, 3000u);
            ppsTargetMA = lower(lower(srcMa, uint32_t(cell->busMa)), pumpCapMa);
            switch (stage) {
            case PpsEnable: issue(b,SetPpsEnable,1,i,now); return;
            case PpsVolt: issue(b,SetPpsVolt,clampU32(i.ppsTargetMV,5000u,i.vbusOvpMV-100u),i,now); return;
            case PpsCurr: issue(b,SetPpsCurr,lower(i.ppsStartMA,ppsTargetMA),i,now); return;
            case PpsIcl: issue(b,SetPpsIcl,lower(i.hardwareUA,ppsTargetMA*1000u),i,now); return;
            case PpsAllow: issue(b,SetPpsAllow,1,i,now); return;
            case PpsChgEn: issue(b,SetPpsChgEn,wantHold?0u:1u,i,now); return;
            case PpsFcc: {
                const uint32_t want = desiredFccUa(i,wantHold);
                if (i.fccKnown && i.qualified && want && want != (ownsFcc ? appliedFccUA : i.fccUA)) {
                    issue(b,SetFcc,want,i,now);
                    return;
                }
                if (i.ppsCpEnabled) { stage=PpsCpInit; issue(b,SetPpsCpInit,1,i,now); return; }
                stage=PpsRamp; ppsRampDeadline=now+ppsRampMS;
                return;
            }
            case PpsCpInit: issue(b,SetPpsCpInit,1,i,now); return;
            case PpsMos: issue(b,SetPpsMos,1,i,now); return;
            case PpsRamp:
                if (!(i.voltageKnown && vbusMv >= i.ppsStartMV)) {
                    if (now >= ppsRampDeadline) { ppsFailed=true; beginPpsExitNow(b, i, now); }
                    return;
                }
                stage=PpsActive;
                [[fallthrough]];
            case PpsActive: {
                if (wantHold) {
                    if (pump && pump->masterEngaged) disengagePump();
                    if (buckSuspended) { issue(b,InputUnsuspend,ERHAI_ICL_UNSUSPEND,i,now); return; }
                    if (!ownsCharge && i.enableKnown && i.enabled && !(chargeFailed && failedChargeValue==0))
                        issue(b,PauseCharge,0,i,now);
                    return;
                }
                if (i.fccKnown && i.qualified) {
                    const uint32_t want = desiredFccUa(i,false);
                    if (want && want != (ownsFcc ? appliedFccUA : i.fccUA)) { issue(b,SetFcc,want,i,now); return; }
                }
                if (ppsSetCurrMA != ppsTargetMA) {
                    const uint32_t nextMa = ppsSetCurrMA > ppsTargetMA ? ppsTargetMA : nextPpsCurrent(ppsSetCurrMA,ppsTargetMA);
                    issue(b,SetPpsCurr,nextMa,i,now);
                    return;
                }
                if (i.ppsCpEnabled && pump) {
                    if (!pump->masterEngaged) {
                        if (!buckSuspended) { issue(b,InputSuspend,0,i,now); return; }
                        int32_t cpVbus=0, cpVbat=0, cpIbus=0, needMv=0;
                        if (!pump->snapshot(cpVbus,cpVbat,cpIbus)) { beginPpsExitNow(b, i, now); return; }
                        const uint32_t entryMv = clampU32(uint32_t((cpVbat * 2 / 100) * 100 + Sc8547aPump::kEntryMarginMv),
                                                          uint32_t(cpVbat * 2 + 100), i.vbusOvpMV - 100u);
                        if (ppsSetVoltMV != entryMv && (cpVbus < int32_t(entryMv) || cpVbus > int32_t(entryMv + 200))) {
                            issue(b,SetPpsVolt,entryMv,i,now);
                            return;
                        }
                        const int rc = pump->engage(needMv);
                        if (rc < 0) { ppsFailed=true; beginPpsExitNow(b, i, now); return; }
                        if (rc > 0 && needMv != 0) {
                            const int32_t stepped = int32_t(ppsSetVoltMV) + (needMv > 0 ? 100 : -100);
                            const uint32_t nextMv = clampU32(uint32_t(stepped), uint32_t(cpVbat * 2 + 100), i.vbusOvpMV - 100u);
                            if (nextMv != ppsSetVoltMV) issue(b,SetPpsVolt,nextMv,i,now);
                        }
                        return;
                    }
                    int32_t totalMa = 0;
                    const int frc = pump->feed(ppsTargetMA, totalMa);
                    if (frc < 0) { ppsFailed=true; beginPpsExitNow(b, i, now); return; }
                    if (frc > 0) { issue(b,InputUnsuspend,ERHAI_ICL_UNSUSPEND,i,now); return; }
                    if (totalMa < 300) {
                        if (++ppsLowSamples >= 4) { disengagePump(); issue(b,InputUnsuspend,ERHAI_ICL_UNSUSPEND,i,now); return; }
                    } else ppsLowSamples = 0;
                }
                return;
            }
            default: break;
            }
        }

        const uint32_t available=budget(i);
        const bool active9Valid = qcContract ? (i.qcEnabled && i.hvdcp && voltage9(i))
                                             : (i.pd && i.fixed9 && contract9(i) && voltage9(i));
        if ((stage==Active || stage==Limit9 || stage==CheckLimit9 || stage==Request9 || stage==Wait9 || stage==RaiseInput) &&
            (stop || (qcContract ? (!i.qcEnabled || !i.hvdcp) : (!i.pd || !i.fixed9)) ||
             (stage==Active && !active9Valid))) stage=Recover;
        if (!i.voltageKnown || !i.inputKnown || recheckInput) return;
        if (stage==Idle && !ownsInput && !ownsVoltage && !ownsFcc && !stop) {
            if (!ppsFailed && i.hardwareUA && ppsSourceMa(i) > 0 && i.inputUA) {
                const CellStep *cell = cellEnvelopeStep(i.capacity / 100u, i.tempCentiC / 10, i.vbatUV / 1000u, false);
                if (cell && (i.vbatUV / 1000u) >= i.vbatMinMV) {
                    savedInput=i.inputUA; appliedInput=0;
                    ppsTargetMA=lower(ppsSourceMa(i), uint32_t(cell->busMa));
                    stage=PpsEnable;
                    issue(b,SetPpsEnable,1,i,now);
                    return;
                }
            }
            if (!i.pd && i.qcEnabled && i.dcp && !i.hvdcp && !qcProbed) {
                qcProbed=true;
                issue(b,QcProbe,0,i,now);
                return;
            }
            if (!i.pd && i.aiclEnabled && i.dcp && !i.hvdcp && !aiclDone) {
                aiclDone=true;
                issue(b,RerunAicl,0,i,now);
                return;
            }
        }
        if (!available) return;

        switch (stage) {
        case Idle:
            if (ownsInput || ownsVoltage || ownsFcc) { stage=Recover; break; }
            if (!stop && !failed && i.pd && i.contractKnown && i.fixed9 && i.sourceUA && i.inputUA) {
                savedInput=i.inputUA; appliedInput=0; qcContract=false;
                requestedUA=lower(i.sourceUA,i.hardwareUA); stage=Limit9;
                issue(b,InputFor9,lower(available,transitionUA),i,now);
            } else if (!stop && !failed && !i.pd && i.qcEnabled && i.hvdcp && i.currentMaxUA && i.inputUA) {
                savedInput=i.inputUA; appliedInput=0; qcContract=true;
                requestedUA=lower(i.currentMaxUA,i.hardwareUA); stage=Limit9;
                issue(b,InputFor9,lower(available,transitionUA),i,now);
            }
            break;
        case Limit9: issue(b,InputFor9,lower(available,transitionUA),i,now); break;
        case CheckLimit9:
            if (i.inputSample!=inputMark && i.inputUA==lastInput) stage=Request9;
            else if (now>=voltageDeadline) { failed=true; stage=Recover; }
            break;
        case Request9:
            if (qcContract) issue(b,SelectQc9,i.qcTargetMV,i,now);
            else issue(b,Select9,9000,i,now);
            break;
        case Wait9:
            if (qcContract) {
                if (i.voltageSample!=voltageMark && voltage9(i)) {
                    requestedUA=available; stage=RaiseInput;
                } else if (now>=voltageDeadline) { failed=true; stage=Recover; }
            } else if (i.voltageSample!=voltageMark && i.contractSample!=contractMark && contract9(i) && voltage9(i)) {
                requestedUA=lower(i.sourceUA,available); stage=RaiseInput;
            } else if (now>=voltageDeadline) { failed=true; stage=Recover; }
            break;
        case RaiseInput:
            if (qcContract ? voltage9(i) : (contract9(i) && voltage9(i)))
                issue(b,InputActive,qcContract ? available : lower(i.sourceUA,available),i,now);
            else stage=Recover;
            break;
        case Active: {
            const uint32_t targetUA = qcContract ? available : lower(i.sourceUA,available);
            if (requestedUA!=targetUA) { issue(b,InputActive,targetUA,i,now); break; }
            if (!wantHold && i.fccKnown && i.qualified) {
                const uint32_t want = desiredFccUa(i,false);
                if (want && want != (ownsFcc ? appliedFccUA : i.fccUA)) issue(b,SetFcc,want,i,now);
            }
            break;
        }
        case Recover:
            if (!ownsInput && !ownsVoltage && !ownsFcc) { stage=Idle; restoreFailed=false; break; }
            if (!ownsVoltage && voltage5(i) && (!i.pd || (i.contractKnown && i.contractMV==5000))) {
                ownsVoltage=false; qcContract=false; stage=ownsInput?RestoreInput:Idle;
            } else if (i.pd || qcContract) {
                if (!ownsInput) { savedInput=i.inputUA; appliedInput=0; }
                stage=Limit5;
            }
            break;
        case Limit5: issue(b,InputFor5,lower(available,transitionUA),i,now); break;
        case CheckLimit5:
            if (i.inputSample!=inputMark && i.inputUA==lastInput) stage=Return5;
            else if (now>=voltageDeadline) { restoreFailed=true; stage=Fault; }
            break;
        case Return5:
            if (qcContract) issue(b,SelectQc5,5000,i,now);
            else if (i.pd) issue(b,Select5,5000,i,now);
            else if (voltage5(i)) { ownsVoltage=false; stage=RestoreInput; }
            break;
        case Wait5:
            if (i.voltageSample!=voltageMark && voltage5(i) &&
                (qcContract || !i.pd || (i.contractKnown && i.contractSample!=contractMark && i.contractMV==5000))) {
                ownsVoltage=false; qcContract=false; stage=RestoreInput;
            } else if (now>=voltageDeadline) { restoreFailed=true; stage=Fault; }
            break;
        case RestoreInput:
            if (buckSuspended) issue(b,InputUnsuspend,ERHAI_ICL_UNSUSPEND,i,now);
            else issue(b,InputRestore,lower(savedInput?savedInput:available,available),i,now);
            break;
        case CheckRestore:
            if (i.inputSample!=inputMark && i.inputUA==lastInput) {
                ownsInput=false; appliedInput=0; stage=Idle; restoreFailed=false;
            } else if (now>=voltageDeadline) { restoreFailed=true; stage=Fault; }
            break;
        case Fault: break; // New transport/attachment observations can reconcile; no blind retry.
        default: break;
        }
        if (pending==None && wantHold && !ownsCharge && i.enableKnown && i.enabled && !(chargeFailed && failedChargeValue==0))
            issue(b,PauseCharge,0,i,now);
    }
};

} // namespace erhaipower
