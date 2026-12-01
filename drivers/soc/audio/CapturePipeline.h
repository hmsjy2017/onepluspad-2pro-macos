// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>
#include "AudioSequence.h"
#include "PianoAdspContract.h"
class IOService;
namespace erhaicapture {
// The single adsp_apps worker owns graph state. Only the codec operation runs on a thread call.
bool initialize(IOService *service, IOLock *lock, PianoAdspChannel *channel, void (*notifyLocked)());
void requestLocked(bool input);
void suspendLocked(bool suspending);
unsigned popLocked(int16_t *stereo, unsigned frames);
void controlLocked(int level, int mute);
bool needsStartLocked();
bool active();
bool commandPending();
bool usable();
void disconnect(bool down);
void packet(const uint8_t *bytes, unsigned size, const ArAnswer &answer, int kind);
void advance(uint64_t now, bool allowCommand);
}
