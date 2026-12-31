// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): how a camera stream ends when several ask for it, and when a start may use one that runs. No kernel
// dependency: tests/camera_stop_host_test.cpp builds this file too.
//
// The teardown takes away what the thread of the stream uses: the clocks of the registers it reads, and the ring. So the thread is waited
// for, however long it takes. The lock is given away meanwhile. An app, the screen that goes dark and the console may all wait for the
// same stream, and the first of them may have started the next one before the others look again. That one is not theirs to stop.
#ifndef OPD2515_CAMERA_STOP_H
#define OPD2515_CAMERA_STOP_H

#include <stdint.h>

namespace opd2515_cam_stop {

constexpr uint32_t kRestMs = 2u;

// `port`, always with the lock held:
//   running()      there is a stream
//   number()       which one, another one after each start
//   threadRuns()   its thread has not ended yet
//   ask()          tells the thread to end
//   rest(n)        gives the lock away for kRestMs and takes it again, the n-th time
//   tearDown()     afterwards there is no stream
template <class Port>
inline void stopStream(Port &port) {
    if (!port.running()) return;
    const uint32_t no = port.number();
    port.ask();
    for (uint32_t n = 1u; port.running() && port.number() == no; ++n) {
        if (!port.threadRuns()) {
            port.tearDown();
            return;
        }
        port.rest(n);
    }
}

// Before a start. True: the stream that is wanted runs already, and goes on. False: there is none now. One that somebody else is stopping
// does not go on. And in `port`:
//   wanted()       it is the right camera in the right mode
//   stopping()     its thread has been told to end
template <class Port>
inline bool goesOn(Port &port) {
    while (port.running()) {
        if (port.wanted() && !port.stopping()) return true;
        stopStream(port);
    }
    return false;
}

// When the log says that somebody still waits: after 0.6 s, and then every 30 s.
static inline bool tellsWait(uint32_t n) { return n == 600u / kRestMs || n % (30000u / kRestMs) == 0u; }

} // namespace opd2515_cam_stop

#endif // OPD2515_CAMERA_STOP_H
