// SPDX-License-Identifier: BSD-2-Clause-Patent
// PMIC GLINK client for the Qualcomm OPLUS battery manager, UCSI PPM, and USBC_PAN port notifications.
// The ADSP service owns the DSP, transport, and charger-domain discovery.
#include "PowerSource.h"
#include "ErhaiPowerBoard.h"
#include "PianoAdspContract.h"
#include "UsbcObservation.h"
#include "PortEvents.h"
#include "UsbcPan.h"
#include "ChargePolicy.h"
#include "PianoDisplayFollow.h"
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <kern/thread.h>

namespace erhaipower {
constexpr uint32_t pdUp = 0x1fffffff;
constexpr unsigned slots = 32;
struct Frame {
    uint32_t epoch, pd, size;
    uint8_t bytes[PIANO_CONTRACT_REQUEST_MAX];
};
struct Runtime {
    IOService *service;
    PianoAdspChannel *channel;
    IOLock *lock;
    bool registered, up, wake;
    uint32_t epoch, head, count, dropped;
    Frame inbox[slots];
};
static Runtime runtime;
static bool portEvents;
static unsigned chargeLimit;
static bool pdStop;
static volatile uint32_t sleepWant, sleepParked, parkForce, wokeFromSleep, displayWoke;
static pianodisplay::Follow displayFollow;
static IOLock *snapshotLock;
static PianoUsbcObservation observation;
static uint32_t observationGeneration;
static uint32_t observationPD;

extern "C" void piano_usbc_observation(PianoUsbcObservation *out) {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    *out = {};
    if (!lock) return;
    uint32_t pd;
    if (piano_qrtr_charger_pd(&pd) != pdUp) return;
    IOLockLock(lock);
    if (runtime.up && pd == observationPD) *out = observation;
    IOLockUnlock(lock);
}

static uint64_t uptimeMs() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}
static void signal() {
    runtime.wake = true;
    IOLockWakeup(runtime.lock, &runtime.wake, true);
}
static void kickWorker() {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    signal();
    IOLockUnlock(lock);
}
static void link(void *, int up) {
    IOLockLock(runtime.lock);
    if (runtime.up != bool(up)) { runtime.up = up; ++runtime.epoch; }
    signal();
    IOLockUnlock(runtime.lock);
}
static void receive(void *, const uint8_t *bytes, uint32_t size) {
    if (!bytes || size < 12 || size > sizeof(Frame::bytes)) return;
    uint32_t owner = pbat_le32(bytes), generation;
    if ((owner != PBM_OWNER && owner != PIANO_CONTRACT_OWNER && !(portEvents && owner == USBC_PAN_OWNER)) ||
        piano_qrtr_charger_pd(&generation) != pdUp) return;
    IOLockLock(runtime.lock);
    if (runtime.up && runtime.count < slots) {
        Frame &f = runtime.inbox[(runtime.head + runtime.count++) % slots];
        f.epoch = runtime.epoch; f.pd = generation; f.size = size;
        memcpy(f.bytes, bytes, size);
    } else ++runtime.dropped;
    signal();
    IOLockUnlock(runtime.lock);
}

struct Session {
    uint32_t epoch, pd, completed;
    uint32_t voltageSample, inputSample, enableSample;
    bool ready, subscribe, awaitingSubscription, readingPdos, attemptedPdos, firstQuery;
    uint64_t deadline, refresh, slowRefresh, contractRefresh;
    PbmState battery;
    PianoChargeContract contract;
    UsbcPanState port;
    ChargePolicy policy;
};
static Session session;

