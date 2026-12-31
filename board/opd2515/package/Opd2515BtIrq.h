/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * The Bluetooth UART's interrupt: the worker sleeps until a byte arrives or somebody has a request, instead of looking into the FIFO every
 * few milliseconds. No kernel includes: Opd2515Bluetooth.c and tests/bt_irq_host_test.cpp compile the same code. Switch: `bt irq`.
 *
 * Interrupt: device tree node qcom,qup_uart@898000, SPI 310 = INTID 342, level high. Registers and bits: Linux geni-se.h and
 * qcom_geni_serial.c. "RX watermark" comes when the FIFO holds that many bytes, "RX last" 160 bit times (50 us) after the last one came. The
 * level is half the FIFO as in OPPO's driver, set once when the UART is set up for the interrupt: a short packet is one wake-up, by "last".
 *
 * The line is open in the interrupt controller only while the worker sleeps. So it is shut whenever the worker switches the Bluetooth
 * controller off, starts it, or waits for the end of a system sleep, and the handler has no need to touch the UART, which has no power then.
 *
 * What a late or lost interrupt costs is time, not bytes: the RTS line holds the controller from 44 bytes on, as it does by steps. That is 62 us
 * after the level at 3.2 Mbaud.
 *
 * The interrupt may not wake the worker more often than its steps do. A headset call or a long transfer would: every packet comes in parts. While
 * such a stream runs the worker goes by its steps. To notice one takes 40 sleeps at most.
 *
 * Two sister ports did this before and gave the ideas: yzddmr6 (github.com/yzddmr6/onepluspad-2pro-macos, ErhaiBtUartIrq.h: only the two RX
 * bits, and a second look at the FIFO after the status is cleared) and juniorWee (github.com/juniorWee/y700-gen5-macos, BtUartIrq.h: the
 * sleep has an end).
 */
#ifndef OPD2515_BT_IRQ_H
#define OPD2515_BT_IRQ_H

#include <stdbool.h>
#include <stdint.h>

#include "Opd2515BtProto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OPD_BT_IRQ_INTID        342u

#define OPD_BT_S_IRQ_STATUS     0x640u
#define OPD_BT_S_IRQ_EN         0x644u
#define OPD_BT_S_IRQ_CLEAR      0x648u
#define OPD_BT_RX_FIFO_STATUS   0x804u
#define OPD_BT_RX_WATERMARK     0x810u
#define OPD_BT_SE_IRQ_EN        0xe1cu        /* which of the engine's four parts may raise the line */

#define OPD_BT_S_RX_OVERRUN     (1u << 25)    /* a byte came and the FIFO was full */
#define OPD_BT_S_RX_BITS        (3u << 26)    /* watermark, last */
#define OPD_BT_S_IRQ_ON         (OPD_BT_S_RX_OVERRUN | OPD_BT_S_RX_BITS)
#define OPD_BT_SE_IRQ_S         (1u << 3)     /* the receiving half */
#define OPD_BT_RX_FIFO_WORDS    0x1ffffffu    /* one byte a word, as the driver sets it up */

#define OPD_BT_IRQ_MOST_MS      100u          /* the longest sleep */
#define OPD_BT_IRQ_JUDGE_US     500u          /* bytes that were not announced after this long never will be: "last" takes 50 us */
#define OPD_BT_IRQ_EMPTY_MOST   100u          /* interrupts in a row without a byte: not used any more */
#define OPD_BT_IRQ_LATE_MOST    5u            /* in a row that came only when the time was up: the same. One alone is chance */
#define OPD_BT_IRQ_LOST_MOST    5u            /* lost ones within any minute: the same */
#define OPD_BT_IRQ_LOST_MS      60000u
#define OPD_BT_IRQ_SPAN_MS      50u           /* in each span the sleeps are weighed by the step they replace: by steps it comes to 50 ms at most */
#define OPD_BT_IRQ_STREAM_MS    40u           /* more, and it goes by steps */
#define OPD_BT_IRQ_QUIET_MS     30u           /* until the interrupt would have come to no more than this for a whole span */

