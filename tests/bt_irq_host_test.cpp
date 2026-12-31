// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Bluetooth worker's sleep (board/opd2515/package/Opd2515BtIrq.h, the code the driver compiles) against a model of what surrounds it: the
// UART's FIFO with its latched status, the level line, the interrupt controller, the kernel's wait. Register numbers and bits stand here as
// Linux has them (geni-se.h: SE_GENI_S_IRQ_STATUS .. SE_IRQ_EN, S_RX_FIFO_WR_ERR_EN, S_RX_FIFO_WATERMARK_EN, S_RX_FIFO_LAST_EN,
// GENI_S_IRQ_EN), the interrupt as the device tree has it (qcom,qup_uart@898000: SPI 310, level high; a SPI's INTID is 32 more), and the
// limits as plain numbers.
#include "Opd2515BtIrq.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <utility>
#include <vector>

namespace {

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

constexpr uint64_t kUs = 1000u, kMs = 1000000u;   // the model counts nanoseconds
constexpr uint64_t kByte = 3125u;                 // ten bits at 3.2 Mbaud
constexpr uint64_t kStale = 50u * kUs;            // 160 bits without a byte: "last"
constexpr uint32_t kFifo = 48u, kRts = 44u;       // it takes 48; RTS holds the sender from 44 on
constexpr uint32_t kHalf = 24u;                   // OPPO's msm_geni_serial.c: rx_fifo_depth >> 1
constexpr uint32_t kOverrun = 1u << 25, kWatermark = 1u << 26, kLast = 1u << 27;
constexpr uint32_t kReceive = kOverrun | kWatermark | kLast;
constexpr uint32_t kSeSecondary = 1u << 3;

struct World {
    uint64_t now = 0u;

    // The UART
    bool power = true;
    uint32_t fifo = 0u, status = 0u, s_irq_en = 0x21u, se_irq_en = 0xfu, watermark = 2u;   // as the driver's bring-up leaves them
    std::vector<uint64_t> arrive;     // when the controller sends each byte
    size_t sent = 0u;
    uint64_t line_free = 0u, last_at = 0u;
    bool stale_due = false;
    bool last_without_bytes = false;  // "last" comes even if the bytes were read in the meantime (nothing says whether it does)
    std::vector<uint64_t> in_fifo;    // when each of them came
    uint32_t stuck = 0u;              // status bits that cannot be cleared
    unsigned uart_writes = 0u, uart_reads = 0u;
    unsigned rts_slack = 0u, after_rts = 0u, held = 0u;   // the sender still sends so many bytes after RTS; how often it was held

    // The interrupt controller
    bool attached = false, open = false, dead = false, in_handler = false;
    int attach_rc = 0;
    unsigned attaches = 0u, opened = 0u;
    uint64_t irq_delay = 2u * kUs;
    uint64_t irq_at = 0u;             // 0: none on its way
    bool only_with_a_timer = false;   // it comes when something else wakes the processor

    // The kernel's wait
    bool waiting = false, woken = false;
    uint64_t deadline = 0u, wake_delay = 5u * kUs;
    std::vector<uint32_t> rests, waits;
    unsigned cut_short = 0u;          // steps that did not last their time

    // Requests
    std::vector<uint64_t> requests;   // when somebody asks
    std::vector<uint64_t> writes;     // for those that are something to send: how long the sending takes, else 0
    size_t asked = 0u, served = 0u;
    uint64_t longest_request = 0u;
    bool asks = false;                // there is something the worker can do, and nobody has said so

    OpdBtIrq q = {};
    uint32_t rx_bytes = 0u;
    uint64_t longest_byte = 0u;
    unsigned overruns = 0u, turns = 0u, idle_turns = 0u;
    uint64_t held_up = 0u;            // something else runs between the last look at the FIFO and the way to sleep
    uint32_t idle_step = 0u;          // not 0: the steps are the driver's own, 1 ms for 50 ms after bytes, else this
    uint64_t active_at = 0u;

    static OpdBtIrqOps ops();