static void flag(const char *key, bool value) {
    runtime.service->setProperty(key, value ? kOSBooleanTrue : kOSBooleanFalse);
}
static void number(const char *key, uint64_t value, unsigned bits = 32) {
    runtime.service->setProperty(key, value, bits);
}
static void clearMeasurements();
static void connector(uint64_t now);
static void reset(uint32_t epoch, uint32_t pd, bool ready) {
    ChargePolicy policy = session.policy;
    policy.transportReset();
    bzero(&session, sizeof(session));
    session.policy = policy;
    session.epoch = epoch; session.pd = pd; session.ready = ready;
    erhai_battery_init(&session.battery);
    piano_contract_init(&session.contract);
    piano_contract_allow_firmware_pdos(&session.contract, 1);
    piano_contract_link(&session.contract, ready);
    session.contract.connector = ERHAI_UCSI_CONNECTOR;
    session.port.enable = ready && portEvents;
    ++observationGeneration;
    session.subscribe = ready; session.firstQuery = true;
    flag("ChargerServiceReady", ready);
    flag("TelemetryValid", false);
    flag("ConnectorStatusKnown", false); flag("AdapterContractKnown", false);
    number("ChannelGeneration", epoch); number("ChargerGeneration", pd);
    number("BatteryFieldsValid", 0);
    clearMeasurements(); connector(uptimeMs());
    flag("FirstQueryQueued", false); flag("FirstScalarReply", false);
    runtime.service->removeProperty("LastValidSampleUptimeMS");
    invalidate();
}
static void field(const char *name, int f, bool isSigned = false) {
    const PbmState &b = session.battery;
    if (!pagani_bm_has(&b, f)) { runtime.service->removeProperty(name); return; }
    if (isSigned) number(name, (uint64_t)(int64_t)b.value[f], 64);
    else number(name, (uint32_t)b.value[f]);
}
static const struct { const char *name; int id; bool signedValue; } measurements[] = {
    {"PackCapacityHundredthPercent", PbmCapacity, false},
    {"PackVoltageUV", PbmVoltage, false},
    {"PackDischargeCurrentUA", PbmCurrent, true},
    {"PackChargeCounterUAH", PbmChargeCounter, false},
    {"PackTemperatureCentiC", PbmTemperature, true},
    {"BatteryStatus", PbmStatus, false},
    {"BatteryHealth", PbmHealth, false},
    {"ChargeType", PbmChargeType, false},
    {"ChargingEnabled", PbmChargeEnable, false},
    {"ExternalOnline", PbmUsbOnline, false},
    {"VBUSMicrovolts", PbmUsbVoltage, false},
    {"IBUSMicroamps", PbmUsbCurrent, true},
    {"USBCurrentMaxUA", PbmUsbCurrentMax, false},
    {"USBInputLimitRaw", PbmUsbInputLimit, false},
    {"USBType", PbmUsbType, false},
    {"USBAdapterType", PbmUsbAdapter, false},
    {"USBRealType", PbmUsbRealType, false},
    {"FirmwareChargeLimitUA", PbmChargeLimit, false},
};
static void clearMeasurements() {
    for (const auto &f : measurements) runtime.service->removeProperty(f.name);
    runtime.service->removeProperty("NetChargeCurrentUA");
}
static void connector(uint64_t now) {
    PianoChargeContract &c = session.contract;
    bool status = piano_contract_status_fresh(&c, now);
    bool known = piano_contract_fresh(&c, now);
    flag("ConnectorStatusKnown", status); flag("AdapterContractKnown", known);
    number("UCSIStage", c.stage); number("UCSIError", (uint32_t)c.last_error);
    number("SourcePDOOrigin", c.pdo_origin);
    number("UCSITimeouts", c.timeouts); number("UCSIReadReplies", c.read_replies);
    number("UCSIStatusUptimeMS", c.updated_ms, 64);
    if (status) {
        flag("USBConnected", c.connected); flag("USBSink", c.connected && c.sink);
        number("USBPowerOperationMode", (c.status_flags >> 16) & 7);
        number("ActiveRDO", c.rdo);
    } else {
        const char *keys[] = {"USBConnected", "USBSink", "USBPowerOperationMode", "ActiveRDO"};
        for (const char *key : keys)
            runtime.service->removeProperty(key);
    }
    if (known) {
        number("ContractMillivolts", c.mv); number("ContractMilliamps", c.ma);
        number("ContractPDOPosition", c.object);
    } else {
        runtime.service->removeProperty("ContractMillivolts"); runtime.service->removeProperty("ContractMilliamps");
        runtime.service->removeProperty("ContractPDOPosition");
    }
    if (status && c.pdos)
        runtime.service->setProperty("SourcePDOs", c.source_pdo, c.pdos*sizeof(c.source_pdo[0]));
    else runtime.service->removeProperty("SourcePDOs");
}
static void sample(uint64_t now) {
    PbmState &b = session.battery;
    number("BatteryFieldsValid", b.valid); number("RefreshCycles", b.cycles_done);
    number("BatteryReplies", b.responses); number("BatteryErrors", b.errors);
    number("BatteryTimeouts", b.timeouts); number("IgnoredBatteryMessages", b.ignored);
    flag("NotificationAcknowledged", b.enabled); number("Notifications", b.notifications);
    for (const auto &f : measurements) field(f.name, f.id, f.signedValue);
    if (pagani_bm_has(&b, PbmCurrent)) number("NetChargeCurrentUA", -(int64_t)b.value[PbmCurrent], 64);
    else runtime.service->removeProperty("NetChargeCurrentUA");
    connector(now);
    bool valid = publish(runtime.service, b, session.contract, now);
    flag("TelemetryValid", valid);
    number("LastRefreshUptimeMS", now, 64);
    if (valid) {
        number("LastValidSampleUptimeMS", now, 64);
    }
}