enum {
    OPD_BT_IRQ_OFF,      /* the UART's registers and the worker's steps are what they were before there was a switch */
    OPD_BT_IRQ_SHUT,     /* the UART raises its interrupt, the line stays shut; the worker goes by its steps */
    OPD_BT_IRQ_COUNT,    /* the line is open and counted; the worker goes by its steps */
    OPD_BT_IRQ_USE,      /* the worker sleeps until the interrupt */
};

/* What opd_bt_irq_sleep() came back for. */
enum { OPD_BT_SLEPT_NOT, OPD_BT_SLEPT_STEP, OPD_BT_SLEPT_IRQ, OPD_BT_SLEPT_KICK, OPD_BT_SLEPT_CLOCK, OPD_BT_SLEPT_LOST };

typedef struct {
    uint32_t (*rd)(void *ctx, uint32_t reg);              /* the UART */
    void     (*wr)(void *ctx, uint32_t reg, uint32_t v);
    int      (*attach)(void *ctx);                        /* the line calls opd_bt_irq_fired() from now on, and is open; 0 when it could be had */
    void     (*line)(void *ctx, bool open);               /* in the interrupt controller */
    bool     (*asked)(void *ctx);                         /* there is something the worker can do now */
    void     (*rest)(void *ctx, uint32_t ms);             /* the wait of the steps: unless asked(), until wake() or the time is up */
    void     (*expect)(void *ctx, uint32_t ms);           /* from here on wake() ends the coming block(), and so does the time */
    void     (*forget)(void *ctx);                        /* takes expect() back: block() returns at once */
    bool     (*block)(void *ctx);                         /* true: the time was up */
    void     (*wake)(void *ctx);
    void     (*pause_us)(void *ctx, uint32_t us);         /* without sleeping */
    uint32_t (*now_ms)(void *ctx);
} OpdBtIrqOps;

typedef struct {
    /* any thread */
    uint32_t want;                    /* the switch */
    uint32_t chosen;                  /* it was set: everything starts anew */
    uint32_t kicks;                   /* requests */
    /* the interrupt */
    uint32_t taken;
    uint32_t wakes_worker;            /* the worker sleeps until it (it does not while they are only counted) */
    /* the worker */
    uint32_t mode;                    /* what is in use */
    uint32_t seen;                    /* requests that the present turn deals with */
    bool     attached, on, refused;   /* the line is ours; the UART is set up for it; it could not be had */
    int      rc;                      /* why not */
    uint32_t was_se_irq_en, was_s_irq_en, was_watermark;
    uint32_t level;                   /* the watermark */
    uint32_t wakes;
    uint32_t lost, late, empty;       /* bytes lay there and it did not come; it came only when the time was up; it came without a byte */
    uint32_t streams, overruns;       /* times it went over to steps because of a stream; bytes came and the FIFO was full */
    bool     doubt;                   /* one was lost and none has come since: the worker looks as often as by steps */
    bool     gave_up;                 /* by steps until the controller starts anew or the switch is set */
    bool     by_irq, stream;          /* the last sleep ended by it; a stream runs: by steps */
    bool     again;                   /* the last look found bytes, so there was no sleep */
    uint32_t rx_mark, empty_row, late_row;
    uint32_t losses, lost_at[OPD_BT_IRQ_LOST_MOST];
    uint32_t span_ms, span_sum, seen_mark;
} OpdBtIrq;

/* From the interrupt. First shut, then told: the worker opens the line again. */
static inline void opd_bt_irq_fired(OpdBtIrq *q, const OpdBtIrqOps *o, void *ctx) {
    o->line(ctx, false);
    __atomic_fetch_add(&q->taken, 1u, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&q->wakes_worker, __ATOMIC_ACQUIRE) != 0u) o->wake(ctx);
}

/* From any thread, after it has left its request and before it wakes the worker. */
static inline void opd_bt_irq_kick(OpdBtIrq *q) {
    __atomic_fetch_add(&q->kicks, 1u, __ATOMIC_ACQ_REL);
}

