// SPDX-License-Identifier: BSD-2-Clause-Patent
// Full-duplex capture uses a distinct APM graph and the upper half of the PCM window.
#include <IOKit/IOService.h>
#include "HardwareJobs.h"
#include "CapturePipeline.h"
#include "PianoGpr.h"
#include "PianoPowerContract.h"
#include "Hardware.h"
#include "../audio-input/CaptureHardware.h"

namespace erhaicapture {
using namespace erhai;
namespace {
constexpr unsigned channels=2, periodFrames=240, periodBytes=periodFrames*channels*sizeof(int16_t);
constexpr unsigned slots=16, depth=4, fifoFrames=16384, dataPort=AR_PORT_DATA+1;
static_assert(slots*periodBytes<=pcmDirectionBytes, "capture slots exceed the capture mapping");
enum Phase { Idle, ClockUp, HardwareOn, Graph, HardwareOff, ClockDown };
IOService *service;
IOLock *lock;
PianoAdspChannel *channel;
bool hardwareAvailable;
Phase phase=Idle;
ArMicPlan plan;
ArSeq clocks, graph;
ArPump pump;
uint64_t deadline, lastStats;
uint32_t epoch, openedEpoch, tokenBase;
bool want, suspended, attempted, dspLost, disabled, streaming, clocksHeld;
int16_t fifo[fifoFrames][channels];
unsigned wr, rd, frames, level=100, starts, stops, dropped, prmReleased;
bool mute;

void state(Phase p, const char *label) {
    phase=p;
    service->setProperty("CaptureStartupPhase",label);
}
void startJob(bool on) {
    state(on?HardwareOn:HardwareOff,on?"enabling capture hardware":"disabling capture hardware");
}
void sendStep(ArSeq &s,uint64_t now,bool allow) {
    if(s.state==ArSeqWaiting && now>=deadline) ar_seq_timeout(&s);
    if(!allow) return;
    uint8_t message[GPR_MAX_PACKET];
    unsigned size=ar_seq_next(&s,message,sizeof(message));
    if(size) {
        deadline=now+1000;
        if(piano_adsp_send(channel,message,size)) ar_seq_timeout(&s);
    }
}
void publishFailure(const ArSeq &s) {
    service->setProperty("CaptureLastFailedStep",ar_seq_step_name(&s,s.failed_step));
    service->setProperty("CaptureLastGraphError",s.error,32);
    service->setProperty("CaptureLastDSPStatus",s.error_status,32);
    IOLog("ErhaiAudio: capture failed at %s, error %d, DSP status %#x, undo errors %u\n",
          ar_seq_step_name(&s,s.failed_step),s.error,s.error_status,s.undo_errors);
}
bool uncertain(const ArSeq &s) {
    return s.undo_errors || s.dsp_down || s.timed_out_step>=0;
}
void idle() {
    IOLockLock(lock);
    frames=rd=wr=0;
    IOLockUnlock(lock);
    state(Idle,disabled?"capture unavailable":"idle");
}
void closeClocks() {
    if(dspLost) {
        clocksHeld=false;
        ar_seq_abort(&clocks,ArSeqErrDspDown,1);
        state(ClockDown,"releasing capture PRM votes");
        return;
    }
    if(!pianopower::llccIslandReady()) {
        service->setProperty("CapturePRMHeldForIsland",kOSBooleanTrue);
        idle();
        return;
    }
    clocksHeld=false;
    ar_seq_stop(&clocks);
    state(ClockDown,"releasing capture PRM votes");
}
bool stillWanted() {
    IOLockLock(lock);
    bool keep=!suspended && want && epoch==openedEpoch;
    IOLockUnlock(lock);
    return keep && !disabled;
}
void begin() {
    IOLockLock(lock);
    bool beginNow=needsStartLocked();
    if(beginNow) { openedEpoch=epoch; attempted=true; frames=wr=rd=0; }
    IOLockUnlock(lock);
    if(!beginNow) return;
    if(!preparePcmWindow()) {
        service->setProperty("CaptureStartupPhase","PCM mapping unavailable");
        return;
    }
    ar_mic_defaults(&plan);
    plan.buffer_phys=pcmIova+pcmDirectionBytes;
    plan.buffer_bytes=pcmDirectionBytes;
    // Each opening has its own control and data token bands, including all unwind steps.
    tokenBase=0x20000000u|((openedEpoch&0x1ffffu)<<10);
    if(clocksHeld) {
        startJob(true);
        return;
    }
    unsigned count;
    const ArStep *steps=ar_capture_clock_steps(&count);
    ar_seq_init(&clocks,steps,count,AR_PORT_APM,AR_PORT_PRM,tokenBase,&plan);
    prmReleased=0;
    service->setProperty("CapturePRMAccepted",static_cast<unsigned long long>(0),32);
    service->setProperty("CapturePRMReleased",static_cast<unsigned long long>(0),32);
    state(ClockUp,"requesting capture PRM votes");
}
void startGraph() {
    unsigned count;
    const ArStep *steps=ar_capture_graph_steps(&count);
    ar_seq_init(&graph,steps,count,AR_PORT_APM,AR_PORT_PRM,tokenBase+0x200,&plan);
    streaming=false; pump={};
    state(Graph,"opening microphone and capture graphs");
}
void copyPeriod(const ArAnswer &answer) {
    const unsigned n=answer.data_bytes/(channels*sizeof(int16_t));
    if(!n) return;
    const unsigned offset=pcmDirectionBytes+pump.last_slot*periodBytes+answer.offset;
    void *src=pcmAt(offset);
    dmaInvalidate(src,answer.data_bytes);
    IOLockLock(lock);
    if(!suspended && want && epoch==openedEpoch) {
        unsigned discard=n>(fifoFrames-frames)?n-(fifoFrames-frames):0;
        if(discard) { rd=(rd+discard)%fifoFrames; frames-=discard; dropped+=discard; }
        unsigned first=n<fifoFrames-wr?n:fifoFrames-wr;
        memcpy(fifo[wr],src,first*sizeof(fifo[0]));
        if(n>first) memcpy(fifo,static_cast<const int16_t *>(src)+first*channels,(n-first)*sizeof(fifo[0]));
        wr=(wr+n)%fifoFrames; frames+=n;
    }
    IOLockUnlock(lock);
}
void stats() {
    service->setProperty("CaptureReturnedPeriods",pump.returned,32);
    service->setProperty("CaptureReturnedBytes",pump.returned_bytes,64);
    service->setProperty("CaptureDroppedFIFOFrames",dropped,32);
}
void runGraph(uint64_t now,bool allowCommand) {
    bool wanted=stillWanted();
    if(!wanted && graph.state==ArSeqIdle) ar_seq_abort(&graph,ArSeqErrAbort,0);
    if(graph.state==ArSeqUp && !wanted && (!streaming||!pump.in_flight)) {
        ar_seq_stop(&graph); streaming=false;
    }
    sendStep(graph,now,allowCommand);
    if(graph.state==ArSeqUp && !streaming && wanted) {
        uint64_t addr;
        if(ar_dsp_address(plan.buffer_phys,plan.stream_id,&addr) ||
           ar_pump_init_capture(&pump,addr,graph.handle,dataPort,slots,periodBytes,depth,500)) {
            ar_seq_abort(&graph,ArSeqErrBuild,0); return;
        }
        pump.token_base=0x60000000u|((openedEpoch&0xfffffu)<<4);
        streaming=true; lastStats=0; ++starts;
        service->setProperty("CaptureGraphStarts",starts,32);
        service->setProperty("CaptureDSPHandle",graph.handle,32);
        service->setProperty("CaptureStartupPhase","streaming");
    }
    if(streaming && graph.state==ArSeqUp) {
        uint8_t message[GPR_MAX_PACKET];
        while(wanted) {
            int slot=ar_pump_free_slot(&pump);
            if(slot<0) break;
            // CPU never writes this half after preparing the mapping. Hand clean lines back to the DSP.
            dmaInvalidate(pcmAt(pcmDirectionBytes+unsigned(slot)*periodBytes),periodBytes);
            unsigned n=ar_pump_write(&pump,message,sizeof(message),uint32_t(now));
            if(!n || piano_adsp_send(channel,message,n)) {
                ar_seq_abort(&graph,ArSeqErrAnswer,0); streaming=false; break;
            }
        }
        if(streaming && ar_pump_check(&pump,uint32_t(now))) {
            ar_seq_abort(&graph,ArSeqErrTimeout,0); streaming=false;
        }
        if(now-lastStats>=1000) { stats(); lastStats=now; }
    }
    if(graph.state==ArSeqDown || graph.state==ArSeqFailed) {
        if(graph.error && graph.error!=ArSeqErrAbort) publishFailure(graph);
        if(uncertain(graph)) disabled=true;
        if(graph.state==ArSeqDown) service->setProperty("CaptureGraphStops",++stops,32);
        stats(); streaming=false; startJob(false);
    }
}
}
bool initialize(IOService *owner,IOLock *sharedLock,PianoAdspChannel *ch,void (*notify)()) {
    service=owner; lock=sharedLock; channel=ch;
    hardwareAvailable=initializeHardwareJobs(lock,notify);
    if(!hardwareAvailable) { disabled=true; service->setProperty("CaptureStartupPhase","hardware work allocation failed"); }
    return hardwareAvailable;
}
void requestLocked(bool input) {
    if(want==input) return;
    want=input; ++epoch; frames=wr=rd=0;
}
void suspendLocked(bool s) {
    if(suspended==s) return;
    suspended=s; ++epoch; frames=wr=rd=0;
    if(!s && want) attempted=false;
}
unsigned popLocked(int16_t *dst,unsigned count) {
    if(!want || suspended) return 0;
    unsigned n=count<frames?count:frames;
    if(!n) return 0;
    unsigned first=n<fifoFrames-rd?n:fifoFrames-rd;
    if(first) memcpy(dst,fifo[rd],first*sizeof(fifo[0]));
    if(n>first) memcpy(dst+first*channels,fifo,(n-first)*sizeof(fifo[0]));
    rd=(rd+n)%fifoFrames; frames-=n;
    if(mute) bzero(dst,n*sizeof(fifo[0]));
    else if(level!=100) for(unsigned i=0;i<n*channels;++i) dst[i]=int(dst[i])*int(level)/100;
    return n;
}
void controlLocked(int gain,int muted) {
    if(gain>=0) level=gain>100?100:gain;
    if(muted>=0) mute=muted!=0;
}
bool needsStartLocked() { return !suspended && want && (!attempted || openedEpoch!=epoch); }
bool active() { return phase!=Idle; }
bool commandPending() {
    return ((phase==ClockUp || phase==ClockDown) && clocks.state==ArSeqWaiting) ||
           (phase==Graph && graph.state==ArSeqWaiting);
}
bool usable() { return hardwareAvailable && !disabled && !dspLost; }
void disconnect(bool down) {
    disabled=true;
    dspLost=down;
    clocksHeld=false;
    if(phase==Graph) { ar_seq_abort(&graph,ArSeqErrDspDown,down); streaming=false; }
    if(phase==ClockUp || phase==ClockDown) ar_seq_abort(&clocks,ArSeqErrDspDown,down);
}
void packet(const uint8_t *bytes,unsigned size,const ArAnswer &a,int kind) {
    if(phase==Graph && streaming && a.opcode==AR_OP_READ_DONE) {
        if(a.dst_port!=dataPort || a.token<pump.token_base || a.token-pump.token_base>=slots) return;
        if(kind!=ArReadDone || ar_pump_done(&pump,&a)<0) {
            ar_seq_abort(&graph,ArSeqErrAnswer,0); streaming=false; return;
        }
        if(pump.returned==1) {
            service->setProperty("CaptureFirstReadBytes",a.data_bytes,32);
            service->setProperty("CaptureFirstReadOffset",a.offset,32);
            service->setProperty("CaptureReadDonePayloadBytes",a.payload_bytes,32);
        }
        copyPeriod(a); return;
    }
    ArSeq *s=phase==Graph?&graph:(phase==ClockUp||phase==ClockDown?&clocks:nullptr);
    if(s && s->state==ArSeqWaiting && a.dst_port==s->pending_port && a.token==s->pending_token) {
        bool undo=s->pending_undo;
        unsigned step=undo?s->undo_next:s->done;
        int result=ar_seq_receive(s,bytes,size);
        if(s==&clocks && result!=ArSeqIgnored) {
            service->setProperty("CaptureLastPRMStep",ar_seq_step_name(s,step));
            service->setProperty("CaptureLastPRMStatus",s->last_status,32);
            if(result==ArSeqAdvanced) {
                if(undo) service->setProperty("CapturePRMReleased",++prmReleased,32);
                else service->setProperty("CapturePRMAccepted",s->done,32);
            }
        }
    }
}
void advance(uint64_t now,bool allowCommand) {
    switch(phase) {
    case Idle:
        if(usable()) begin();
        return;
    case ClockUp:
        if(!stillWanted() && clocks.state==ArSeqIdle) ar_seq_abort(&clocks,ArSeqErrAbort,0);
        sendStep(clocks,now,allowCommand);
        if(clocks.state==ArSeqUp) {
            clocksHeld=true;
            if(stillWanted()) startJob(true); else closeClocks();
        } else if(clocks.state==ArSeqFailed) {
            if(clocks.error!=ArSeqErrAbort) publishFailure(clocks);
            if(uncertain(clocks)) disabled=true;
            idle();
        }
        return;
    case HardwareOn: {
        if(!stillWanted() && !hasHardwareAction(captureHardwareOn)) { closeClocks(); return; }
        int result=runHardwareAction(captureHardwareOn,service);
        if(result!=ArLocalPending) {
            service->setProperty("CaptureHardwareOnResult",uint32_t(result),32);
            if(!result && stillWanted()) startGraph();
            else startJob(false);
        }
        return;
    }
    case Graph:
        runGraph(now,allowCommand);
        return;
    case HardwareOff: {
        int result=runHardwareAction(captureHardwareOff,service);
        if(result!=ArLocalPending) {
            service->setProperty("CaptureHardwareOffResult",uint32_t(result),32);
            if(result) {
                disabled=true;
                idle();
                service->setProperty("CaptureStartupPhase","hardware stop unconfirmed; capture votes retained");
            } else closeClocks();
        }
        return;
    }
    case ClockDown:
        sendStep(clocks,now,allowCommand);
        if(clocks.state==ArSeqDown || clocks.state==ArSeqFailed) {
            if(uncertain(clocks)) { disabled=true; publishFailure(clocks); }
            idle();
        }
        return;
    }
}
}
