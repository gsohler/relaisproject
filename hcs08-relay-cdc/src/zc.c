/*
 * zc.c - Zero-cross switching OFF, see zc.h. The timing itself is
 * calculated in zc_plan.c; this file records the samples, starts the pulse
 * through the interrupt and checks the result.
 */
#include "jm60.h"
#include "board.h"
#include "timer.h"
#include "current.h"
#include "relay.h"
#include "cal.h"
#include "usb_cdc.h"
#include "zc.h"

/* last zero-cross attempt, for the ZC status (also when it failed) */
static __xdata struct {
    uint8_t  relay;                     /* 1..6, 0 = none yet */
    uint8_t  mode;
    uint16_t delay;                     /* used delay, 1/256 ms */
    uint16_t peak;                      /* expected peak from the 50 Hz RMS, ADC steps */
    int16_t  zero;                      /* ADC zero point used */
    zc_plan_t plan;
    uint16_t after;                     /* largest |current - ref| 1..8 ms after the target */
    int16_t  ref;                       /* mean 30..50 ms after the target (contact open, coil on) */
    uint16_t lead;                      /* ms from the end of the calculation to the pulse */
    uint8_t  planned;
    uint8_t  fire_at;                   /* ms from the pulse start to the target */
    uint8_t  post_n;
    int16_t  post[ZC_N];                /* samples from the pulse start on */
} last;

static __xdata uint8_t last_mode;
static __xdata uint8_t last_armed;      /* switch_off got as far as recording */
static __xdata uint16_t force_delay = CAL_NONE; /* calibration: test delay, no margin */
static __xdata uint8_t quiet;
static __xdata uint8_t cal_running;    /* last attempt was a calibration test */

uint8_t zc_enabled(void) __reentrant
{
    return !(cal.flags & CAL_FLAG_ZC_OFF);
}

void zc_set_enabled(uint8_t on) __reentrant
{
    if (on)
        cal.flags &= (uint8_t)~CAL_FLAG_ZC_OFF;
    else
        cal.flags |= CAL_FLAG_ZC_OFF;
    cal_save();
}

uint16_t zc_delay(uint8_t idx) __reentrant
{
    return cal.delay[idx] == CAL_NONE ? ZC_DEFAULT_DELAY : cal.delay[idx];
}

uint8_t zc_quiet(void) __reentrant
{
    return quiet;
}

/* consistent read of the 16-bit tick that the interrupt increments */
static uint16_t tick_now(void) __reentrant
{
    uint16_t a, b;
    do {
        a = current_tick;
        b = current_tick;
    } while (a != b);
    return a;
}

static void wait_ms(uint16_t ms) __reentrant
{
    while (ms--) {
        delay_ms(1);
        current_task();
    }
}