    bool level() const {
        const bool secondary = (se_irq_en & kSeSecondary) != 0u && (status & s_irq_en) != 0u;
        const bool primary = (se_irq_en & 4u) != 0u;     // what the sending half has latched is not for this code to clear
        return power && (secondary || primary);
    }
    void wake() { if (waiting) woken = true; }
    void look_at_line() {
        if (attached && open && !dead && !in_handler && irq_at == 0u && level()) {
            irq_at = only_with_a_timer ? UINT64_MAX : now + irq_delay;
        }
    }
    void fire() {
        irq_at = 0u;
        if (!open) return;
        in_handler = true;
        const OpdBtIrqOps o = ops();
        opd_bt_irq_fired(&q, &o, this);
        in_handler = false;
        CHECK(!open);
    }
    // Everything that happens until then, in its order; or until the worker is woken.
    void until(uint64_t to, bool or_woken = false) {
        for (;;) {
            if (or_woken && woken) return;
            look_at_line();
            uint64_t at = UINT64_MAX;
            int what = 0;
            const auto next = [&](uint64_t t, int w) { if (t < at) { at = t; what = w; } };
            if (fifo < kRts) after_rts = 0u;
            if (sent < arrive.size() && (fifo < kRts || after_rts < rts_slack)) next(arrive[sent] > line_free ? arrive[sent] : line_free, 1);
            if (stale_due) next(last_at + kStale, 2);
            if (irq_at != 0u) next(irq_at, 3);
            if (asked < requests.size()) next(requests[asked], 4);
            if (what == 0 || at > to) break;
            if (at > now) now = at;
            if (what == 1) {
                sent++;
                if (fifo >= kRts) after_rts++;
                if (fifo == kFifo) { status |= kOverrun; overruns++; }
                else { fifo++; in_fifo.push_back(now); if (fifo == kRts) held++; }
                line_free = now + kByte;
                last_at = now;
                stale_due = true;
                if (fifo >= watermark) status |= kWatermark;
            } else if (what == 2) {
                stale_due = false;
                if (fifo != 0u || last_without_bytes) status |= kLast;
            } else if (what == 3) {
                fire();
            } else {
                asked++;
                opd_bt_irq_kick(&q);
                wake();
            }
        }
        if (to > now) now = to;
        look_at_line();
    }
    void pass(uint64_t ns) { until(now + ns); }
    void sleep_until_woken(uint64_t end) {
        waiting = true;
        until(end, true);
        if (!woken && irq_at == UINT64_MAX) irq_at = now;
    }

    // One turn of the driver's loop, with nothing in it but the bytes and the requests. What the sleep came back for, or -1 after work.
    int turn(uint32_t step_ms = 15u, uint32_t most_ms = 100u, uint32_t depth_half = kHalf) {
        const OpdBtIrqOps o = ops();
        turns++;
        opd_bt_irq_turn(&q);
        bool busy = false;
        while (served < asked) {
            if (now - requests[served] > longest_request) longest_request = now - requests[served];
            const uint64_t sending = served < writes.size() ? writes[served] : 0u;
            served++;
            if (sending != 0u) { busy = true; pass(sending); }
        }
        pass(300u);
        while (fifo != 0u) {
            if (now - in_fifo.front() > longest_byte) longest_byte = now - in_fifo.front();
            in_fifo.erase(in_fifo.begin());
            fifo--;
            rx_bytes++;
            busy = true;
            pass(200u);
        }
        if (busy) { active_at = now; return -1; }
        if (idle_step != 0u) step_ms = now - active_at < 50u * kMs && active_at != 0u ? 1u : idle_step;
        idle_turns++;
        pass(held_up);
        return static_cast<int>(opd_bt_irq_sleep(&q, &o, this, step_ms, most_ms, depth_half, rx_bytes));
    }
    void run(uint64_t to, uint32_t step_ms = 15u, uint32_t most_ms = 100u, uint32_t depth_half = kHalf) {
        while (now < to) (void)turn(step_ms, most_ms, depth_half);
    }
};

World *W(void *ctx) { return static_cast<World *>(ctx); }

OpdBtIrqOps World::ops() {
    OpdBtIrqOps o = {};
    o.rd = [](void *c, uint32_t reg) -> uint32_t {
        World *w = W(c);
        CHECK(w->power && !w->in_handler);
        w->pass(100u);
        w->uart_reads++;
        switch (reg) {
        case 0x640u: return w->status;
        case 0x644u: return w->s_irq_en;
        case 0x804u: return w->fifo | 0x90000000u;       // the upper bits say other things
        case 0x810u: return w->watermark;
        case 0xe1cu: return w->se_irq_en;
        default: CHECK(!"a register it has no business with"); return 0u;
        }
    };
    o.wr = [](void *c, uint32_t reg, uint32_t v) {
        World *w = W(c);
        CHECK(w->power && !w->in_handler);
        w->pass(100u);
        w->uart_writes++;
        switch (reg) {
        case 0x644u: w->s_irq_en = v; break;
        case 0x648u:
            w->status = (w->status & ~v) | w->stuck;
            if (w->fifo >= w->watermark) w->status |= kWatermark;
            break;
        case 0x810u:
            w->watermark = v;
            if (w->fifo >= v) w->status |= kWatermark;
            break;
        case 0xe1cu: w->se_irq_en = v; break;
        default: CHECK(!"a register it has no business with");
        }
        w->look_at_line();
    };
    o.attach = [](void *c) -> int {
        World *w = W(c);
        w->attaches++;
        if (w->attach_rc != 0) return w->attach_rc;
        CHECK(!w->attached);
        w->attached = w->open = true;
        CHECK(!w->level());
        return 0;
    };
    o.line = [](void *c, bool open) {
        World *w = W(c);
        CHECK(w->attached);
        w->open = open;
        if (open) w->opened++;
        if (!w->in_handler) w->pass(100u);
    };
    o.asked = [](void *c) -> bool { W(c)->pass(100u); return W(c)->asks; };
    o.rest = [](void *c, uint32_t ms) {
        World *w = W(c);
        w->rests.push_back(ms);
        w->woken = false;
        w->sleep_until_woken(w->now + ms * kMs);
        if (w->woken) w->cut_short++;
        w->waiting = false;
        w->pass(w->wake_delay);
    };
    o.expect = [](void *c, uint32_t ms) {
        World *w = W(c);
        w->waits.push_back(ms);
        w->woken = false;
        w->pass(100u);
        w->waiting = true;
        w->deadline = w->now + ms * kMs;
        w->pass(100u);
    };
    o.forget = [](void *c) { W(c)->woken = true; };
    o.block = [](void *c) -> bool {
        World *w = W(c);
        CHECK(w->waiting);
        w->sleep_until_woken(w->deadline);
        const bool time_up = !w->woken;
        w->waiting = false;
        w->pass(w->wake_delay);
        return time_up;
    };
    o.wake = [](void *c) { W(c)->wake(); };
    o.pause_us = [](void *c, uint32_t us) { CHECK(!W(c)->in_handler); W(c)->pass(us * kUs); };
    o.now_ms = [](void *c) -> uint32_t { return static_cast<uint32_t>(W(c)->now / kMs); };
    return o;
}

void send(World &w, uint64_t at, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) w.arrive.push_back(at + i * kByte);
}

