// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <string>
#include <sys/types.h>

void startIdleDisplayMonitor();
void kickIdleDisplayMonitor();
bool idleDisplayPeerAllowed(uid_t uid, pid_t pid, uint32_t audit, const std::string &path);
int idleDisplayMode(bool &available);
const char *setIdleDisplayMode(int mode); // nullptr on success, otherwise an IPC error code

std::string claimIdleLock(uid_t uid, pid_t pid, uint32_t audit, const std::string &path);

// Implemented in opd-unlockd.mm: evaluates Plan B Hot Curtain Lock via shared OPDCurtainPolicy.
void evaluateCurtainForIdle(uint32_t expectedUid,
                            bool screenOff,
                            bool hwClear,
                            uint64_t wakeAgeSec,
                            uint64_t hidIdleSec,
                            uint64_t inputAgeSec,
                            bool &outCurtainLocked,
                            bool &outShouldAutoOff,
                            uint64_t &outSecondsLeft);

// Implemented in opd-unlockd.mm: returns current user lockscreen short auto-off preference
// (0 = System/default, or 5/10/15/30s).
uint32_t currentLockIdleAutoOffSec();