static uint8_t switch_off(uint8_t idx, volatile uint8_t *port, uint8_t mask) __reentrant
{
    uint16_t i50, irms, peak, delay, margin;
    zc_plan_t *plan = &last.plan;
    uint8_t i, mode;

    if (!zc_enabled() || !current_available() || !current_get(idx, &i50, &irms))
        return ZC_MODE_DISABLED;
    if (i50 < ZC_MIN_MA)
        return ZC_MODE_LOW;
    {   /* AC on top of a larger DC current never crosses zero: switch at once */
        int16_t dc;
        if (current_get_dc(idx, &dc) == CURRENT_ZERO_KNOWN &&
            (uint32_t)(dc < 0 ? -dc : dc) * 1000UL >= (uint32_t)i50 * 1414UL)
            return ZC_MODE_LOW;
    }

    /* expected peak in ADC steps: i50 * sqrt(2) / (mA per step) */
    peak = (uint16_t)((uint32_t)i50 * 1414UL / CURRENT_UA_PER_LSB);
    if (peak < 4)
        return ZC_MODE_LOW;

    /* 1. record 2 mains periods of the sensor */
    DisableInterrupts();
    zci.adc = current_adc_channel(idx);
    zci.zero = (int16_t)((current_mean16(idx) + 8) >> 4);
    zci.n = 0;
    zci.wr = zci.d;
    zci.fire = 0;
    zci.chk_len = 0;
    zci.chk_from = (uint16_t)(tick_now() + 30000u);
    zci.ref_len = 0;
    zci.ref_from = zci.chk_from;
    zci.on = 1;
    EnableInterrupts();

    for (i = 0; i < 60 && zci.n < ZC_N; i++)
        delay_ms(1);

    last_armed = 1;
    last.relay = (uint8_t)(idx + 1);
    last.peak = peak;
    last.zero = zci.zero;
    last.after = 0;
    last.lead = 0;
    last.planned = 0;
    last.post_n = 0;
    last.ref = 0;
    if (force_delay != CAL_NONE) {
        delay = force_delay;
        margin = 0;
    } else {
        delay = zc_delay(idx);
        margin = ZC_MARGIN;
    }
    last.delay = delay;
    cal_running = force_delay != CAL_NONE;
    if (zci.n < ZC_N) {                 /* interrupt not running? */
        zci.on = 0;
        return ZC_MODE_NOSYNC;
    }

    /* 2. phase of the 50 Hz part, target and pulse start (zc_plan.c) */
    if (!zc_plan(zci.d, zci.t0, tick_now(), delay, margin, plan)) {
        zci.on = 0;
        return ZC_MODE_NOSYNC;
    }
    last.planned = 1;
    /* zc_plan() takes ~4.5 ms on the target: if the pulse start is already
     * (nearly) due, take the same phase half a period (10 ms) later */
    while ((int16_t)(plan->fire_tick - tick_now()) < 2) {
        plan->fire_tick += 10u;
        plan->chk_from += 10u;
        plan->zero += 10L * ZC_UNIT;
    }
    last.lead = (uint16_t)(plan->fire_tick - tick_now());
    last.fire_at = (uint8_t)(plan->chk_from - 1u - plan->fire_tick);

    DisableInterrupts();
    zci.chk_from = plan->chk_from;
    zci.chk_len = 7u;                   /* 1 .. 8 ms after the target */
    zci.chk_lo = 32767;
    zci.chk_hi = -32767;
    zci.ref_from = (uint16_t)(plan->chk_from + 29u);   /* 30 .. 50 ms after the target */
    zci.ref_len = 20u;
    zci.ref_sum = 0;
    zci.ref_n = 0;
    zci.fire_tick = plan->fire_tick;
    zci.fire_cnt = plan->fire_cnt;
    zci.fire_port = port;
    zci.fire_mask = mask;
    zci.fire = 1;
    EnableInterrupts();

    for (i = 0; i < 60 && zci.fire != 2; i++)
        delay_ms(1);
    DisableInterrupts();                /* decide atomically: fired or not */
    mode = zci.fire;
    zci.fire = 0;
    if (mode != 2)
        zci.on = 0;
    EnableInterrupts();
    if (mode != 2)                      /* missed (should not happen): no pulse yet */
        return ZC_MODE_MISSED;

    /* 3. hold the pulse, then check whether the current stopped. The
     * reference is taken 30..50 ms after the target, still during the pulse:
     * the contact is surely open then, and the coil current may shift the
     * sensor reading a little (shared ground), the same as in the check. */
    delay_ms(RELAY_PULSE_MS);
    *port ^= mask;                      /* pulse ends */
    zci.on = 0;

    last.post_n = zci.n;
    for (i = 0; i < ZC_N; i++)
        last.post[i] = zci.d[i];
    {
        uint16_t amp = plan->amp > peak ? plan->amp : peak, thr;
        int16_t ref = zci.ref_n ? (int16_t)(zci.ref_sum / zci.ref_n) : 0;
        int16_t hi = (int16_t)(zci.chk_hi - ref), lo = (int16_t)(ref - zci.chk_lo);
        last.ref = ref;
        last.after = (uint16_t)(hi > lo ? hi : lo);
        thr = amp / 3 < 6 ? 6 : amp / 3;
        return last.after > thr ? ZC_MODE_LATE : ZC_MODE_ZC;
    }
}

uint8_t zc_switch_off(uint8_t idx, volatile uint8_t *port, uint8_t mask) __reentrant
{
    last_armed = 0;
    last_mode = switch_off(idx, port, mask);
    if (last_armed)
        last.mode = last_mode;
    return last_mode;
}

uint8_t zc_calibrate(uint8_t idx) __reentrant
{
    uint16_t lo = 0, hi = 20u * ZC_UNIT, d, i50, irms;
    uint8_t it, was_on = (relay_get_mask() >> idx) & 1, res = 0, en = zc_enabled();
    uint8_t hi_gap = 0;                 /* gap width (ms) of the switching that set hi */

    if (!current_available())
        return 4;
    quiet = 1;
    cal.flags &= (uint8_t)~CAL_FLAG_ZC_OFF;     /* needed for the test switchings */
    for (it = 0; it < 9; it++) {
        relay_switch(idx, 1);
        wait_ms(400);                   /* a few complete windows with current */
        if (!current_get(idx, &i50, &irms) || i50 < ZC_MIN_MA) {
            res = 1;
            break;
        }
        d = (uint16_t)((lo + hi) / 2);
        force_delay = d;
        relay_switch(idx, 0);
        force_delay = CAL_NONE;
        /* Sine load: "late" = the contact opened after the target zero.
         * Load with gaps (dimmer, LED lamp): the target is the middle of the
         * gap, and "late" = opened after the end of the gap, i.e. half a gap
         * after the target; that half is added at the end. */
        if (last_mode == ZC_MODE_LATE)
            lo = d;                     /* real delay > d (+ half gap) */
        else if (last_mode == ZC_MODE_ZC) {
            hi = d;
            hi_gap = last.plan.shape == ZC_SHAPE_GAP ? last.plan.gap : 0;
        } else {
            res = 2;
            break;
        }
        wait_ms(200);
    }
    if (!en)
        cal.flags |= CAL_FLAG_ZC_OFF;
    if (res == 0) {
        cal.delay[idx] = (uint16_t)(hi + (uint16_t)hi_gap * (ZC_UNIT / 2));
        if (!cal_save())
            res = 3;
    }
    if (was_on)
        relay_switch(idx, 1);
    else if (relay_get_mask() & (1u << idx))
        relay_switch(idx, 0);
    quiet = 0;
    return res;
}