void test_numbers() {
    CHECK(OPD_BT_IRQ_INTID == 32u + 310u);
    CHECK(OPD_BT_S_IRQ_STATUS == 0x640u && OPD_BT_S_IRQ_EN == 0x644u && OPD_BT_S_IRQ_CLEAR == 0x648u);
    CHECK(OPD_BT_RX_FIFO_STATUS == 0x804u && OPD_BT_RX_WATERMARK == 0x810u && OPD_BT_SE_IRQ_EN == 0xe1cu);
    CHECK(OPD_BT_S_RX_OVERRUN == kOverrun && OPD_BT_S_RX_BITS == (kWatermark | kLast) && OPD_BT_SE_IRQ_S == kSeSecondary);
    CHECK(OPD_BT_S_IRQ_ON == kReceive);
    CHECK(opd_bt_irq_level(48u) == kHalf && opd_bt_irq_level(16u) == 8u && opd_bt_irq_level(0u) == 1u);
}

// The switch off: not one register is touched, nothing is attached, and every sleep is the step the driver asked for.
void test_off_is_as_before() {
    World w;
    send(w, 3u * kMs, 7u);
    const uint32_t steps[] = { 1u, 2u, 5u, 10u, 15u, 100u, 1u };
    std::vector<uint32_t> expected;
    for (uint32_t s : steps) {
        while (w.turn(s, 100u) < 0) {}
        expected.push_back(s);
    }
    CHECK(w.rests == expected && w.waits.empty());
    CHECK(w.uart_writes == 0u && w.uart_reads == 0u && w.attaches == 0u && w.opened == 0u);
    CHECK(w.s_irq_en == 0x21u && w.se_irq_en == 0xfu && w.watermark == 2u);
    CHECK(w.q.taken == 0u && w.q.wakes == 7u && w.q.lost == 0u);
}

// Shut and counted: the worker sleeps by the same steps as with the switch off, whatever the interrupt does.
void test_shut_and_counted_keep_the_steps() {
    for (uint32_t mode : { 1u, 2u }) {
        World w;
        w.q.want = mode;
        for (unsigned i = 0; i < 20u; ++i) send(w, (3u + 7u * i) * kMs, 9u);
        w.held_up = 60u * kUs;                                        // so that now and then a byte is there before the sleep
        send(w, 200u * kMs, 1000u);
        for (unsigned i = 0; i < 60u; ++i) (void)w.turn(i % 2u ? 5u : 15u);
        while (w.rx_bytes < 1180u) (void)w.turn(5u);
        CHECK(w.waits.empty() && w.rests.size() == w.idle_turns && w.cut_short == 0u);
        for (uint32_t r : w.rests) CHECK(r == 5u || r == 15u);
        CHECK(w.rx_bytes == 1180u && w.q.mode == mode && w.q.lost == 0u && w.q.empty == 0u && !w.q.gave_up);
        CHECK(w.s_irq_en == kReceive && w.se_irq_en == kSeSecondary);
        if (mode == 1u) CHECK(w.q.taken == 0u && w.opened == 0u);
        else CHECK(w.q.taken >= 10u && w.q.taken <= w.idle_turns);
    }
    // Counted, and the line is dead: seen, but nothing changes.
    World w;
    w.q.want = 2u;
    w.dead = true;
    for (unsigned i = 0; i < 20u; ++i) send(w, (3u + 20u * i) * kMs, 9u);
    w.run(500u * kMs);
    CHECK(w.q.lost >= 15u && !w.q.gave_up && !w.q.doubt && w.waits.empty());
}

