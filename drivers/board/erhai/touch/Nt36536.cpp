// SPDX-License-Identifier: BSD-2-Clause-Patent
// HID integration derived from PianoTouch, copyright 2026 Leo Zhang and macOS-DroidVM contributors.
// Origin: lenzhang/UniXNU-xiaomipad8pro@2438556c77c90c22c7b76e57eb8b40c44b35f1af
// Register sequence references drivers/input/touchscreen/nt36536 (linux-sm8750
// 658c139dd9f3f51acd019545febb65f7a7956be2) and the XN242 cascade SRAM layout in
// linux0922/UniXNU-erhai@5d1f305549cb2c5376f583e08a628546efca064b.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread.h>
// Shared IRQ dispatcher: lenzhang/UniXNU-xiaomipad8pro@3365412ecd7bfe63fd7a7c83e309a25c8bec6119.
// IRQ and recovery facts: linux-sm8750@91cf63eb6f80c6dec942f7bdc95cb6b031677387,
// arch/arm64/boot/dts/qcom/sm8750-erhai.dts and drivers/input/touchscreen/nt36536.
#include <PianoIrq.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <sys/vnode.h>
#include <sys/proc.h>
#include <libkern/crypto/sha2.h>
#include "ErhaiBoard.h"
#include "TouchGesture.h"
#include "TouchRotation.h"
#include "StylusHid.h"

extern "C" {
int piano_cpuidle_latency_hold(uint32_t max_exit_us);
void piano_cpuidle_latency_release(int handle);
}

using namespace erhai;
using namespace pianotouch;

namespace {
struct LatencyHold {
    int handle;
    explicit LatencyHold(uint32_t maxUs) : handle(piano_cpuidle_latency_hold(maxUs)) {}
    ~LatencyHold() { if (handle >= 0) piano_cpuidle_latency_release(handle); }
};

struct Pin {
    IOMemoryMap *map;
    volatile uint32_t *regs;
    uint32_t control, output, intr;
    bool open(unsigned n, bool readOnly = false) {
        auto *mem = IODeviceMemory::withRange(tlmm + n * stride, stride);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache | (readOnly ? kIOMapReadOnly : 0)) : nullptr;
        OSSafeReleaseNULL(mem);
        if (!map) return false;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        control = regs[0]; output = regs[1] & 2; intr = regs[2];
        return true;
    }
    void configure(unsigned drive, bool out) {
        regs[0] = (control & ~0x3ffu) | (drive << 6) | (unsigned(out) << 9) |
                  ((control & (1u << 11)) ? (1u << 12) : 0u);
    }
    void set(bool high) {
        regs[1] = high ? 2 : 0;
        __builtin_arm_dsb(0xf);
    }
    bool hasDirection(bool out) const {
        const uint32_t ctl = regs[0];
        return !(ctl & (0xfu << 2)) && bool(ctl & (1u << 9)) == out &&
               (!(ctl & (1u << 11)) || (ctl & (1u << 12)));
    }
    void log(unsigned n, const char *name) const {
        if (!map) {
            IOLog("ErhaiTouch: %s GPIO%u unmapped\n", name, n);
            return;
        }
        const uint32_t ctl = regs[0], io = regs[1];
        IOLog("ErhaiTouch: %s GPIO%u ctl=%08x (was %08x) mux=%u oe=%u io=%08x in=%u out=%u\n",
              name, n, ctl, control, (ctl >> 2) & 0xf, (ctl >> 9) & 1, io, io & 1, (io >> 1) & 1);
    }
};