static void dispatch(const Frame &f, uint64_t now) {
    if (f.epoch != session.epoch || f.pd != session.pd || !session.ready) return;
    PianoChargeContract &c = session.contract;
    if (pbat_le32(f.bytes) == USBC_PAN_OWNER) {
        if (usbc_pan_receive(&session.port, f.bytes, f.size) == UsbcPanNotified) {
            piano_contract_refresh(&c);
            piano_port_publish(f.bytes, f.size);
        }
        return;
    }
    if (pbat_le32(f.bytes) == PIANO_CONTRACT_OWNER) {
        int change = piano_contract_receive(&c, now, f.bytes, f.size);
        if (change == 2 && c.valid && !(c.features & 16u) && c.pdos)
            c.pdo_origin = PIANO_CONTRACT_PDO_FIRMWARE;
        if (change == 2 || change < 0) connector(now);
    } else if (pbat_le32(f.bytes+8) == ERHAI_READ_PDOS) {
        if (session.readingPdos) {
            session.readingPdos = false;
            if (c.stage == PianoContractVerify && !c.wire)
                c.stage_pdos = erhai_source_pdos(f.bytes, f.size, c.stage_pdo);
        }
    } else {
        PbmState &b = session.battery;
        uint32_t responses = b.responses;
        const unsigned field = b.cursor;
        int result = erhai_battery_receive(&b, f.bytes, f.size);
        if ((result == PbmAnswer || result == PbmCycleDone) && b.responses != responses &&
            field < PbmFields && pagani_bm_has(&b, field)) {
            if (field == PbmUsbVoltage) ++session.voltageSample;
            if (field == PbmUsbInputLimit) ++session.inputSample;
            if (field == PbmChargeEnable) ++session.enableSample;
        }
        if (result == PbmEnabled) session.awaitingSubscription = false;
        if (!responses && b.responses) {
            flag("FirstScalarReply", true); number("FirstReplyUptimeMS", now, 64);
            number("FirstReplyProperty", pbat_le32(f.bytes+12)); number("FirstReplyResult", pbat_le32(f.bytes+20));
        }
    }
}