/* ------------------------------------------------------------------ */
/* Output                                                             */
/* ------------------------------------------------------------------ */

static void put_dec(uint16_t v) __reentrant
{
    char s[6];
    uint8_t n = 0;
    do {
        s[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        cdc_putc(s[--n]);
}

static void put_sdec(int16_t v) __reentrant
{
    if (v < 0) {
        cdc_putc('-');
        v = (int16_t)-v;
    }
    put_dec((uint16_t)v);
}

/* 1/256 ms -> "5.12" */
static void put_ms(uint16_t u) __reentrant
{
    uint16_t c = (uint16_t)(((uint32_t)u * 100u + 128u) >> 8);
    put_dec(c / 100);
    cdc_putc('.');
    cdc_putc((char)('0' + c / 10 % 10));
    cdc_putc((char)('0' + c % 10));
}

void zc_put_mode(uint8_t mode) __reentrant
{
    switch (mode) {
    case ZC_MODE_ZC:       cdc_puts(" (zero-cross)"); break;
    case ZC_MODE_LATE:     cdc_puts(" (zero-cross, LATE: current after the zero)"); break;
    case ZC_MODE_LOW:      cdc_puts(" (direct: no AC load)"); break;
    case ZC_MODE_NOSYNC:   cdc_puts(" (direct: no stable 50 Hz current)"); break;
    case ZC_MODE_DISABLED: cdc_puts(" (direct: zero-cross off)"); break;
    case ZC_MODE_MISSED:   cdc_puts(" (direct: pulse timing missed)"); break;
    default: break;
    }
}

void zc_report(void) __reentrant
{
    uint8_t i;

    cdc_puts(zc_enabled() ? "ZC ON delay ms" : "ZC OFF delay ms");
    for (i = 0; i < RELAY_COUNT; i++) {
        cdc_putc(' ');
        cdc_putc((char)('1' + i));
        cdc_putc(':');
        put_ms(zc_delay(i));
        if (cal.delay[i] == CAL_NONE)
            cdc_putc('?');              /* default, not calibrated */
    }
    cdc_puts("\r\n");
    if (!last.relay)
        return;
    cdc_puts("ZC last: relay ");
    cdc_putc((char)('0' + last.relay));
    zc_put_mode(last.mode);
    cdc_puts("\r\n");
    if (!last.planned)
        return;
    cdc_puts(last.plan.shape == ZC_SHAPE_GAP ? "ZC load: pulses, target = middle of a " :
                                               "ZC load: sine, target = zero crossing");
    if (last.plan.shape == ZC_SHAPE_GAP) {
        put_dec(last.plan.gap);
        cdc_puts(" ms current-free gap");
    }
    /* lines below 80 characters: terminals cut longer ones */
    cdc_puts("\r\nZC 50 Hz amplitude ");
    put_dec(last.plan.amp);
    cdc_puts(" (expected ");
    put_dec(last.peak);
    cdc_puts("), zero ");
    put_dec((uint16_t)last.zero);
    cdc_puts(", target ");
    put_ms(last.plan.phase);
    cdc_puts(" ms after a 50 Hz zero\r\nZC delay ");
    put_ms(last.delay);
    cdc_puts(" ms, lead ");
    put_dec(last.lead);
    cdc_puts(" ms, after target ");
    put_dec(last.after);
    cdc_puts(", reference ");
    put_sdec(last.ref);
    cdc_puts(" (steps)\r\n");
    if (last.post_n) {
        cdc_puts("ZC trace from the pulse start (ms 1..");
        put_dec(last.post_n);
        cdc_puts(", target at ");
        put_dec(last.fire_at);
        cdc_puts(cal_running ? ", calibration):" : "):");
        for (i = 0; i < last.post_n && i < ZC_N; i++) {
            if (i % 10 == 0)
                cdc_puts("\r\nZC  ");
            cdc_putc(' ');
            put_sdec(last.post[i]);
        }
        cdc_puts("\r\n");
    }
}