IOBufferMemoryDescriptor *loadImage() {
    auto ctx = vfs_context_kernel();
    vnode_t file = nullptr;
    if (vnode_lookup(firmwarePath, 0, &file, ctx)) return nullptr;
    auto *buf = IOBufferMemoryDescriptor::withCapacity(imageSize, kIODirectionNone);
    bool ok = false;
    if (buf && vnode_isreg(file)) {
        int residual = imageSize;
        auto *data = static_cast<char *>(buf->getBytesNoCopy());
        int err = vn_rdwr(UIO_READ, file, data, imageSize, 0, UIO_SYSSPACE, 0,
                          vfs_context_ucred(ctx), &residual, kernproc);
        if (!err && !residual) {
            SHA256_CTX sha;
            uint8_t hash[32];
            SHA256_Init(&sha);
            SHA256_Update(&sha, data, imageSize);
            SHA256_Final(hash, &sha);
            ok = memcmp(hash, digest, sizeof(hash)) == 0;
        }
    }
    vnode_put(file);
    if (!ok) OSSafeReleaseNULL(buf);
    return buf;
}
}

class ErhaiStylusHID : public IOHIDDevice {
    OSDeclareDefaultStructors(ErhaiStylusHID)
public:
    IOReturn newReportDescriptor(IOMemoryDescriptor **d) const override {
        const auto &desc=pianotouch::stylus::kPenDescriptor;
        *d=IOBufferMemoryDescriptor::withBytes(desc.bytes,desc.length,kIODirectionNone);
        return *d?kIOReturnSuccess:kIOReturnNoMemory;
    }
    OSString *newTransportString() const override{return OSString::withCString("SPI");}
    OSString *newProductString() const override{return OSString::withCString("NT36536 Active Pen");}
    OSNumber *newVendorIDNumber() const override{return OSNumber::withNumber(kVendorId,32);}
    OSNumber *newProductIDNumber() const override{return OSNumber::withNumber(kProductId+1,32);}
    OSNumber *newPrimaryUsagePageNumber() const override{return OSNumber::withNumber(0x0d,32);}
    OSNumber *newPrimaryUsageNumber() const override{return OSNumber::withNumber(2,32);}
};
OSDefineMetaClassAndStructors(ErhaiStylusHID,IOHIDDevice)

class ErhaiTouchHID : public IOHIDDevice {
    OSDeclareDefaultStructors(ErhaiTouchHID)
    Pin bus[4]{}, interrupt{};
    pianoirq::tlmm::Pin irqPin{};
    volatile uint32_t stopping = 0, running = 0, sleepWant = 0, sleepParked = 0, wakeProbe = 0;
    bool configured = false, wide = false, recoveryPending = false, pmArmed = false;
    static void irqThread(void *context, wait_result_t);
    IOWorkLoop *pollLoop = nullptr;
    IOTimerEventSource *pollTimer = nullptr;
    bool pollAdded = false;
    void serviceReport();
    static void pollTick(OSObject *owner, IOTimerEventSource *timer);
    uint64_t edges = 0;
    uint32_t age[10]{};
    Gesture gesture{};
    PatRotation rotation{};
    bool contactsDown = false;
    ErhaiStylusHID *pen=nullptr;
    pianotouch::stylus::NtPen penCodec{};
    uint32_t penWanted=0;
    bool penApplied=false,penKnown=false;
    uint8_t penReport[10]={1};
    uint32_t penAngle=0;
    bool applyPenScan(){
        bool wanted=__atomic_load_n(&penWanted,__ATOMIC_ACQUIRE);
        bool ok=pianotouch::stylus::scanCommand(wanted,
            [&](uint16_t command){word(0x130950,command,2);},
            [&](){uint8_t value;read(0x130950,&value,1);return value;},
            [](unsigned ms){IOSleep(ms);});
        penKnown=true;if(ok)penApplied=wanted;
        setProperty("ErhaiPenScan",penApplied);
        setProperty("ErhaiPenScanError",!ok);
        if(!penApplied)releasePen();
        return ok;
    }
    void releasePen(){
        if(!penReport[1] && !penReport[6] && !penReport[7] && !penReport[8] && !penReport[9])return;
        penReport[1]=0;penReport[6]=penReport[7]=penReport[8]=penReport[9]=0;
        sendPen();
    }
    void sendPen(){
        if(!pen)return;
        auto *data=IOBufferMemoryDescriptor::withBytes(penReport,sizeof(penReport),kIODirectionNone);
        if(data){pen->handleReport(data);data->release();}
    }
    void releaseContacts(){
        releasePen();
        for (unsigned i = 0; i < 10; ++i) age[i] = 0;
        contactsDown = false;
        if (gestureIdle(gesture) && !gesture.buttons && !gesture.modifiers) return;
        GestureOut out{};
        uint64_t ns;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        gestureCancel(gesture, out, ns / 1000000);
        const PatPoint point = pat_rotate(rotation.shown, 0, 0, height, width);
        for (unsigned i = 0; i < out.n; ++i) {
            uint8_t bytes[kMaxReportBytes];
            auto n = pointerReport(out.r[i], point.width, point.height, false, bytes);
            auto *data = IOBufferMemoryDescriptor::withBytes(bytes, n, kIODirectionNone);
            if (data) { handleReport(data); data->release(); }
        }
    }
    IOReturn requestRotation(uint64_t degrees);
    // Mode 0: bound both clock phases independently, including on fast CPUs.
    static constexpr unsigned halfCycleNs = (500000000u + spiMaxHz - 1) / spiMaxHz;
    void begin() { bus[cs-miso].set(false); IODelay(2); }
    void end() { IOPause(halfCycleNs); bus[cs-miso].set(true); IODelay(2); }