static void pump(uint64_t now, bool suspending) {
    Session &s = session;
    PbmState &b = s.battery;
    PianoChargeContract &c = s.contract;
    uint8_t bytes[PIANO_CONTRACT_REQUEST_MAX];
    if (portEvents && !suspending) {
        uint8_t pending = s.port.pending;
        uint8_t enable = s.port.enable;
        unsigned n = usbc_pan_next(&s.port, bytes);
        if (n && piano_adsp_send(runtime.channel, bytes, n)) {
            s.port.in_flight = 0;
            s.port.pending = pending;
            s.port.enable = enable;
        }
    }
    if (s.subscribe && !suspending) {
        unsigned size = pagani_bm_enable_request(bytes);
        if (piano_adsp_send(runtime.channel, bytes, size)) return;
        s.subscribe = false; s.awaitingSubscription = true; s.deadline = now + 1000;
    }
    if (s.awaitingSubscription) {
        if (now < s.deadline) return;
        s.awaitingSubscription = false;
    }
    const bool dark = displayFollow.dark();
    const bool unplugged = !c.connected && pagani_bm_has(&b, PbmUsbOnline) && !b.value[PbmUsbOnline];
    const bool quietPolicy = s.policy.stage == ChargePolicy::Idle && s.policy.pending == ChargePolicy::None &&
        !s.policy.ownsVoltage && !s.policy.ownsInput && !s.policy.ownsCharge;
    if (!suspending && (now >= s.refresh || !pagani_bm_has(&b, PbmDesign) || !pagani_bm_has(&b, PbmFull))) {
        bool slow = now >= s.slowRefresh || !pagani_bm_has(&b, PbmDesign) || !pagani_bm_has(&b, PbmFull);
        pagani_bm_refresh(&b, slow);
        s.refresh = now + batteryRefreshMs(dark, unplugged, quietPolicy);
        if (slow) s.slowRefresh = now + 60000;
    } else if (suspending && (s.policy.ownsVoltage || s.policy.ownsInput) && now >= s.refresh) {
        pagani_bm_refresh(&b, false);
        s.refresh = now + 100;
    }
    if ((!suspending || s.policy.ownsVoltage) && now >= s.contractRefresh) {
        piano_contract_refresh(&c);
        s.contractRefresh = now + (suspending ? 100 : contractRefreshMs(dark, unplugged, quietPolicy));
    }
    if (now >= s.deadline) {
        if (s.readingPdos) s.readingPdos = false;
        else if (pagani_bm_busy(&b)) pagani_bm_timeout(&b);
    }
    if (b.cycles_done != s.completed) { s.completed = b.cycles_done; sample(now); }
    if (!pagani_bm_busy(&b) && !b.queued && !s.readingPdos) {
        ChargeInput input;
        input.hardwareUA = ERHAI_PD_INPUT_MAX_UA;
        input.known = piano_contract_status_fresh(&c, now) &&
            pagani_bm_has(&b, PbmUsbOnline) && pagani_bm_has(&b, PbmUsbType) &&
            pagani_bm_has(&b, PbmUsbInputLimit) && pagani_bm_has(&b, PbmCapacity);
        input.online = c.connected && c.sink && b.value[PbmUsbOnline];
        input.sdp = b.value[PbmUsbType] == 1;
        input.pd = c.pd;
        input.contractKnown = piano_contract_fresh(&c, now);
        if (input.contractKnown) { input.contractMV = c.mv; input.contractUA = c.ma * 1000; }
        input.contractSample = c.seq;
        input.currentMaxUA = pagani_bm_has(&b, PbmUsbCurrentMax) ? (uint32_t)b.value[PbmUsbCurrentMax] : 0;
        if (piano_contract_fresh(&c, now)) for (unsigned j = 0; j < c.pdos; ++j) {
            uint32_t pdo = c.source_pdo[j];
            if (!(pdo >> 30) && ((pdo >> 10) & 1023) == 180 && (pdo & 1023)) {
                input.fixed9 = true; input.sourceUA = (pdo & 1023) * 10000;
            }
        }
        input.inputKnown = pagani_bm_has(&b, PbmUsbInputLimit);
        input.inputUA = (uint32_t)b.value[PbmUsbInputLimit];
        input.inputSample = s.inputSample;
        input.enableKnown = pagani_bm_has(&b, PbmChargeEnable);
        input.enabled = b.value[PbmChargeEnable] != 0;
        input.enableSample = s.enableSample;
        input.capacity = (uint32_t)b.value[PbmCapacity];
        input.voltageKnown = pagani_bm_has(&b, PbmUsbVoltage);
        input.voltageUV = (uint32_t)b.value[PbmUsbVoltage];
        input.voltageSample = s.voltageSample;
        s.policy.limit = __atomic_load_n(&chargeLimit, __ATOMIC_RELAXED);
        s.policy.stop = __atomic_load_n(&pdStop, __ATOMIC_RELAXED) || suspending;
        s.policy.tick(b, input, now);
        number("PDPolicyStage", s.policy.stage);
        flag("PDRestoreFailed", s.policy.restoreFailed);
        number("PDPendingSetter", s.policy.pending);
        number("PDRequestedInputUA", s.policy.requestedUA);
        flag("PDInputOwned", s.policy.ownsInput);
        flag("PDVoltageOwned", s.policy.ownsVoltage);
        flag("PDChargeHoldOwned", s.policy.ownsCharge);
        flag("PDTransitionFailed", s.policy.failed);
    }
    /* If UCSI lacks GET_PDOS, read the board's source objects between two
     * agreeing connector-status replies. Keep the battery owner serialized. */
    bool verify = !suspending && c.stage == PianoContractVerify && !c.wire && !c.in_flight && !(c.features & 16u);
    if (!verify) s.attemptedPdos = false;
    if (verify && !s.attemptedPdos && !pagani_bm_busy(&b)) {
        pbat_put32(bytes, PBM_OWNER); pbat_put32(bytes+4, PBM_TYPE_REQUEST);
        pbat_put32(bytes+8, ERHAI_READ_PDOS); pbat_put32(bytes+12, 512);
        s.attemptedPdos = true;
        if (!piano_adsp_send(runtime.channel, bytes, 16)) {
            s.readingPdos = true; s.deadline = now + 1000;
        }
    }
    if (!s.readingPdos && (!verify || s.attemptedPdos)) {
        unsigned n = piano_contract_next(&c, now, bytes);
        if (n && piano_adsp_send(runtime.channel, bytes, n)) piano_contract_timeout(&c, now);
    }
    if (!s.readingPdos && (!verify || s.attemptedPdos)) {
        unsigned n = pagani_bm_next(&b, bytes);
        if (n) {
            if (piano_adsp_send(runtime.channel, bytes, n)) pagani_bm_timeout(&b);
            else {
                s.deadline = now + 1000;
                if (s.firstQuery) { s.firstQuery = false; flag("FirstQueryQueued", true); }
            }
        }
    }
}