static inline void opd_bt_irq_choose(OpdBtIrq *q, uint32_t mode) {
    __atomic_store_n(&q->want, mode, __ATOMIC_RELAXED);
    __atomic_store_n(&q->chosen, 1u, __ATOMIC_RELEASE);
}

/* ---- The rest is the worker's own ---- */

/* A turn begins: a request from here on belongs to the next one. */
static inline void opd_bt_irq_turn(OpdBtIrq *q) {
    q->seen = __atomic_load_n(&q->kicks, __ATOMIC_ACQUIRE);
}

/* Half the FIFO. */
static inline uint32_t opd_bt_irq_level(uint32_t fifo_depth) {
    return fifo_depth >= 4u ? fifo_depth / 2u : 1u;
}

/* How long the worker may sleep when only a byte or a request brings it work. 0: something waits for the next tick, go by steps. */
static inline uint32_t opd_bt_irq_most_ms(const OpdBtEngine *e, uint32_t now_ms) {
    if (opd_bt_host_cmd_deferred(e) || opd_bt_lerdy_waiting(e) || opd_bt_lesec_waiting(e) || e->rlist_dirty) return 0u;
    if (e->madv_disabled) return OPD_BT_IRQ_MOST_MS;
    if (e->madv_dirty) return 0u;
    uint32_t sets = 0u;
    for (uint32_t i = 0; i < OPD_BT_MULTI_ADV_MAX; ++i) {
        if (e->madv[i].used && e->madv[i].enabled) sets++;
    }
    if (sets < 2u) return OPD_BT_IRQ_MOST_MS;
    /* The advertising sets take turns. */
    const uint32_t since = now_ms - e->madv_last_rot_ms;
    if (since >= OPD_BT_ADV_ROTATE_MS) return 0u;
    const uint32_t due = OPD_BT_ADV_ROTATE_MS - since;
    return due < OPD_BT_IRQ_MOST_MS ? due : OPD_BT_IRQ_MOST_MS;
}

static inline void opd_bt_irq_afresh(OpdBtIrq *q) {
    q->refused = q->doubt = q->gave_up = q->by_irq = q->stream = q->again = false;
    q->empty_row = q->late_row = q->losses = q->span_sum = 0u;
}

/* The UART is what the bring-up made of it. */
static inline void opd_bt_irq_off(OpdBtIrq *q, const OpdBtIrqOps *o, void *ctx) {
    if (!q->on) return;
    q->on = false;
    q->mode = OPD_BT_IRQ_OFF;
    o->line(ctx, false);
    o->wr(ctx, OPD_BT_SE_IRQ_EN, q->was_se_irq_en);
    o->wr(ctx, OPD_BT_S_IRQ_EN, q->was_s_irq_en);
    o->wr(ctx, OPD_BT_RX_WATERMARK, q->was_watermark);
}

/* Before the Bluetooth controller is switched off, while the UART still has power. */
static inline void opd_bt_irq_stop(OpdBtIrq *q, const OpdBtIrqOps *o, void *ctx) {
    opd_bt_irq_off(q, o, ctx);
    opd_bt_irq_afresh(q);
}

static inline bool opd_bt_irq_on(OpdBtIrq *q, const OpdBtIrqOps *o, void *ctx, uint32_t level) {
    if (q->on) return true;
    if (q->refused) return false;
    q->was_se_irq_en = o->rd(ctx, OPD_BT_SE_IRQ_EN);
    q->was_s_irq_en = o->rd(ctx, OPD_BT_S_IRQ_EN);
    q->was_watermark = o->rd(ctx, OPD_BT_RX_WATERMARK);
    o->wr(ctx, OPD_BT_SE_IRQ_EN, 0u);      /* attach() opens the line */
    if (!q->attached) {
        q->rc = o->attach(ctx);
        if (q->rc != 0) {
            q->refused = true;
            o->wr(ctx, OPD_BT_SE_IRQ_EN, q->was_se_irq_en);
            return false;
        }
        q->attached = true;
    }
    o->line(ctx, false);
    o->wr(ctx, OPD_BT_RX_WATERMARK, level);
    o->wr(ctx, OPD_BT_S_IRQ_CLEAR, OPD_BT_S_RX_OVERRUN);   /* one from before is not counted */
    o->wr(ctx, OPD_BT_S_IRQ_EN, OPD_BT_S_IRQ_ON);
    o->wr(ctx, OPD_BT_SE_IRQ_EN, OPD_BT_SE_IRQ_S);   /* not the sending half: the driver waits for that itself */
    q->level = level;
    q->on = true;
    return true;
}