// One byte at any moment of a turn and of the way to sleep, with quick and slow interrupts: it never lies there until the time is up.
void test_no_byte_is_missed_on_the_way_to_sleep() {
    for (uint64_t delay : { uint64_t(100u), 2u * kUs, 40u * kUs, 41u * kUs }) {
        for (unsigned bytes : { 1u, 2u, 23u, 30u }) {
            for (uint32_t level : { 1u, 5u, kHalf }) for (uint64_t held_up : { uint64_t(0u), 52u * kUs, 70u * kUs }) {
                for (uint64_t at = 0u; at < held_up + 12u * kUs; at += 50u) {
                    World w;
                    w.q.want = 3u;
                    w.irq_delay = delay;
                    w.last_without_bytes = delay == 41u * kUs;
                    w.held_up = held_up;
                    w.idle_step = 15u;
                    (void)w.turn(15u, 1u, level);       // sets the UART up
                    if (held_up == 52u * kUs) w.status |= kOverrun;     // another bit to clear just when "last" comes
                    const uint64_t from = w.now;
                    send(w, from + at, bytes);
                    w.run(from + 250u * kMs, 15u, 100u, level);
                    CHECK(w.rx_bytes == bytes && w.overruns == 0u);
                    CHECK(w.longest_byte < 180u * kUs + held_up);     // the bytes up to the level, "last", the interrupt, the worker
                    CHECK(w.q.lost == 0u && w.q.late == 0u && !w.q.doubt && !w.q.gave_up);
                    CHECK(w.q.taken <= bytes + 1u && w.q.streams == 0u);
                }
            }
        }
    }
}

// A request at any moment: the next turn sees it, and it is never slept over.
void test_no_request_is_slept_over() {
    for (uint64_t at = 0u; at < 12u * kUs; at += 50u) {
        World w;
        w.q.want = 3u;
        (void)w.turn(15u, 1u);
        const uint64_t from = w.now;
        w.requests = { from + at, from + 5u * kMs };
        w.run(from + 40u * kMs);
        CHECK(w.served == 2u && w.longest_request < 20u * kUs);
    }
}

// The worker itself can leave something to do on its way to sleep: a send that fails asks for a new start of the controller.
void test_no_sleep_with_something_to_do() {
    World w;
    w.q.want = 3u;
    (void)w.turn(15u, 1u);
    w.waits.clear();
    w.asks = true;
    CHECK(w.turn() == OPD_BT_SLEPT_NOT && w.waits.empty() && w.rests.empty() && !w.open);
    w.asks = false;
    CHECK(w.turn() == OPD_BT_SLEPT_CLOCK && w.waits.size() == 1u);
}

// What cannot be served now does not keep the worker awake: only a new request ends the sleep.
void test_an_old_request_does_not_spin() {
    World w;
    w.q.want = 3u;
    w.requests = { 1u * kMs };
    w.run(1000u * kMs);
    CHECK(w.turns < 16u);
    for (uint32_t ms : w.waits) CHECK(ms == 100u);
}

// Idle: ten looks a second instead of 67 to 200 by steps.
void test_idle() {
    World w;
    w.q.want = 3u;
    w.run(10000u * kMs);
    CHECK(w.q.wakes >= 98u && w.q.wakes <= 102u && w.rests.empty());
    World by_steps;
    by_steps.run(10000u * kMs);
    CHECK(by_steps.q.wakes > 600u);
}

// What a second of use brings: packets from the controller, and what the computer sends. After each packet bluetoothd reads, which wakes the
// worker with either switch. Sizes and rates: a headset with 32000 bytes a second in packets of 60 + 4 (docs/HARDWARE_REFERENCE.md), the
// rest is made up to be usual or bad.
struct Use { const char *name; unsigned packets, bytes, writes, write_bytes; bool alone = false; };   // alone: nobody reads and wakes the worker
const Use kUses[] = {
    { "nothing", 0u, 0u, 0u, 0u }, { "keyboard", 16u, 14u, 0u, 0u }, { "mouse", 125u, 20u, 0u, 0u }, { "music", 100u, 8u, 100u, 700u },
    { "call, 64 bytes", 533u, 64u, 533u, 64u }, { "call, 124 bytes", 267u, 124u, 267u, 124u },
    { "call, bytes only", 533u, 64u, 0u, 0u, true },
    { "much to receive", 100u, 1028u, 0u, 0u }, { "many short ones", 900u, 10u, 0u, 0u }, { "in between", 200u, 40u, 0u, 0u },
};

World used(const Use &u, uint32_t mode, uint64_t late, bool last, unsigned seconds, uint32_t *settled = nullptr) {
    World w;
    w.q.want = mode;
    w.wake_delay = late;
    w.last_without_bytes = last;
    w.idle_step = 5u;
    uint32_t seed = 1u;
    std::vector<std::pair<uint64_t, uint64_t>> asks;
    for (unsigned i = 0; u.packets != 0u && i < u.packets * seconds; ++i) {
        seed = seed * 1103515245u + 12345u;
        const uint64_t every = 1000u * kMs / u.packets, at = 5u * kMs + i * every + (seed >> 16) % 1000u * every / 4000u;   // not quite even
        send(w, at, u.bytes);
        if (!u.alone) asks.push_back({ at + u.bytes * kByte + 150u * kUs, 0u });
    }
    for (unsigned i = 0; i < u.writes * seconds; ++i) asks.push_back({ 5300u * kUs + i * (1000u * kMs / u.writes), u.write_bytes * kByte });
    std::sort(asks.begin(), asks.end());
    for (const auto &a : asks) { w.requests.push_back(a.first); w.writes.push_back(a.second); }
    w.run(1000u * kMs);
    const uint32_t after_one = w.q.wakes;
    w.run(seconds * 1000u * kMs);
    if (settled != nullptr) *settled = (w.q.wakes - after_one) / (seconds - 1u);
    return w;
}