    // Physical input samples during the trim address byte, including idle CS.
    // Each bit corresponds to MISO, MOSI, CLK or CS in ascending pin order.
    unsigned seenHigh = 0, seenLow = 0, mismatched = 0;
    void sampleBus(unsigned expectedOutputs) {
        unsigned levels = 0;
        for (unsigned n = 0; n < 4; ++n) levels |= (bus[n].regs[1] & 1u) << n;
        seenHigh |= levels;
        seenLow |= ~levels & 0xf;
        mismatched |= (levels ^ expectedOutputs) & 0xe;
    }
    template<bool trace = false> uint8_t byte(uint8_t tx) {
        uint8_t rx = 0;
        for (unsigned i = 0; i < 8; ++i) {
            bus[mosi-miso].set(tx & 0x80);
            IOPause(halfCycleNs);
            if (trace) sampleBus((tx & 0x80) ? 2 : 0);
            bus[clk-miso].set(true);
            IOPause(halfCycleNs);
            if (trace) sampleBus((tx & 0x80) ? 6 : 4);
            rx = (rx << 1) | (bus[0].regs[1] & 1);
            bus[clk-miso].set(false);
            tx <<= 1;
        }
        return rx;
    }
    void selectPage(uint32_t address) {
        begin(); byte(0xff); byte(address >> 15); byte(address >> 7); end();
    }
    void write(uint32_t addr, const uint8_t *data, unsigned size) {
        selectPage(addr);
        begin(); byte(0x80 | (addr & 0x7f));
        for (unsigned n = 0; n < size; ++n) byte(data[n]);
        end();
    }
    void word(uint32_t addr, uint32_t value, unsigned size = 1) {
        uint8_t data[4];
        for (unsigned i = 0; i < size; ++i) data[i] = value >> (8*i);
        write(addr, data, size);
    }
    void read(uint32_t addr, uint8_t *data, unsigned size) {
        selectPage(addr);
        begin(); byte(addr & 0x7f); byte(0);
        for (unsigned n = 0; n < size; ++n) data[n] = byte(0);
        end();
    }
    static bool readFailed(const char *stage, const uint8_t *data, size_t length) {
        char hex[3*38 + 1]{};
        size_t used = 0;
        for (size_t n = 0; n < length && used + 3 < sizeof(hex); ++n)
            used += snprintf(hex + used, sizeof(hex) - used, "%02x ", data[n]);
        IOLog("ErhaiTouch: %s failed, raw RX %s\n", stage, hex);
        return false;
    }
    void dumpPins() const {
        constexpr const char *names[] = {"MISO","MOSI","CLK","CS"};
        for (unsigned n = 0; n < 4; ++n) bus[n].log(miso + n, names[n]);
        interrupt.log(irq, "IRQ");
        Pin reset{};
        reset.open(panelReset, true);
        reset.log(panelReset, "panel RESET_N");
        OSSafeReleaseNULL(reset.map);
    }
    bool download(const uint8_t *image);
    void report();
    void releaseBus();

public:
    IOReturn setPowerState(unsigned long state, IOService *whatDevice) override;
    IOReturn setProperties(OSObject *properties) override;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2,
                                  void *p3, void *p4) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn newReportDescriptor(IOMemoryDescriptor **d) const override {
        *d = IOBufferMemoryDescriptor::withBytes(kTouchDescriptorDefault.bytes,
                     kTouchDescriptorDefault.length, kIODirectionNone);
        return *d ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newProductString() const override { return OSString::withCString("NT36536 Touch Screen"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(kVendorId, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(kProductId, 32); }
};
OSDefineMetaClassAndStructors(ErhaiTouchHID, IOHIDDevice)

IOReturn ErhaiTouchHID::requestRotation(uint64_t degrees) {
    if (degrees > 270 || !pat_valid(degrees)) return kIOReturnBadArgument;
    lockForArbitration();
    bool published = setProperty(PAT_PROPERTY, degrees, 32);
    if (published) pat_request(&rotation, degrees);
    unlockForArbitration();
    return published ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn ErhaiTouchHID::setProperties(OSObject *properties) {
    auto *dict = OSDynamicCast(OSDictionary, properties);
    if(dict && dict->getObject("ErhaiPenScan")){
        auto *enabled=OSDynamicCast(OSBoolean,dict->getObject("ErhaiPenScan"));
        if(!enabled || dict->getCount()!=1)return kIOReturnBadArgument;
        if(IOUserClient::clientHasPrivilege(current_task(),kIOClientPrivilegeAdministrator)!=kIOReturnSuccess &&
           IOUserClient::clientHasPrivilege(current_task(),"console")!=kIOReturnSuccess)return kIOReturnNotPrivileged;
        __atomic_store_n(&penWanted,enabled->isTrue()?1u:0u,__ATOMIC_RELEASE);
        if (irqPin.ok && !__atomic_load_n(&sleepWant, __ATOMIC_ACQUIRE)) pianoirq::kick(&irqPin.s->gen[irqPin.slot]);
        return kIOReturnSuccess;
    }
    auto *value = dict ? dict->getObject(PAT_PROPERTY) : nullptr;
    if (!value) return IOHIDDevice::setProperties(properties);
    auto *number = OSDynamicCast(OSNumber, value);
    if (!number || dict->getCount() != 1) return kIOReturnBadArgument;
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess &&
        IOUserClient::clientHasPrivilege(current_task(), "console") != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    return requestRotation(number->unsigned64BitValue());
}

IOReturn ErhaiTouchHID::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2,
                                             void *p3, void *p4) {
    if (name && name->isEqualTo(PAT_FUNCTION)) return requestRotation(reinterpret_cast<uintptr_t>(p1));
    return IOHIDDevice::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

bool ErhaiTouchHID::download(const uint8_t *image) {
    // The active GOP panel owns the rails and the shared reset GPIO.
    IOSleep(500);
    word(0x1fb43e, 0x69); IOSleep(5);
    const uint8_t zeros[6]{}, expected[] = {0x15,0x0e,0x00,0x23,0x65,0x03};
    uint8_t id[6];
    write(0x1fb104, zeros, sizeof(zeros));
    // Linux leaves the trim page selected between the dummy write and read.
    sampleBus(8);
    begin();
    uint8_t addressRx = byte<true>(0x04);
    uint8_t dummyRx = byte(0);
    for (auto &v : id) v = byte(0);
    end();
    IOLog("ErhaiTouch: trim %02x %02x %02x %02x %02x %02x\n", id[0],id[1],id[2],id[3],id[4],id[5]);
    // Byte two is unmasked in the silicon trim table.
    if (id[0]!=expected[0] || id[1]!=expected[1] || memcmp(id+3,expected+3,3)) {
        IOLog("ErhaiTouch: trim prefix RX %02x %02x; GPIO48..51 high mask=%x low mask=%x output mismatch=%x\n",
              addressRx, dummyRx, seenHigh, seenLow, mismatched);
        return false;
    }
    uint8_t cascadeMode;
    read(0x1fb12c,&cascadeMode,1);
    if (cascadeMode&1) return readFailed("cascade", &cascadeMode, 1);
    word(0x1fb43e, 0x69); IOSleep(5);
    struct Part { uint32_t addr, offset, size, crc; };
    constexpr Part parts[] = {
        {0,0x250,0x1fe44,0xa6b863ae}, {0x100000,0x22000,0x159f8,0xdf14ad7e},
        {0x1159f8,0,0x100,0}, {0x115af8,0x100,0x100,0}
    };
    for (unsigned i=0; i<2; ++i) {
        uint32_t reg = 0x1fcc30 + 16*i;
        word(reg, parts[i].addr, 3); word(reg+4, parts[i].size-1, 3); word(reg+8, parts[i].crc, 4);
    }
    word(0x1fc825, 0x56);
    for (const auto &part : parts)
        for (unsigned n=0; n<part.size; n+=1024)
            write(part.addr+n, image+part.offset+n, MIN(1024u,part.size-n));
    uint8_t state = 0xff;
    for (unsigned n=0; n<200 && state; ++n) { read(0x1fc825,&state,1); if (state) IOSleep(1); }
    if (state) return readFailed("SRAM copy", &state, 1);
    word(0x130960,0); word(0x130950,0xae); word(0x1fb50d,1);
    for (unsigned n=0; n<11; ++n) {
        IOSleep(10); read(0x130960,&state,1);
        if (state>=0xa0 && state<=0xaf) break;
    }
    if (state<0xa0 || state>0xaf) return readFailed("boot state", &state, 1);
    uint8_t info[38];
    read(0x130978,info,sizeof(info));
    if (unsigned(info[0])+info[1]!=255) return readFailed("firmware info", info, sizeof(info));
    wide = info[12] == 0xf1;
    IOLog("ErhaiTouch: firmware %02x, %u-bit coordinates\n",info[0],wide?16:12);
    IOSleep(35);
    word(0x130950,0x017b,2);
    for (unsigned n=0; n<10; ++n) { IOSleep(10); read(0x130950,&state,1); if (!state) {penKnown=false;applyPenScan();return true;} }
    return readFailed("pen mailbox", &state, 1);
}

void ErhaiTouchHID::report() {
    LatencyHold hold(2000);
    uint8_t frame[120];
    read(0x130900,frame,sizeof(frame));
    // Linux nt36536.c nvt_fw_recovery: six 0x77 bytes request firmware recovery.
    bool recovery = true;
    for (unsigned i = 0; i < 6; ++i) recovery &= frame[i] == 0x77;
    if (recovery) {
        recoveryPending = true;
        // Release every contact before reloading firmware on the same thread.
        bzero(frame, sizeof frame);
    }
    if(penApplied){
        pianotouch::stylus::PenSample sample;
        if(penCodec.decode(frame,sizeof(frame),sample)){
            if(!penReport[1])penAngle=__atomic_load_n(&rotation.requested,__ATOMIC_RELAXED);
            if(sample.axes.flags & pianotouch::stylus::kInRange){
                sample=pianotouch::stylus::mapSensorPen(sample,penAngle);
                pianotouch::stylus::packPenReport(sample,0,penReport,sizeof(penReport));sendPen();
            } else releasePen();
        } else releasePen();
    }
    uint8_t sum=0;
    for (unsigned i=0; i<65; ++i) sum+=frame[i];
    if (sum) return;
    GestureContact contacts[10];
    unsigned count=0, mask=0;
    PatPoint point = pat_rotate(rotation.shown, 0, 0, height, width);
    for (unsigned slot=0; slot<10; ++slot) {
        const auto *p=frame+6*slot;
        unsigned id=p[0]>>3, status=p[0]&7;
        if (!id || id>10 || (status!=1 && status!=2) || (mask & (1u<<(id-1)))) continue;
        int x=wide ? ((p[1]<<8)|p[2])/10 : (p[1]<<4)|(p[3]>>4);
        int y=wide ? ((p[3]<<8)|p[4])/10 : (p[2]<<4)|(p[3]&15);
        if (x>=width || y>=height) continue;
        mask |= 1u<<(id-1);
        if (!contactsDown && !count) pat_latch(&rotation, true);
        point = pat_rotate(rotation.shown, y, width-1-x, height, width);
        contacts[count++]={uint8_t(id),false,point.x,point.y,++age[id-1]};
    }
    for (unsigned i=0; i<10; ++i) if (!(mask & (1u<<i))) age[i]=0;
    contactsDown = count != 0;
    GestureOut out{};
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    gestureUpdate(gesture,contacts,count,ns/1000000,out);
    for (unsigned i=0; i<out.n; ++i) {
        uint8_t bytes[kMaxReportBytes];
        auto n=pointerReport(out.r[i],point.width,point.height,false,bytes);
        auto *data=IOBufferMemoryDescriptor::withBytes(bytes,n,kIODirectionNone);
        if (data) { handleReport(data); data->release(); }
    }
}

// Both execution paths serialize SPI transfers on their sole worker.
void ErhaiTouchHID::serviceReport() {
    if (__atomic_exchange_n(&wakeProbe, 0u, __ATOMIC_ACQUIRE)) {
        LatencyHold hold(2000);
        uint8_t info[38]{};
        read(0x130978, info, sizeof(info));
        if (unsigned(info[0]) + info[1] != 255) recoveryPending = true;
        else penKnown = false;
    }
    if (!recoveryPending) {
        const bool want = __atomic_load_n(&penWanted, __ATOMIC_ACQUIRE);
        if (!penKnown || want != penApplied) {
            if (!applyPenScan()) __atomic_store_n(&penWanted, penApplied, __ATOMIC_RELEASE);
        }
        if (irqPin.latched()) {
            irqPin.mask();
            irqPin.clear();
            ++edges;
            report();
        }
    }
    if (recoveryPending) {
        auto *image = loadImage();
        const bool ok = image && download(static_cast<const uint8_t *>(image->getBytesNoCopy()));
        OSSafeReleaseNULL(image);
        recoveryPending = !ok;
        setProperty("TouchRecoveryFailed", !ok);
    }
}

void ErhaiTouchHID::pollTick(OSObject *owner, IOTimerEventSource *timer) {
    auto *dev = static_cast<ErhaiTouchHID *>(owner);
    if (__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&dev->sleepWant, __ATOMIC_ACQUIRE)) {
        dev->releaseContacts();
        __atomic_store_n(&dev->sleepParked, 1u, __ATOMIC_RELEASE);
        return;
    }
    dev->serviceReport();
    if (!__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE) && !__atomic_load_n(&dev->sleepWant, __ATOMIC_ACQUIRE))
        timer->setTimeoutMS(dev->recoveryPending ? 1500 : 2);
}

// The shared primary handler masks GPIO162; this thread owns all SPI transfers.
void ErhaiTouchHID::irqThread(void *context, wait_result_t) {
    auto *dev = static_cast<ErhaiTouchHID *>(context);
    auto *event = &dev->irqPin.s->gen[dev->irqPin.slot];
    while (!__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE)) {
        const uint32_t seen = pianoirq::generation(event);
        if (__atomic_load_n(&dev->sleepWant, __ATOMIC_ACQUIRE)) {
            dev->irqPin.mask();
            dev->releaseContacts();
            __atomic_store_n(&dev->sleepParked, 1u, __ATOMIC_RELEASE);
            assert_wait((event_t)(uintptr_t)event, THREAD_UNINT);
            if (__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE) ||
                !__atomic_load_n(&dev->sleepWant, __ATOMIC_ACQUIRE) ||
                pianoirq::generation(event) != seen)
                clear_wait(current_thread(), THREAD_AWAKENED);
            thread_block(THREAD_CONTINUE_NULL);
            continue;
        }
        dev->serviceReport();
        if (__atomic_load_n(&dev->sleepWant, __ATOMIC_ACQUIRE)) continue;
        if (dev->irqPin.live()) dev->irqPin.arm();
        if (dev->recoveryPending || !dev->irqPin.live()) {
            // Firmware recovery uses Linux's ESD interval. A failed summary line
            // degrades to latch polling without holding the primary interrupt.
            pianoirq::waitFor(event, seen, dev->recoveryPending ? 1500 : 20);
            continue;
        }
        // No timer in the healthy path. The generation closes the wake-before-wait race.
        assert_wait((event_t)(uintptr_t)event, THREAD_UNINT);
        if (__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&dev->sleepWant, __ATOMIC_ACQUIRE) ||
            pianoirq::generation(event) != seen || dev->irqPin.latched())
            clear_wait(current_thread(), THREAD_AWAKENED);
        thread_block(THREAD_CONTINUE_NULL);
    }
    dev->irqPin.mask();
    __atomic_store_n(&dev->running, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

IOReturn ErhaiTouchHID::setPowerState(unsigned long state, IOService *) {
    if (state == 0) {
        pmArmed = true;
        __atomic_store_n(&sleepParked, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&sleepWant, 1u, __ATOMIC_RELEASE);
        if (pollAdded) {
            pollLoop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *dev = static_cast<ErhaiTouchHID *>(owner);
                dev->pollTimer->cancelTimeout();
                dev->releaseContacts();
                __atomic_store_n(&dev->sleepParked, 1u, __ATOMIC_RELEASE);
                return kIOReturnSuccess;
            }, this);
        } else if (irqPin.ok) {
            irqPin.mask();
            pianoirq::kick(&irqPin.s->gen[irqPin.slot]);
            for (unsigned i = 0; i < 60; ++i) {
                if (__atomic_load_n(&sleepParked, __ATOMIC_ACQUIRE)) break;
                IOSleep(10);
            }
        }
    } else if (pmArmed) {
        __atomic_store_n(&wakeProbe, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&sleepWant, 0u, __ATOMIC_RELEASE);
        if (pollAdded) {
            pollLoop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *dev = static_cast<ErhaiTouchHID *>(owner);
                dev->pollTimer->setTimeoutMS(2);
                return kIOReturnSuccess;
            }, this);
        } else if (irqPin.ok) {
            pianoirq::kick(&irqPin.s->gen[irqPin.slot]);
        }
    }
    return kIOPMAckImplied;
}

