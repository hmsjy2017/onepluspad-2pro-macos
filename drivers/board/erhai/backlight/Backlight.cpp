// SPDX-License-Identifier: BSD-2-Clause-Patent
// CoreBrightness interface and software I2C adapted from Leo Zhang's PianoBacklight,
// lenzhang/UniXNU-xiaomipad8pro 3365412ecd7bfe63fd7a7c83e309a25c8bec6119.
// Hardware reference: linux-sm8750 658c139dd9f3f51acd019545febb65f7a7956be2,
// drivers/video/backlight/ktz8866.c (KTZ8868) and sm8750-erhai.dts.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <sys/codesign.h>
#include <sys/ubc.h>
#include "BitI2c.h"
#include "ErhaiBacklightBoard.h"

namespace {
using pianobacklight::BitI2c;
using pianobacklight::I2c;

struct Pin {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *regs = nullptr;
    uint32_t original = 0, output = 0, released = 0;
    bool owned = false;

    void write(unsigned word, uint32_t value) {
        regs[word] = value;
        __builtin_arm_dsb(0xf);
    }
    bool acquire(unsigned number) {
        IODeviceMemory *memory = IODeviceMemory::withRange(kTlmm + number * 0x1000ULL, 4096);
        if (!memory) return false;
        map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        if (!map) return false;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        original = regs[0];
        output = regs[1] & 2;
        // The other TLMM owns an eGPIO pin when its AP enable bit is clear.
        if ((original & (1u << 11)) && !(original & (1u << 12))) return false;
        released = (original & ~0x23fu) | 3;
        write(0, released);
        write(1, 0);
        owned = true;
        return true;
    }
    void line(bool high) { write(0, high ? released : released | (1u << 9)); }
    bool high() const { return regs[1] & 1; }
    void close() {
        if (owned) {
            write(0, released);
            write(1, output);
            write(0, original);
            owned = false;
        }
        OSSafeReleaseNULL(map);
        regs = nullptr;
    }
};

struct Lamp {
    Pin sda, scl;
    BitI2c bus;
    struct State { unsigned code; uint8_t control, sinks; bool on() const { return (control & 1) && (sinks & 0x40) && (sinks & 0x3f); } };
    bool acquire(unsigned i) {
        if (!sda.acquire(kPins[i][0]) || !scl.acquire(kPins[i][1])) return false;
        bus.configure({this,
            [](void *ctx, bool high) { static_cast<Lamp *>(ctx)->sda.line(high); },
            [](void *ctx, bool high) { static_cast<Lamp *>(ctx)->scl.line(high); },
            [](void *ctx) { return static_cast<Lamp *>(ctx)->sda.high(); },
            [](void *ctx) { return static_cast<Lamp *>(ctx)->scl.high(); },
            [](void *, unsigned us) { IODelay(us); }}, 5, 2000);
        return true;
    }
    void close() { scl.close(); sda.close(); }
    bool write(uint8_t reg, uint8_t value) {
        const uint8_t tx[] = {reg, value};
        return bus.write(kAddress, tx, sizeof(tx)) == I2c::ok;
    }
    bool read(uint8_t reg, uint8_t &value) {
        return bus.writeRead(kAddress, &reg, 1, &value, 1) == I2c::ok;
    }
    bool state(State &s) {
        uint8_t lo, hi;
        if (!read(0x01, s.control) || !read(0x08, s.sinks) || !read(0x04, lo) || !read(0x05, hi))
            return false;
        s.code = (unsigned(hi) << 3) | (lo & 7);
        return true;
    }
};

unsigned nearest(uint32_t value, bool byCode) {
    unsigned first = kMinLevel, last = kLastLevel;
    auto at = [byCode](unsigned n) -> uint32_t { return byCode ? kPanel[n].code : kPanel[n].nits; };
    if (value <= at(first)) return first;
    if (value >= at(last)) return last;
    while (last - first > 1) {
        unsigned mid = (first + last) / 2;
        if (at(mid) < value) first = mid;
        else last = mid;
    }
    return value - at(first) <= at(last) - value ? first : last;
}
uint32_t milli(uint32_t fixed) { return (uint64_t(fixed) * 1000 + 32768) >> 16; }

class NativeProperties {
 public:
  explicit NativeProperties(IOService &service) : service_(service), fields_(OSDictionary::withCapacity(6)) {}
  ~NativeProperties() { OSSafeReleaseNULL(fields_); }