// Whatever is going on, however late the worker runs: it does not sleep more often than by steps, no byte is lost, and none waits longer.
void test_never_more_sleeps_than_by_steps() {
    for (const Use &u : kUses) {
        for (uint64_t late : { 5u * kUs, 30u * kUs, 60u * kUs, 300u * kUs }) for (bool last : { false, true }) {
            uint32_t by_steps = 0u, by_irq = 0u;
            const World a = used(u, 0u, late, last, 5u, &by_steps), b = used(u, 3u, late, last, 5u, &by_irq);
            CHECK(by_irq <= by_steps && b.q.wakes <= a.q.wakes + 40u);      // the start of a stream may cost 40 once
            CHECK(a.overruns == 0u && b.overruns == 0u && b.q.overruns == 0u && b.q.lost == 0u && !b.q.gave_up);
            CHECK(b.rx_bytes + 200u >= a.rx_bytes && b.longest_byte <= a.longest_byte + 100u * kUs);
            const bool stream = u.packets * (u.bytes / kHalf + 1u) > 800u;
            CHECK(stream ? b.q.stream && b.q.streams <= 3u : b.q.streams == 0u || u.packets * u.bytes >= 5000u);
            if (std::strcmp(u.name, "nothing") == 0) CHECK(by_irq <= 11u);
            if (u.bytes <= 20u && !stream) CHECK(by_irq * 3u < by_steps * 2u);
        }
    }
}

// The stream ends: the interrupt is used again at once.
void test_after_a_stream() {
    World w;
    w.q.want = 3u;
    w.idle_step = 5u;
    for (unsigned i = 0; i < 533u; ++i) send(w, 60u * kMs + i * 1876u * kUs, 64u);
    w.run(500u * kMs);
    CHECK(w.q.stream && w.q.streams == 1u);
    w.rests.clear();
    w.waits.clear();
    w.run(900u * kMs);
    CHECK(w.waits.empty() && w.rests.size() > 350u);
    for (uint32_t ms : w.rests) CHECK(ms == 1u);
    w.run(1060u * kMs + 110u * kMs);
    CHECK(!w.q.stream && w.waits.size() >= 1u && w.waits.back() == 100u);
    w.waits.clear();
    w.rests.clear();
    w.run(w.now + 1000u * kMs);
    CHECK(w.rests.empty() && w.waits.size() <= 11u && w.rx_bytes == 533u * 64u);

    // Also when a mouse goes on moving, with a request after each of its packets.
    World mouse;
    mouse.q.want = 3u;
    mouse.idle_step = 5u;
    for (unsigned i = 0; i < 200u; ++i) send(mouse, 60u * kMs + i * 1876u * kUs, 64u);
    for (unsigned i = 0; i < 250u; ++i) {
        send(mouse, 440u * kMs + i * 8u * kMs, 20u);
        mouse.requests.push_back(440u * kMs + i * 8u * kMs + 300u * kUs);
    }
    mouse.run(400u * kMs);
    CHECK(mouse.q.stream);
    mouse.run(700u * kMs);
    CHECK(!mouse.q.stream && mouse.q.streams == 1u);
    const uint32_t wakes = mouse.q.wakes;
    mouse.run(1700u * kMs);
    CHECK(mouse.q.wakes - wakes <= 260u && mouse.q.streams == 1u);

    // Nothing but requests can be a stream too: it does not go to and fro.
    World asked;
    asked.q.want = 3u;
    asked.idle_step = 1u;
    for (unsigned i = 0; i < 2000u; ++i) asked.requests.push_back(20u * kMs + i * 700u * kUs);
    asked.run(1400u * kMs);
    CHECK(asked.q.stream && asked.q.streams == 1u);
}

// The worker runs late. Packets longer than the FIFO at the full 3.2 Mbaud: RTS holds the sender, and it has room for four bytes more,
// 12.5 us, however late it is; that is the same by steps. Without RTS having to do anything the worker may be 60 us late.
void test_a_late_worker_loses_nothing() {
    for (uint32_t mode : { 0u, 3u }) {
        for (uint64_t late : { 5u * kUs, 60u * kUs, 100u * kUs, 1000u * kUs, 5000u * kUs, 50000u * kUs }) for (unsigned slack = 0u; slack <= 5u; ++slack) {
            World w;
            w.q.want = mode;
            w.idle_step = 5u;
            w.wake_delay = late;
            w.rts_slack = slack;
            for (unsigned i = 0; i < 5u; ++i) send(w, (10u + 60u * i) * kMs, 1028u);
            while (w.sent < w.arrive.size() || w.fifo != 0u) (void)w.turn();
            if (slack <= 4u) CHECK(w.overruns == 0u && w.rx_bytes == 5u * 1028u);
            else CHECK((w.overruns > 0u) == (mode == 0u || late > 60u * kUs));      // in time, RTS is not needed
            CHECK(mode == 0u || (w.q.overruns > 0u) == (w.overruns > 0u));
        }
    }
    const auto held = [](uint64_t late) {
        World w;
        w.q.want = 3u;
        w.idle_step = 5u;
        w.irq_delay = 0u;
        w.wake_delay = late;
        for (unsigned i = 0; i < 5u; ++i) send(w, (10u + 60u * i) * kMs, 60u);
        w.run(400u * kMs);
        CHECK(w.rx_bytes == 300u && w.overruns == 0u);
        return w.held;
    };
    CHECK(held(60u * kUs) == 0u && held(65u * kUs) == 5u);
}