static void displayChanged(void *, int state) {
    if (state == pianodisplay::kOn) {
        __atomic_store_n(&displayWoke, 1u, __ATOMIC_RELEASE);
        kickWorker();
    }
}

static void worker(void *, wait_result_t) {
    IOLockLock(runtime.lock);
    while (!runtime.registered) IOLockSleep(runtime.lock, &runtime.registered, THREAD_UNINT);
    bool registered = runtime.channel != nullptr;
    IOLockUnlock(runtime.lock);
    if (!registered) {
        // No callbacks are registered. The preparatory worker is the last lock user.
        IOLockFree(runtime.lock);
        bzero(&runtime, sizeof(runtime));
        return;
    }
    for (;;) {
        Frame packet;
        IOLockLock(runtime.lock);
        bool up = runtime.up;
        uint32_t epoch = runtime.epoch, dropped = runtime.dropped;
        IOLockUnlock(runtime.lock);
        uint32_t pd;
        bool ready = piano_qrtr_charger_pd(&pd) == pdUp && up;
        if (session.epoch != epoch || session.pd != pd || session.ready != ready) {
            reset(epoch, pd, ready); flag("PMICChannelUp", up);
        }
        // Drain every queued reply before running deadline/refresh logic so an answer
        // received during or right after s2idle is never spuriously timed out.
        for (;;) {
            IOLockLock(runtime.lock);
            if (!runtime.count || runtime.epoch != epoch || runtime.up != up) {
                IOLockUnlock(runtime.lock);
                break;
            }
            packet = runtime.inbox[runtime.head];
            runtime.head = (runtime.head + 1) % slots;
            --runtime.count;
            IOLockUnlock(runtime.lock);
            if (ready) dispatch(packet, uptimeMs());
        }
        if (__atomic_exchange_n(&wokeFromSleep, 0u, __ATOMIC_ACQUIRE)) {
            session.policy.failed = false;
            if (ready && session.contract.quarantined) {
                piano_contract_link(&session.contract, true);
                session.contract.connector = ERHAI_UCSI_CONNECTOR;
            }
            session.refresh = 0;
            session.slowRefresh = 0;
            session.contractRefresh = 0;
        }
        if (__atomic_exchange_n(&displayWoke, 0u, __ATOMIC_ACQUIRE)) {
            session.refresh = 0;
            session.contractRefresh = 0;
        }
        const bool suspending = __atomic_load_n(&sleepWant, __ATOMIC_ACQUIRE) != 0;
        uint64_t now = uptimeMs();
        if (ready && !(suspending && __atomic_load_n(&sleepParked, __ATOMIC_ACQUIRE))) pump(now, suspending);
        const bool canPark = suspending && (!ready || __atomic_load_n(&parkForce, __ATOMIC_ACQUIRE) ||
            (!session.policy.ownsVoltage && !session.policy.ownsInput &&
             session.policy.pending == ChargePolicy::None && !pagani_bm_busy(&session.battery) &&
             !session.contract.in_flight && !session.readingPdos));
        IOLockLock(runtime.lock);
        if (portEvents && runtime.epoch == session.epoch) {
            observation = piano_usbc_observe(&session.contract, true, ready, now);
            observation.generation = observationGeneration;
            observationPD = session.pd;
        }
        if (canPark) {
            __atomic_store_n(&sleepParked, 1u, __ATOMIC_RELEASE);
            while (__atomic_load_n(&sleepWant, __ATOMIC_ACQUIRE) && runtime.epoch == epoch && runtime.up == up) {
                runtime.wake = false;
                IOLockSleep(runtime.lock, &runtime.wake, THREAD_UNINT);
            }
        } else if (!runtime.count && !runtime.wake) {
            uint64_t deadline;
            const bool busy = suspending || session.contract.stage != PianoContractIdle ||
                session.battery.queued != 0 || (portEvents && (session.port.pending || session.port.in_flight));
            const uint64_t activeDeadline = (session.awaitingSubscription || session.readingPdos ||
                pagani_bm_busy(&session.battery)) ? session.deadline : 0;
            const uint64_t sleepStart = uptimeMs();
            const unsigned delay = workerWaitMs(ready, busy, sleepStart, activeDeadline,
                                                session.refresh, session.contractRefresh);
            clock_interval_to_deadline(delay, kMillisecondScale, &deadline);
            IOLockSleepDeadline(runtime.lock, &runtime.wake, deadline, THREAD_UNINT);
            uint64_t wokeAt = uptimeMs();
            if (wokeAt > sleepStart + delay + 1500) {
                uint64_t slept = wokeAt - sleepStart;
                if (session.deadline) session.deadline += slept;
                session.policy.slept(slept);
                PianoChargeContract &c = session.contract;
                if (c.sent_ms) c.sent_ms += slept;
                if (c.command_ms) c.command_ms += slept;
                if (c.poll_ms) c.poll_ms += slept;
                if (c.notify_ms) c.notify_ms += slept;
                if (c.reset_ms) c.reset_ms += slept;
                if (ready && c.quarantined) {
                    piano_contract_link(&c, true);
                    c.connector = ERHAI_UCSI_CONNECTOR;
                }
                session.refresh = 0;
                session.slowRefresh = 0;
                session.contractRefresh = 0;
            }
        }
        runtime.wake = false;
        IOLockUnlock(runtime.lock);
        if (dropped) number("DroppedMessages", dropped);
    }
}
static bool start(IOService *service) {
    if (runtime.service) return false;
    runtime.lock = IOLockAlloc();
    if (!runtime.lock) return false;
    uint32_t events = 1;
    PE_parse_boot_argn("erhai-port-events", &events, sizeof(events));
    portEvents = events != 0;
    PE_parse_boot_argn("erhai-charge-limit", &chargeLimit, sizeof(chargeLimit));
    if (!ChargePolicy::validLimit(chargeLimit)) chargeLimit = 0;
    runtime.service = service;
    flag("ChargerServiceReady", false); flag("TelemetryValid", false); flag("PMICChannelUp", false);
    thread_t th;
    if (kernel_thread_start(worker, nullptr, &th) != KERN_SUCCESS) {
        IOLockFree(runtime.lock); bzero(&runtime, sizeof(runtime)); return false;
    }
    thread_deallocate(th);
    static const PianoAdspClient client = {link, receive};
    PianoAdspChannel *ch = piano_adsp_channel(ERHAI_PMIC_CHANNEL, 1024, 8, 0, &client, nullptr);
    if (ch) service->retain();
    IOLockLock(runtime.lock);
    runtime.channel = ch; runtime.registered = true;
    IOLockWakeup(runtime.lock, &runtime.registered, true);
    IOLockUnlock(runtime.lock);
    if (!ch) return false;
    __atomic_store_n(&snapshotLock, runtime.lock, __ATOMIC_RELEASE);
    displayFollow.start(displayChanged, nullptr);
    static IOPMPowerState states[2] = {
        {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    service->PMinit();
    if (auto *plat = IOService::getPlatform()) plat->PMRegisterDevice(service->getProvider(), service);
    if (service->registerPowerDriver(service, states, 2) == kIOReturnSuccess) service->changePowerStateTo(1);
    service->registerService();
    return true;
}
}

class ErhaiPower : public IOService {
    OSDeclareDefaultStructors(ErhaiPower)
    bool pmArmed = false;
public:
    void stop(IOService *provider) override {
        __atomic_store_n(&erhaipower::pdStop, true, __ATOMIC_RELAXED);
        erhaipower::kickWorker();
        PMstop();
        IOService::stop(provider);
    }
    void systemWillShutdown(IOOptionBits specifier) override {
        __atomic_store_n(&erhaipower::pdStop, true, __ATOMIC_RELAXED);
        erhaipower::kickWorker();
        IOService::systemWillShutdown(specifier);
    }
    IOReturn setPowerState(unsigned long state, IOService *) override {
        if (state == 0) {
            pmArmed = true;
            __atomic_store_n(&erhaipower::sleepParked, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&erhaipower::parkForce, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&erhaipower::sleepWant, 1u, __ATOMIC_RELEASE);
            erhaipower::kickWorker();
            for (unsigned i = 0; i < 80; ++i) {
                if (__atomic_load_n(&erhaipower::sleepParked, __ATOMIC_ACQUIRE)) break;
                IOSleep(10);
            }
            if (!__atomic_load_n(&erhaipower::sleepParked, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&erhaipower::parkForce, 1u, __ATOMIC_RELEASE);
                erhaipower::kickWorker();
                for (unsigned i = 0; i < 10; ++i) {
                    if (__atomic_load_n(&erhaipower::sleepParked, __ATOMIC_ACQUIRE)) break;
                    IOSleep(10);
                }
            }
        } else if (pmArmed) {
            __atomic_store_n(&erhaipower::wokeFromSleep, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&erhaipower::parkForce, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&erhaipower::sleepWant, 0u, __ATOMIC_RELEASE);
            erhaipower::kickWorker();
        }
        return kIOPMAckImplied;
    }
    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        OSNumber *n = dict ? OSDynamicCast(OSNumber, dict->getObject("erhai-charge-limit")) : nullptr;
        if (!n || !erhaipower::ChargePolicy::validLimit(n->unsigned64BitValue()) || n->unsigned64BitValue() > 80)
            return kIOReturnBadArgument;
        __atomic_store_n(&erhaipower::chargeLimit, n->unsigned32BitValue(), __ATOMIC_RELAXED);
        erhaipower::kickWorker();
        return kIOReturnSuccess;
    }
    bool start(IOService *provider) override {
        return IOService::start(provider) && erhaipower::start(this);
    }
};
OSDefineMetaClassAndStructors(ErhaiPower, IOService)
