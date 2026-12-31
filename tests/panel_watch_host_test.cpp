// SPDX-License-Identifier: BSD-2-Clause-Patent
// The watch over a panel that can fail (Opd2515PanelWatch.h). The right answer 0x9c and its place in the packet are not ours: MIPI DCS
// (get_power_mode: booster, sleep out, normal mode, display on) and MIPI DSI (data type 0x21, a DCS short read response of one byte).
#include <cstdio>
#include <cstdlib>
#include "../board/opd2515/package/Opd2515PanelWatch.h"
using namespace opd2515_panelwatch;

#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

struct Panel {                    // what the driver does with the watch, every 100 ms
    Watch w{};
    uint32_t now = 0xfffff000u;   // the clock runs over soon
    bool lit = true, answers = true;
    uint32_t mode = 0x9cu, reads = 0u, restarts = 0u, cures = ~0u;   // the restart that helps
    uint32_t worstGap = 0u, last = 0u;
    void run(uint32_t ms) {
        for (uint32_t t = 0; t < ms; t += 100u, now += 100u) {
            const Do d = step(w, now, lit);
            if (d != Do::Nothing) CHECK(lit);
            if (d == Do::Read) {
                if (reads != 0u && now - last > worstGap) worstGap = now - last;
                last = now;
                ++reads;
                heard(w, now, answers, mode);
            } else if (d == Do::Restart) {
                if (++restarts >= cures) { mode = 0x9cu; answers = true; }
                restarted(w, now);
            }
        }
    }
    void offAndOn() { lit = false; run(1000u); lit = true; }
};

int main() {
    uint32_t m = 0u;
    CHECK((1u << 7 | 1u << 4 | 1u << 3 | 1u << 2) == kModeOn);
    CHECK(answer(0x219c0036u, m) && m == 0x9cu);
    CHECK(answer(0x21080036u, m) && m == 0x08u);
    CHECK(!answer(0u, m) && !answer(0x009c2100u, m) && !answer(0x029c0000u, m));   // 0x02 = the panel's error report

    { Panel p; p.run(60000u);                                      // a sound panel: a look every 5 s, nothing else
      CHECK(p.reads == 12u && p.restarts == 0u && p.worstGap == 5000u); }
    { Panel p; p.run(1900u); CHECK(p.reads == 0u); p.run(300u); CHECK(p.reads == 1u); }   // not while it is being lit
    { Panel p; p.run(10000u); p.offAndOn(); const uint32_t r = p.reads; p.run(1900u); CHECK(p.reads == r); p.run(300u); CHECK(p.reads == r + 1u); }
    { Panel p; p.run(3000u); p.mode = 0x08u; p.run(4300u); CHECK(p.w.odd >= 1u && p.w.odd < 3u);   // odd answers, but fewer than three
      p.mode = 0x9cu; p.run(60000u); CHECK(p.restarts == 0u && p.w.bad == 0u); }
    { Panel p; p.cures = 1u; p.run(3000u); p.mode = 0x08u; p.run(6000u);                    // out of step: put right within 6 s, once
      CHECK(p.restarts == 1u && p.mode == 0x9cu && p.w.helped == 1u);
      p.run(60000u); CHECK(p.restarts == 1u); }
    { Panel p; p.cures = 1u; p.run(3000u); p.answers = false; p.run(6000u);                 // silent: the same
      CHECK(p.restarts == 1u && p.w.silent == 3u && p.w.helped == 1u); }
    { Panel p; p.cures = 2u; p.run(3000u); p.mode = 0u; p.run(8000u); CHECK(p.restarts == 2u && p.w.helped == 1u); }
    { Panel p; p.run(3000u); p.mode = 0u; p.run(600000u);                                   // hopeless: no blinking for ever, and no more looks
      CHECK(p.restarts == kRestarts && p.w.helped == 0u && p.w.alone);
      const uint32_t before = p.reads;
      p.run(60000u); CHECK(p.reads == before);
      p.offAndOn(); p.run(60000u); CHECK(p.reads == before + 3u && p.restarts == kRestarts);   // still wrong after the power key: a restart is the same
      p.mode = 0x9cu; p.offAndOn(); p.run(10000u); CHECK(p.w.known && !p.w.alone);          // right again: the watch goes on
      p.cures = p.restarts + 1u; p.mode = 0u; p.run(8000u); CHECK(p.w.helped == 1u && p.mode == 0x9cu); }
    { Panel p; p.mode = 0x1cu; for (int i = 0; i < 5; ++i) { p.run(60000u); p.offAndOn(); } // a panel that never says 0x9c is never restarted
      CHECK(p.restarts == 0u && p.reads == 15u); }
    { Panel p; p.cures = 1u; p.run(3000u); p.answers = false; p.offAndOn(); p.run(60000u);  // no right answer since it was dark: a picture that
      CHECK(p.reads == 4u && p.restarts == 0u && p.w.alone);                               // may be good is not darkened
      p.answers = true; p.offAndOn(); p.run(3000u); p.answers = false; p.run(6000u); CHECK(p.restarts == 1u && p.w.helped == 1u); }
    { Panel p; p.run(3000u); p.mode = 0u; p.run(4300u); p.lit = false; const uint32_t r = p.reads; p.run(60000u);
      CHECK(p.reads == r && p.restarts == 0u); }                                            // dark: nothing is sent
    std::puts("panel watch: ok");
    return 0;
}