void test_overrun_is_counted_once() {
    World w;
    w.q.want = 3u;
    w.status = kOverrun;                           // from before the switch was set
    (void)w.turn(15u, 1u);
    CHECK(w.q.overruns == 0u);
    w.status |= kOverrun;
    for (unsigned i = 0; i < 5u; ++i) (void)w.turn(15u, 1u);
    CHECK(w.q.overruns == 1u);
}

// The interrupt does not come any more: the worker finds the bytes when the time is up, looks by steps until one comes, and after five in a
// minute goes by steps for good.
void test_lost_interrupts() {
    World w;
    w.q.want = 3u;
    w.run(50u * kMs);
    w.dead = true;
    send(w, w.now + 3u * kMs, 4u);
    while (w.q.lost == 0u) (void)w.turn(7u);
    CHECK(w.q.doubt && !w.q.gave_up && w.longest_byte == 0u);
    w.waits.clear();
    w.run(w.now + 100u * kMs, 7u);
    CHECK(w.rx_bytes == 4u && w.waits.size() >= 13u && w.q.lost == 1u);
    for (uint32_t ms : w.waits) CHECK(ms == 7u);
    // One comes again: trusted again.
    w.dead = false;
    send(w, w.now + 3u * kMs, 4u);
    w.run(w.now + 20u * kMs, 7u);
    CHECK(!w.q.doubt && w.waits.back() == 100u);
    // Lost and found in turn: the fifth in a minute ends it.
    for (unsigned n = 2u; n <= 5u; ++n) {
        CHECK(!w.q.gave_up);
        w.dead = true;
        send(w, w.now + 3u * kMs, 4u);
        while (w.q.lost < n) (void)w.turn(7u);
        w.dead = false;
        send(w, w.now + 30u * kMs, 4u);
        w.run(w.now + 60u * kMs, 7u);
    }
    CHECK(w.q.gave_up && w.q.lost == 5u);
    w.rests.clear();
    w.waits.clear();
    const unsigned opened = w.opened;
    w.run(w.now + 100u * kMs, 7u);
    CHECK(w.waits.empty() && w.rests.size() >= 14u && w.opened == opened);
    // The controller starts anew: used again.
    const OpdBtIrqOps o = World::ops();
    opd_bt_irq_stop(&w.q, &o, &w);
    CHECK(!w.q.gave_up && !w.open);
    w.waits.clear();
    (void)w.turn(7u);
    CHECK(w.waits.size() == 1u && w.waits[0] == 100u);

    // Any minute, not one that began with the first: 0 s, then four between 57 and 62 s.
    World late;
    late.q.want = 3u;
    for (unsigned n = 1u; n <= 5u; ++n) {
        CHECK(!late.q.gave_up);
        late.dead = true;
        send(late, late.now + 3u * kMs, 4u);
        while (late.q.lost < n) (void)late.turn(7u);
        late.dead = false;
        send(late, late.now + 30u * kMs, 4u);
        late.run(late.now + (n == 1u ? 57000u : 700u) * kMs, 7u);
    }
    CHECK(late.q.gave_up);

    // One every 16 s, four in any minute: goes on.
    World rare;
    rare.q.want = 3u;
    for (unsigned n = 1u; n <= 12u; ++n) {
        rare.dead = true;
        send(rare, rare.now + 3u * kMs, 4u);
        while (rare.q.lost < n) (void)rare.turn(7u);
        rare.dead = false;
        send(rare, rare.now + 30u * kMs, 4u);
        rare.run(rare.now + 16000u * kMs, 7u);
        CHECK(!rare.q.gave_up);
    }
}

// Bytes that come just when the time is up are not a lost interrupt.
void test_bytes_at_the_very_end_of_the_sleep() {
    for (uint64_t before = 0u; before < 60u * kUs; before += 500u) {
        World w;
        w.q.want = 3u;
        (void)w.turn(15u, 1u);
        const uint64_t end = w.now + 20u * kMs;
        send(w, end - before, 3u);
        (void)w.turn(15u, 20u);
        w.run(end + 5u * kMs, 15u, 20u);
        CHECK(w.rx_bytes == 3u && w.q.lost == 0u && !w.q.doubt && !w.q.gave_up);
    }
}

// It comes, but only when the timer has woken the processor: as good as lost. A single one is chance.
void test_late_interrupts() {
    World w;
    w.q.want = 3u;
    w.only_with_a_timer = true;
    for (unsigned i = 0; i < 4u; ++i) send(w, (3u + 200u * i) * kMs, 4u);
    w.run(800u * kMs);
    CHECK(w.q.late == 4u && !w.q.gave_up && w.q.lost == 0u);
    w.only_with_a_timer = false;
    send(w, w.now + 3u * kMs, 4u);
    w.run(w.now + 100u * kMs);
    w.only_with_a_timer = true;
    const uint64_t from = w.now;
    for (unsigned i = 0; i < 5u; ++i) send(w, from + (3u + 200u * i) * kMs, 4u);
    w.run(from + 790u * kMs);
    CHECK(w.q.late == 8u && !w.q.gave_up);
    w.run(from + 1000u * kMs);
    CHECK(w.q.late == 9u && w.q.gave_up);
}