  bool range(const char *key, uint32_t min, uint32_t max, uint32_t value)
  {
    OSDictionary *range = OSDictionary::withCapacity(3);
    const bool ok = fields_ && range && put(range, "min", min) && put(range, "max", max)
        && put(range, "value", value) && fields_->setObject(key, range);
    OSSafeReleaseNULL(range);
    return ok;
  }
  bool number(const char *key, uint32_t value) { return put(fields_, key, value); }
  bool scalar(const char *key, uint32_t value) { return service_.setProperty(key, uint64_t(value), 32); }
  bool data(const char *key, const void *bytes, unsigned size)
  {
    OSData *data = OSData::withBytes(bytes, size);
    const bool ok = data && service_.setProperty(key, data);
    OSSafeReleaseNULL(data);
    return ok;
  }
  bool commit(const char *key) { return fields_ && service_.setProperty(key, fields_); }

 private:
  static bool put(OSDictionary *dict, const char *key, uint32_t value)
  {
    OSNumber *number = OSNumber::withNumber(uint64_t(value), 32);
    const bool ok = dict && number && dict->setObject(key, number);
    OSSafeReleaseNULL(number);
    return ok;
  }
  IOService &service_;
  OSDictionary *fields_;
};

}  // namespace

class PianoBacklight : public IOService {
    OSDeclareDefaultStructors(PianoBacklight)
    Lamp lamps[2];
    IOLock *lock = nullptr;
    thread_call_t work = nullptr;
    bool ready = false, power = false, systemAwake = true, pmArmed = false;
    bool ambientAllowed = false, ambientEnabled = false, ambientSeen = false;
    unsigned target = 0;
    uint64_t requests = 0;
    uint64_t failures = 0;
    static void applyCall(thread_call_param_t self, thread_call_param_t);
    bool apply(unsigned code, bool on);
    bool publish(unsigned code, bool calibration);
    IOReturn request(bool powerRequest, int64_t value);
    void shutdown();
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setPowerState(unsigned long state, IOService *whatDevice) override;
    IOReturn setProperties(OSObject *properties) override;
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
};
OSDefineMetaClassAndStructors(PianoBacklight, IOService)

bool PianoBacklight::publish(unsigned code, bool calibration) {
    const uint32_t lo = kPanel[kMinLevel].nits, hi = kPanel[kLastLevel].nits;
    const uint32_t nits = code ? kPanel[nearest(code, true)].nits : 0;
    NativeProperties params(*this);
    if (!params.range("brightness", kPanel[kMinLevel].code, kPanel[kLastLevel].code, code) ||
        !params.range("BrightnessMilliNits", milli(lo), milli(hi), milli(nits)) ||
        !params.commit("IODisplayParameters")) return false;
    if (!calibration) return true;
    const uint32_t table[] = {lo, kPanel[(kMinLevel + kLastLevel) / 2].nits, hi};
    NativeProperties props(*this);
    const uint8_t force = 1;
    return props.number("lMinProduct", table[0]) && props.number("lMidProduct", table[1]) &&
        props.number("lMaxProduct", table[2]) && props.number("lMinPanel", table[0]) &&
        props.number("lMidPanel", table[1]) && props.number("lMaxPanel", table[2]) &&
        props.commit("backlight-calibration-parameters") &&
        props.data("backlight-marketing-table", table, sizeof(table)) &&
        props.data("LmaxProduct", &table[2], sizeof(table[2])) &&
        props.scalar("LminProduct", (table[0] + 32768) >> 16) &&
        props.scalar("LmidProduct", (table[1] + 32768) >> 16) &&
        props.data("force-brightness-control", &force, sizeof(force)) &&
        setProperty("backlight-control", true);
}