void ErhaiTouchHID::releaseBus() {
    __atomic_store_n(&stopping, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&sleepWant, 0u, __ATOMIC_RELEASE);
    if (pollAdded) {
        pollTimer->cancelTimeout();
        pollLoop->removeEventSource(pollTimer);
        pollAdded = false;
    }
    OSSafeReleaseNULL(pollTimer);
    OSSafeReleaseNULL(pollLoop);
    if (irqPin.ok) {
        pianoirq::kick(&irqPin.s->gen[irqPin.slot]);
        while (__atomic_load_n(&running, __ATOMIC_ACQUIRE)) IOSleep(1);
        irqPin.mask();
        // The shared dispatcher retains its slot storage for the life of the kernel.
        __atomic_store_n(&irqPin.s->gpio1[irqPin.slot], 0u, __ATOMIC_RELEASE);
        irqPin.ok = false;
    }
    if(pen){releasePen();pen->terminate(kIOServiceSynchronous);pen->release();pen=nullptr;}
    if (configured) {
        interrupt.regs[2]=interrupt.intr;
        interrupt.regs[0]=interrupt.control;
        for (auto &pin : bus) { pin.regs[2]=pin.intr; pin.regs[1]=pin.output; pin.regs[0]=pin.control; }
        configured=false;
    }
    OSSafeReleaseNULL(interrupt.map);
    for (auto &pin : bus) OSSafeReleaseNULL(pin.map);
}