// A line that stays up although there is nothing to read: a hundred in a row and it is not used any more. With a byte between them it goes on.
void test_empty_interrupts() {
    World w;
    w.q.want = 3u;
    w.stuck = w.status = kLast;
    while (w.q.empty < 99u) (void)w.turn();
    CHECK(!w.q.gave_up && w.q.taken < 105u);
    w.run(w.now + 200u * kMs);
    CHECK(w.q.gave_up && w.q.empty == 100u && w.q.taken <= 101u);

    World mixed;
    mixed.q.want = 3u;
    for (unsigned round = 0; round < 20u; ++round) {
        mixed.stuck = kLast;
        mixed.status |= kLast;
        const uint32_t goal = mixed.q.empty + 60u;
        while (mixed.q.empty < goal) (void)mixed.turn();
        mixed.stuck = 0u;
        send(mixed, mixed.now + 3u * kMs, 1u);
        mixed.run(mixed.now + 120u * kMs);
    }
    CHECK(mixed.q.empty >= 1200u && !mixed.q.gave_up);
}

// The driver cannot read them (it should not come here then): no endless turning without a sleep.
void test_bytes_nobody_reads() {
    World w;
    w.q.want = 3u;
    const OpdBtIrqOps o = World::ops();
    (void)w.turn(15u, 1u);
    send(w, w.now, 30u);
    w.pass(200u * kUs);
    unsigned without_sleep = 0u;
    for (unsigned i = 0; i < 10u; ++i) {
        opd_bt_irq_turn(&w.q);
        if (opd_bt_irq_sleep(&w.q, &o, &w, 2u, 100u, kHalf, w.rx_bytes) == OPD_BT_SLEPT_NOT) without_sleep++;
    }
    CHECK(without_sleep <= 5u && w.rests.size() >= 5u);
}

// The switch at once, and back: the UART is what it was, the counters start at 0.
void test_switch() {
    World w;
    for (uint32_t mode : { 3u, 0u, 2u, 0u, 1u, 0u, 3u, 1u, 0u }) {
        opd_bt_irq_choose(&w.q, mode);
        const uint32_t before = w.rx_bytes;
        send(w, w.now + 3u * kMs, 4u);
        w.run(w.now + 40u * kMs);
        CHECK(w.q.mode == mode && w.rx_bytes == before + 4u && !w.open);
        CHECK((mode == 2u || mode == 3u) ? w.q.taken >= 1u && w.q.taken <= 2u : w.q.taken == 0u);
        if (mode == 0u) CHECK(w.s_irq_en == 0x21u && w.se_irq_en == 0xfu && w.watermark == 2u);
        else CHECK(w.s_irq_en == kReceive && w.se_irq_en == kSeSecondary && w.watermark == kHalf);
    }
    CHECK(w.attaches == 1u);

    // All counters and all judgements.
    const OpdBtIrqOps o = World::ops();
    w.q.taken = w.q.wakes = w.q.lost = w.q.late = w.q.empty = w.q.streams = w.q.overruns = 77u;
    w.q.empty_row = 99u;
    w.q.late_row = w.q.losses = 4u;
    w.q.doubt = w.q.gave_up = w.q.stream = w.q.refused = true;
    opd_bt_irq_choose(&w.q, 3u);
    opd_bt_irq_turn(&w.q);
    (void)opd_bt_irq_sleep(&w.q, &o, &w, 15u, 20u, kHalf, w.rx_bytes);
    CHECK(w.q.taken == 0u && w.q.wakes == 1u && w.q.lost == 0u && w.q.late == 0u && w.q.empty == 0u && w.q.streams == 0u && w.q.overruns == 0u);
    CHECK(w.q.empty_row == 0u && w.q.late_row == 0u && w.q.losses == 0u);
    CHECK(!w.q.doubt && !w.q.gave_up && !w.q.stream && !w.q.refused && w.waits.back() == 20u);
    opd_bt_irq_choose(&w.q, 9u);        // a slip in the boot argument is not a wish for the boldest
    (void)w.turn();
    CHECK(w.q.mode == 0u && !w.q.on);
}

// Before the controller loses its power: line shut, registers back, and not one access after that.
void test_stop() {
    World w;
    const OpdBtIrqOps o = World::ops();
    w.q.want = 3u;
    send(w, 3u * kMs, 4u);
    w.run(20u * kMs);
    CHECK(w.watermark == kHalf && !w.open);
    opd_bt_irq_stop(&w.q, &o, &w);
    CHECK(!w.open && w.s_irq_en == 0x21u && w.se_irq_en == 0xfu && w.watermark == 2u);
    CHECK(w.q.mode == 0u);           // what `bt irq` shows
    w.power = false;                 // any access fails the test from here on
    opd_bt_irq_stop(&w.q, &o, &w);
    w.pass(100u * kMs);
    w.power = true;
    w.s_irq_en = 0x21u;              // the start sets the UART up
    w.se_irq_en = 0xfu;
    w.watermark = 2u;
    (void)w.turn(15u, 30u);
    CHECK(w.q.on && w.waits.back() == 30u && w.watermark == kHalf && w.attaches == 1u);
}