/* Before the line is opened. False: the FIFO has bytes that nothing may announce any more. Only what was seen is cleared; what comes after
 * that stays in the status and fires when the line is opened. */
static inline bool opd_bt_irq_arm(OpdBtIrq *q, const OpdBtIrqOps *o, void *ctx) {
    const uint32_t st = o->rd(ctx, OPD_BT_S_IRQ_STATUS);
    if ((st & OPD_BT_S_RX_OVERRUN) != 0u) q->overruns++;
    if (st != 0u) o->wr(ctx, OPD_BT_S_IRQ_CLEAR, st);
    const uint32_t bytes = o->rd(ctx, OPD_BT_RX_FIFO_STATUS) & OPD_BT_RX_FIFO_WORDS;
    return bytes < q->level && (bytes == 0u || (st & OPD_BT_S_RX_BITS) == 0u);
}

static inline void opd_bt_irq_blame_lost(OpdBtIrq *q, uint32_t now_ms) {
    q->lost_at[q->losses++ % OPD_BT_IRQ_LOST_MOST] = now_ms;
    const uint32_t fifth_last = q->lost_at[q->losses % OPD_BT_IRQ_LOST_MOST];
    if (q->losses >= OPD_BT_IRQ_LOST_MOST && now_ms - fifth_last < OPD_BT_IRQ_LOST_MS) q->gave_up = true;
}

/* Does the interrupt wake the worker more often than its steps would? While it is used, opd_bt_irq_sleep() sums up the sleeps. While a stream
 * runs, this sums up what the interrupt would have come to: one for each level's worth of bytes, one for their end, one for a request. */
static inline void opd_bt_irq_weigh(OpdBtIrq *q, uint32_t step_ms, uint32_t new_bytes, uint32_t now_ms) {
    if (q->stream) {
        if (new_bytes != 0u) q->span_sum += step_ms * (new_bytes / q->level + 1u);
        if (q->seen != q->seen_mark) q->span_sum += step_ms;
    }
    q->seen_mark = q->seen;
    if (now_ms - q->span_ms >= OPD_BT_IRQ_SPAN_MS) {
        if (q->span_sum <= OPD_BT_IRQ_QUIET_MS) q->stream = false;
    } else if (!q->stream && q->span_sum > OPD_BT_IRQ_STREAM_MS) {
        q->stream = true;
        q->streams++;
    } else {
        return;
    }
    q->span_ms = now_ms;
    q->span_sum = 0u;
}

/* The worker's sleep after a turn that brought nothing. `step_ms`: how long it sleeps without the interrupt. `most_ms`: see above.
 * `level`: opd_bt_irq_level(). `rx_bytes`: all bytes received so far. */