bool PianoBacklight::apply(unsigned code, bool on) {
    Lamp::State initial[2];
    if (!lamps[0].state(initial[0]) || !lamps[1].state(initial[1])) return false;
    bool ok = true;
    // Writes within an operation go to master then slave, before the panel-wide delay.
    bool transition[2];
    for (unsigned i = 0; i < 2; ++i)
        transition[i] = on ? !initial[i].on() : (initial[i].control & 1) != 0;
    auto write = [&](uint8_t reg, uint8_t value, const bool selected[2]) {
        for (unsigned i = 0; i < 2; ++i)
            if (selected[i] && !lamps[i].write(reg, value)) ok = false;
    };
    if (on && (transition[0] || transition[1])) {
        const uint8_t setup[][2] = {{0x02,0xb3}, {0x03,0xeb}, {0x11,0x76}, {0x15,0xf8}, {0x08,uint8_t(0x40 | kSinks)}};
        for (const auto &setting : setup) {
            write(setting[0], setting[1], transition);
            if (!ok) return false;
        }
    }
    if (!on && (transition[0] || transition[1])) {
        write(0x01, 0, transition);
        if (!ok) return false;
        IOSleep(9);
    }
    const unsigned actual = on ? code : 0;
    bool changed[2];
    for (unsigned i = 0; i < 2; ++i)
        changed[i] = transition[i] || initial[i].code != actual;
    write(0x04, actual & 7, changed);
    if (!ok) return false;
    write(0x05, actual >> 3, changed);
    if (!ok) return false;
    if (on && (transition[0] || transition[1])) {
        IOSleep(15);
        write(0x01, 1, transition);
    }
    if (!on) {
        bool enabled[2] = {initial[0].sinks != 0, initial[1].sinks != 0};
        write(0x08, 0, enabled);
    }
    bool complete = ok;
    for (unsigned i = 0; i < 2; ++i) {
        Lamp::State s{};
        if (!lamps[i].state(s)) { complete = false; continue; }
        setProperty(i == 0 ? "erhai-primary-code" : "erhai-secondary-code", uint64_t(s.code), 32);
        setProperty(i == 0 ? "erhai-primary-control" : "erhai-secondary-control", uint64_t(s.control), 32);
        setProperty(i == 0 ? "erhai-primary-sinks" : "erhai-secondary-sinks", uint64_t(s.sinks), 32);
        // Running lamps keep the ABL's active sink configuration; cold starts use the board wiring.
        const uint8_t expectedSinks = on ? (transition[i] ? uint8_t(0x40 | kSinks) : initial[i].sinks) : 0;
        if (s.code != actual || bool(s.control & 1) != on || s.sinks != expectedSinks)
            complete = false;
    }
    return complete;
}

void PianoBacklight::applyCall(thread_call_param_t arg, thread_call_param_t) {
    auto *self = static_cast<PianoBacklight *>(arg);
    IOLockLock(self->lock);
    const bool active = self->ready, on = self->systemAwake && self->power && self->target != 0;
    const unsigned code = self->target;
    const uint64_t serial = self->requests;
    IOLockUnlock(self->lock);
    if (!active) return;
    const bool done = self->apply(code, on) && self->publish(on ? code : 0, false);
    if (!done) {
        ++self->failures;
        self->setProperty("erhai-backlight-errors", self->failures, 64);
    }
    self->setProperty("erhai-backlight-applied", done);
    self->setProperty("erhai-backlight-request", serial, 64);
}

IOReturn PianoBacklight::setPowerState(unsigned long state, IOService *) {
    if (state == 0) {
        IOLockLock(lock);
        const bool wasReady = ready;
        systemAwake = false;
        pmArmed = true;
        ++requests;
        IOLockUnlock(lock);
        if (work) thread_call_cancel_wait(work);
        if (wasReady) {
            apply(0, false);
            publish(0, false);
        }
    } else {
        IOLockLock(lock);
        const bool resume = pmArmed && ready;
        systemAwake = true;
        if (resume) {
            ++requests;
            thread_call_enter(work);
        }
        IOLockUnlock(lock);
    }
    return kIOPMAckImplied;
}

IOReturn PianoBacklight::request(bool powerRequest, int64_t value) {
    IOLockLock(lock);
    if (!ready) { IOLockUnlock(lock); return kIOReturnNotReady; }
    if (powerRequest) power = value != 0;
    else if (value > 0) target = kPanel[nearest(value > INT32_MAX ? INT32_MAX : uint32_t(value), false)].code;
    else if (value == 0) target = 0;
    else { IOLockUnlock(lock); return kIOReturnBadArgument; }
    if (!powerRequest && ambientAllowed && ambientSeen) {
        ambientEnabled = false;
        setProperty("piano-backlight-auto", false);
    }
    ++requests;
    thread_call_enter(work);
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

IOReturn PianoBacklight::setProperties(OSObject *properties) {
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    const bool autoRequest = dict && dict->getObject("piano-backlight-auto");
    if (!autoRequest && (!dict || !dict->getObject("brightness-nits"))) return IOService::setProperties(properties);
    OSNumber *value = OSDynamicCast(OSNumber, dict->getObject(autoRequest ? "piano-backlight-auto" : "brightness-nits"));
    if (dict->getCount() != 1 || !value || (value->numberOfBits() != 32 && value->numberOfBits() != 64))
        return kIOReturnBadArgument;
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
        proc_t proc = current_proc();
        const char *identity = proc && csproc_get_platform_binary(proc) ? cs_identity_get(proc) : nullptr;
        if (!identity || strcmp(identity, "com.apple.WindowServer")) return kIOReturnNotPrivileged;
    }
    if (autoRequest) {
        if (!ambientAllowed) return kIOReturnUnsupported;
        const uint64_t mode = value->unsigned64BitValue();
        if (mode > 1) return kIOReturnBadArgument;
        IOLockLock(lock);
        ambientEnabled = mode != 0;
        setProperty("piano-backlight-auto", ambientEnabled);
        IOLockUnlock(lock);
        return kIOReturnSuccess;
    }
    return request(false, value->numberOfBits() == 32 ? int32_t(value->unsigned32BitValue()) : int64_t(value->unsigned64BitValue()));
}