bool ErhaiTouchHID::start(IOService *provider) {
    auto *img=loadImage();
    if (!img) { IOLog("ErhaiTouch: missing or invalid %s\n",firmwarePath); return false; }
    bool ready=interrupt.open(irq);
    for (unsigned i=0; ready && i<4; ++i) ready=bus[i].open(miso+i);
    if (ready) {
        configured=true;
        // Claim the GPIO mux as inputs, preload CS inactive first, then enable outputs.
        for (unsigned i=0; i<4; ++i) {
            bus[i].configure(i%2?1:2,false);
            // GPIO48..51 carry SPI, never an interrupt in this driver.
            bus[i].regs[2] = bus[i].intr & ~0x81u;
        }
        __builtin_arm_dsb(0xf);
        bus[cs-miso].set(true); bus[clk-miso].set(false); bus[mosi-miso].set(false);
        bus[cs-miso].configure(1,true);
        bus[clk-miso].configure(2,true);
        bus[mosi-miso].configure(1,true);
        interrupt.configure(3,false);
        __builtin_arm_dsb(0xf);
        ready = interrupt.hasDirection(false);
        for (unsigned i=0; i<4; ++i) ready &= bus[i].hasDirection(i!=0);
        if (ready) ready=download(static_cast<const uint8_t *>(img->getBytesNoCopy()));
        else IOLog("ErhaiTouch: GPIO mux/direction readback failed\n");
    }
    img->release();
    if (!ready) { dumpPins(); releaseBus(); IOLog("ErhaiTouch: controller startup failed\n"); return false; }
    interrupt.regs[2]=(interrupt.intr & ~0x1fu) | 0x1a;
    interrupt.regs[3]=0;
    gesture.cfg.minFrames=1;
    setProperty(PAT_PROPERTY, 0ULL, 32);
    setProperty("Built-In",true);
    if (!IOHIDDevice::start(provider)) { releaseBus(); return false; }
    pen=new ErhaiStylusHID;
    if(!pen || !pen->init()){OSSafeReleaseNULL(pen);releaseBus();IOHIDDevice::stop(provider);return false;}
    if(!pen->attach(this)){OSSafeReleaseNULL(pen);releaseBus();IOHIDDevice::stop(provider);return false;}
    if(!pen->start(this)){pen->detach(this);OSSafeReleaseNULL(pen);releaseBus();IOHIDDevice::stop(provider);return false;}
    pen->registerService();
    static IOPMPowerState states[2] = {
        {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    PMinit();
    if (auto *plat = IOService::getPlatform()) plat->PMRegisterDevice(provider, this);
    if (registerPowerDriver(this, states, 2) == kIOReturnSuccess) changePowerStateTo(1);
    char why[160]{};
    if (!irqPin.open("ErhaiTouch", irq, reinterpret_cast<uintptr_t>(interrupt.regs),
                     pianoirq::tlmm::Trigger::falling, why, sizeof why)) {
        IOLog("ErhaiTouch: IRQ setup failed: %s; falling back to 2 ms polling\n", why);
        // open() leaves the pin masked with raw-status latching enabled.
        pollLoop = IOWorkLoop::workLoop();
        pollTimer = IOTimerEventSource::timerEventSource(this, pollTick);
        pollAdded = pollLoop && pollTimer && pollLoop->addEventSource(pollTimer) == kIOReturnSuccess;
        if (!pollAdded) {
            IOLog("ErhaiTouch: polling worker setup failed\n");
            PMstop(); releaseBus(); IOHIDDevice::stop(provider); return false;
        }
        pollTimer->setTimeoutMS(2);
        return true;
    }
    thread_t worker = nullptr;
    running = 1;
    if (kernel_thread_start(irqThread, this, &worker) != KERN_SUCCESS) {
        running = 0;
        PMstop(); releaseBus(); IOHIDDevice::stop(provider); return false;
    }
    thread_deallocate(worker);
    return true;
}
void ErhaiTouchHID::stop(IOService *provider) {
    PMstop();
    releaseBus();
    IOHIDDevice::stop(provider);
}
