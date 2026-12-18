/*
 * zc_plan.c - Timing of a zero-cross switching (see zc.h): from 40 samples
 * of the load current (2 mains periods at 1 kHz) to the moment the OFF coil
 * pulse has to start.
 *
 * 1. Single-bin DFT at 50 Hz: re/im -> phase of the fundamental (integer
 *    CORDIC). Its zero crossings are the zero crossings of a sine current
 *    (resistive or inductive loads); noise and harmonics average out.
 * 2. Loads with a rectifier and capacitor (LED lamps, power supplies) draw
 *    current only in pulses near the voltage peaks; between them the current
 *    is zero for several ms. The samples are folded onto one half period
 *    (|d| per ms, 10 bins); if the zero of the fundamental lies in a run of
 *    at least 3 quiet bins, the middle of that gap is the target instead:
 *    the contact can open anywhere in it without an arc.
 *
 * Pure integer arithmetic, no hardware access, so that it can be tested in
 * the HCS08 simulator (test/sim) against an exact Python model.
 * Times are int32 in 1/256 ms relative to t0 (the tick of sample 0).
 */
#include "zc_plan.h"

#define HALF   2560L                    /* 10 ms */
#define TURN16 (5120L * 16)             /* one period in 1/16 units */
#define SETUP  (3L * ZC_UNIT)           /* pulse not earlier than 3 ms from now */

/* cos/sin of 2*pi*k/20 (50 Hz at 1 kHz), scaled by 127, as in current.c */
static const int8_t cos_t[20] = {
    127, 121, 103, 75, 39, 0, -39, -75, -103, -121,
    -127, -121, -103, -75, -39, 0, 39, 75, 103, 121
};
static const int8_t sin_t[20] = {
    0, 39, 75, 103, 121, 127, 121, 103, 75, 39,
    0, -39, -75, -103, -121, -127, -121, -103, -75, -39
};

/* atan(2^-i) in 1/16 of 1/256 ms of a 20 ms period (turn = 81920) */
static const int16_t atan_t[13] = {
    10240, 6045, 3194, 1621, 814, 407, 204, 102, 51, 25, 13, 6, 3
};

/* v / 2^i rounded toward zero (no signed shift: implementation defined) */
static int32_t sdiv2(int32_t v, uint8_t i) __reentrant
{
    return v >= 0 ? (int32_t)((uint32_t)v >> i) : -(int32_t)((uint32_t)(-v) >> i);
}

uint8_t zc_plan(const int16_t *d, uint16_t t0, uint16_t now_tick, uint16_t delay,
                uint16_t margin, zc_plan_t *out) __reentrant
{
    int32_t re = 0, im = 0, x, y, ang, p, now, z, s, m;
    uint16_t prof[10], pmax = 0, thr;
    uint8_t k, t = 0, j, jz, l, r, w;

    for (j = 0; j < 10; j++)
        prof[j] = 0;
    for (k = 0; k < ZC_N; k++) {
        int16_t v = d[k];
        re += (int32_t)v * cos_t[t];
        im += (int32_t)v * sin_t[t];
        prof[k % 10] += (uint16_t)(v < 0 ? -v : v);
        if (++t == 20)
            t = 0;
    }

    /* CORDIC vectoring: angle of (re, im) and 1.6468 * |X| */
    x = re;
    y = im;
    ang = 0;
    if (x < 0) {                        /* into the right half plane */
        x = -x;
        y = -y;
        ang = TURN16 / 2;
    }
    for (k = 0; k < 13; k++) {
        int32_t dx = sdiv2(y, k), dy = sdiv2(x, k);
        if (y > 0) {
            x += dx;
            y -= dy;
            ang += atan_t[k];
        } else {
            x -= dx;
            y += dy;
            ang -= atan_t[k];
        }
    }
    /* amplitude in steps: 2 |X| / (127 * N) = x / (1.6468 * 127 * 20) */
    out->amp = (uint16_t)(x / 4183L > 65535L ? 65535L : x / 4183L);
    if (out->amp < 3)
        return 0;

    /* d(k) = A cos(wk - theta): zero where wk - theta = 90 deg (mod 180) */
    ang = (ang + TURN16 / 4) % TURN16;
    if (ang < 0)
        ang += TURN16;
    p = (ang / 16) % HALF;              /* first zero after t0, 0..2559 */

    /* current-free gap around that zero? */
    out->shape = ZC_SHAPE_SINE;
    out->gap = 0;
    for (j = 0; j < 10; j++)
        if (prof[j] > pmax)
            pmax = prof[j];
    thr = pmax / 4;
    jz = (uint8_t)(((p + ZC_UNIT / 2) / ZC_UNIT) % 10);
    if (prof[jz] <= thr) {
        l = 0;                          /* quiet bins left and right of jz */
        while (l < 9 && prof[(uint8_t)(jz + 10 - l - 1) % 10] <= thr)
            l++;
        r = 0;
        while (r < 9 - l && prof[(uint8_t)(jz + r + 1) % 10] <= thr)
            r++;
        w = (uint8_t)(l + r + 1);
        if (w >= 3) {
            out->shape = ZC_SHAPE_GAP;
            out->gap = w;
            /* middle of bins jz-l .. jz+r */
            p = ((int32_t)jz * ZC_UNIT + (int32_t)((int16_t)r - (int16_t)l) * (ZC_UNIT / 2) + HALF) % HALF;
            margin = 0;                 /* anywhere in the gap is fine */
        }
    }
    out->phase = (uint16_t)p;

    /* first target z with  z - margin - delay >= now + SETUP */
    now = (int32_t)(int16_t)(uint16_t)(now_tick - t0) * ZC_UNIT;
    m = now + SETUP + (int32_t)margin + (int32_t)delay - p;
    m = m <= 0 ? 0 : (m + HALF - 1) / HALF;
    z = p + m * HALF;
    s = z - (int32_t)margin - (int32_t)delay;     /* pulse start, > now */

    out->fire_tick = (uint16_t)(t0 + (uint16_t)(s / ZC_UNIT));
    out->fire_cnt = (uint16_t)(((uint32_t)(s % ZC_UNIT) * 375u) >> 2);   /* * 24000 / 256 */
    out->chk_from = (uint16_t)(t0 + (uint16_t)((z + 2 * ZC_UNIT - 1) / ZC_UNIT));   /* >= z + 1 ms */
    out->zero = z;
    return 1;
}