IOReturn PianoBacklight::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) {
    if (name && name->isEqualTo("PianoBacklightAmbient")) {
        if (!ambientAllowed) return kIOReturnUnsupported;
        const intptr_t level = reinterpret_cast<intptr_t>(p1);
        if (level < -1 || level > 1000) return kIOReturnBadArgument;
        IOLockLock(lock);
        if (ready && ambientEnabled && level >= 0) {
            ambientSeen = true;
            const unsigned code = (level * kPanel[kLastLevel].code + 500) / 1000;
            target = code < kPanel[kMinLevel].code ? kPanel[kMinLevel].code : code;
            setProperty("piano-backlight-ambient-permille", uint64_t(level), 32);
            setProperty("piano-backlight-ambient-lux", uint64_t(uintptr_t(p3)), 32);
            ++requests;
            thread_call_enter(work);
        } else if (level == -1) {
            removeProperty("piano-backlight-ambient-permille");
            removeProperty("piano-backlight-ambient-lux");
        }
        IOLockUnlock(lock);
        return kIOReturnSuccess;
    }
    if (name && name->isEqualTo("PianoBacklightNits")) return request(false, int32_t(uintptr_t(p1)));
    if (name && name->isEqualTo("PianoBacklightDisplay")) return request(true, uintptr_t(p1) != 0);
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

bool PianoBacklight::start(IOService *provider) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("piano-backlight", &enabled, sizeof(enabled)) || enabled != 2) return false;
    if (!IOService::start(provider)) return false;
    unsigned automatic = 0;
    PE_parse_boot_argn("piano-backlight-auto", &automatic, sizeof(automatic));
    ambientAllowed = ambientEnabled = automatic == 1;
    setProperty("piano-backlight-auto", ambientEnabled);
    lock = IOLockAlloc();
    work = thread_call_allocate_with_options(applyCall, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    Lamp::State s[2]{};
    if (!lock || !work || !lamps[0].acquire(0) || !lamps[1].acquire(1) ||
        !lamps[0].state(s[0]) || !lamps[1].state(s[1])) { shutdown(); return false; }
    target = s[0].code ? s[0].code : kPanel[kBootLevel].code;
    power = s[0].on();
    if (!apply(target, power) || !publish(power ? target : 0, true)) { shutdown(); return false; }
    IOLockLock(lock);
    ready = true;
    IOLockUnlock(lock);
    static IOPMPowerState states[2] = {
        {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    PMinit();
    if (auto *plat = IOService::getPlatform()) plat->PMRegisterDevice(provider, this);
    if (registerPowerDriver(this, states, 2) == kIOReturnSuccess) changePowerStateTo(1);
    registerService();
    IOLog("ErhaiBacklight: paired KTZ8868 ready, inherited code %u, display power %u\n", target, unsigned(power));
    return true;
}

void PianoBacklight::shutdown() {
    if (lock) {
        IOLockLock(lock);
        ready = false;
        IOLockUnlock(lock);
    }
    if (work) {
        thread_call_cancel_wait(work);
        thread_call_free(work);
        work = nullptr;
    }
    for (Lamp &lamp : lamps) lamp.close();
}
void PianoBacklight::stop(IOService *provider) { shutdown(); PMstop(); IOService::stop(provider); }
void PianoBacklight::free() {
    shutdown();
    if (lock) { IOLockFree(lock); lock = nullptr; }
    IOService::free();
}