void test_line_not_to_be_had() {
    World w;
    w.q.want = 3u;
    w.attach_rc = 0x2bc;
    w.run(100u * kMs, 5u);
    CHECK(w.attaches == 1u && w.q.mode == 0u && w.q.rc == 0x2bc && w.waits.empty() && w.rests.size() >= 20u && w.opened == 0u);
    CHECK(w.s_irq_en == 0x21u && w.se_irq_en == 0xfu && w.watermark == 2u);
    w.attach_rc = 0;
    w.run(150u * kMs, 5u);
    CHECK(w.attaches == 1u);
    opd_bt_irq_choose(&w.q, 3u);
    (void)w.turn();
    CHECK(w.attaches == 2u && w.q.mode == 3u && w.waits.size() == 1u && w.q.rc == 0);
}

// Something waits for the next tick: by steps, and the line stays shut (the FIFO may be left full on purpose).
void test_steps_when_the_driver_says_so() {
    World w;
    w.q.want = 3u;
    (void)w.turn(15u, 1u);
    const unsigned opened = w.opened;
    w.waits.clear();
    w.rests.clear();
    for (unsigned i = 0; i < 10u; ++i) (void)w.turn(2u, 0u);
    CHECK(w.waits.empty() && w.rests == std::vector<uint32_t>(10u, 2u) && w.opened == opened && w.q.empty == 0u);
}

void test_longest_sleep() {
    static OpdBtEngine e;
    const auto fresh = [] { opd_bt_engine_init(&e); };
    fresh();
    CHECK(opd_bt_irq_most_ms(&e, 5000u) == 100u);

    // Two advertising sets take turns every 400 ms.
    e.madv[0].used = e.madv[0].enabled = 1u;
    e.madv_last_rot_ms = 5000u;
    CHECK(opd_bt_irq_most_ms(&e, 5350u) == 100u);       // one alone does not
    e.madv[3].used = 1u;
    CHECK(opd_bt_irq_most_ms(&e, 5350u) == 100u);
    e.madv[3].enabled = 1u;
    CHECK(opd_bt_irq_most_ms(&e, 5000u) == 100u && opd_bt_irq_most_ms(&e, 5300u) == 100u);
    CHECK(opd_bt_irq_most_ms(&e, 5350u) == 50u && opd_bt_irq_most_ms(&e, 5399u) == 1u && opd_bt_irq_most_ms(&e, 5400u) == 0u);
    e.madv_disabled = 1u;
    CHECK(opd_bt_irq_most_ms(&e, 5400u) == 100u);
    e.madv_last_rot_ms = 0xffffff00u;                   // over the end of the counter
    e.madv_disabled = 0u;
    CHECK(opd_bt_irq_most_ms(&e, 0x5eu) == 50u);

    // Whatever the driver's own steps are there for.
    const std::vector<std::function<void()>> busy = {
        [] { e.madv_dirty = 1u; }, [] { e.rlist_dirty = 1u; }, [] { e.intern_inflight_op = 0x2006u; }, [] { e.madv_scan_paused = 1u; },
        [] { e.host_rand_addr_pend = 1u; }, [] { e.intern_conn_cancelling = 1u; }, [] { e.intern_rearm_conn = 1u; },
        [] { e.rlist_scan_paused = 1u; }, [] { e.chip_q_count = 1u; },
        [] { e.lerdy[0].h1 = 0x41u; e.lerdy[0].feat_ms = 1u; },
        [] { e.lesec[0].h1 = 0x41u; e.lesec[0].req = 1u; },
    };
    for (const auto &set : busy) {
        fresh();
        set();
        CHECK(opd_bt_irq_most_ms(&e, 5000u) == 0u);
    }
}

} // namespace

int main() {
    test_numbers();
    test_off_is_as_before();
    test_shut_and_counted_keep_the_steps();
    test_no_byte_is_missed_on_the_way_to_sleep();
    test_no_request_is_slept_over();
    test_an_old_request_does_not_spin();
    test_idle();
    test_no_sleep_with_something_to_do();
    test_never_more_sleeps_than_by_steps();
    test_after_a_stream();
    test_a_late_worker_loses_nothing();
    test_overrun_is_counted_once();
    test_lost_interrupts();
    test_bytes_at_the_very_end_of_the_sleep();
    test_late_interrupts();
    test_empty_interrupts();
    test_bytes_nobody_reads();
    test_switch();
    test_stop();
    test_line_not_to_be_had();
    test_steps_when_the_driver_says_so();
    test_longest_sleep();
    std::printf("PASS: the Bluetooth worker sleeps until the UART's interrupt (no byte and no request missed, never more sleeps than by steps, a late worker, lost, late and empty ones, switch, stop)\n");
    return 0;
}