static inline uint32_t opd_bt_irq_sleep(OpdBtIrq *q, const OpdBtIrqOps *o, void *ctx,
                                        uint32_t step_ms, uint32_t most_ms, uint32_t level, uint32_t rx_bytes) {
    if (__atomic_exchange_n(&q->chosen, 0u, __ATOMIC_ACQ_REL) != 0u) {
        opd_bt_irq_afresh(q);
        q->wakes = q->lost = q->late = q->empty = q->streams = q->overruns = 0u;
        __atomic_store_n(&q->taken, 0u, __ATOMIC_RELEASE);
    }
    const uint32_t want = __atomic_load_n(&q->want, __ATOMIC_RELAXED);
    uint32_t mode = want > OPD_BT_IRQ_USE ? (uint32_t)OPD_BT_IRQ_OFF : want;
    if (mode == OPD_BT_IRQ_OFF) opd_bt_irq_off(q, o, ctx);
    else if (!opd_bt_irq_on(q, o, ctx, level)) mode = OPD_BT_IRQ_OFF;
    q->mode = mode;

    bool steps = mode < OPD_BT_IRQ_COUNT || most_ms == 0u;
    const bool use = mode == OPD_BT_IRQ_USE;
    if (mode >= OPD_BT_IRQ_COUNT) {
        if (rx_bytes != q->rx_mark) {
            q->empty_row = 0u;
        } else if (q->by_irq && most_ms != 0u) {
            q->empty++;
            if (++q->empty_row >= OPD_BT_IRQ_EMPTY_MOST && use) q->gave_up = true;
        }
        if (use) opd_bt_irq_weigh(q, step_ms, rx_bytes - q->rx_mark, o->now_ms(ctx));
        if (use && (q->gave_up || q->stream)) steps = true;
    }
    const bool moved = rx_bytes != q->rx_mark;
    const bool again = q->again;
    q->rx_mark = rx_bytes;
    q->by_irq = q->again = false;

    if (!steps && !opd_bt_irq_arm(q, o, ctx)) {
        if (use && (moved || !again)) {     /* bytes it saw a turn ago and did not read: do not spin */
            q->again = true;
            return OPD_BT_SLEPT_NOT;
        }
        steps = true;
    }
    if (steps) {
        q->wakes++;
        o->rest(ctx, step_ms);
        return OPD_BT_SLEPT_STEP;
    }
    if (use && o->asked(ctx)) return OPD_BT_SLEPT_NOT;

    const uint32_t before = __atomic_load_n(&q->taken, __ATOMIC_ACQUIRE);
    const bool doubt = use && q->doubt;
    bool time_up = false;
    __atomic_store_n(&q->wakes_worker, use ? 1u : 0u, __ATOMIC_RELEASE);
    q->wakes++;
    if (use) {
        if (!doubt) q->span_sum += step_ms;
        o->expect(ctx, doubt ? step_ms : most_ms);
        o->line(ctx, true);                 /* after expect(), or its wake-up finds nobody */
        if (__atomic_load_n(&q->kicks, __ATOMIC_ACQUIRE) != q->seen) o->forget(ctx);   /* so did a request's that came before expect() */
        time_up = o->block(ctx);
    } else {
        o->line(ctx, true);
        o->rest(ctx, step_ms);
    }
    const bool kicked = __atomic_load_n(&q->kicks, __ATOMIC_ACQUIRE) != q->seen;
    bool came = __atomic_load_n(&q->taken, __ATOMIC_ACQUIRE) != before;
    bool lost = false;
    if (!came && !kicked && !doubt && (o->rd(ctx, OPD_BT_RX_FIFO_STATUS) & OPD_BT_RX_FIFO_WORDS) != 0u) {
        for (uint32_t us = 0u; !came && us < OPD_BT_IRQ_JUDGE_US; us += 50u) {   /* they may have come just now */
            o->pause_us(ctx, 50u);
            came = __atomic_load_n(&q->taken, __ATOMIC_ACQUIRE) != before;
        }
        lost = !came;
    }
    o->line(ctx, false);
    if (lost) {
        q->lost++;
        if (use) {
            q->doubt = true;
            opd_bt_irq_blame_lost(q, o->now_ms(ctx));
        }
        return OPD_BT_SLEPT_LOST;
    }
    if (came) {
        if (!time_up) {
            q->late_row = 0u;
        } else if (!kicked && !doubt) {
            q->late++;
            if (++q->late_row >= OPD_BT_IRQ_LATE_MOST) q->gave_up = true;
        }
        q->by_irq = true;
        q->doubt = false;
        return OPD_BT_SLEPT_IRQ;
    }
    return kicked ? OPD_BT_SLEPT_KICK : OPD_BT_SLEPT_CLOCK;
}

#ifdef __cplusplus
}
#endif

#endif /* OPD2515_BT_IRQ_H */
