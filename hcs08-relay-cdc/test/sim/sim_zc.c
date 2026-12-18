/*
 * sim_zc.c - Runs zc_plan() (src/zc_plan.c, compiled by SDCC) in the uCsim
 * HCS08 simulator for several recorded current signals, see run_sim.py.
 *
 *   0x6000  number of cases, then per case (big endian):
 *           t0, now_tick, delay, margin (2 bytes each), ZC_N samples (int16)
 *   0x0C00  results, 20 bytes per case: ok, fire_tick, fire_cnt, chk_from,
 *           zero (4), amp, phase, shape, gap
 */
#include <stdint.h>
#include "jm60.h"
#include "zc_plan.h"

#define IN  ((const uint8_t *)0x6000)
#define OUT ((volatile uint8_t *)0x0C00)

static int16_t d[ZC_N];

unsigned char _sdcc_external_startup(void) { return 0; }

void sim_done(void)
{
    for (;;)
        ;
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static void put16(volatile uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

void main(void)
{
    const uint8_t *p = IN + 1;
    uint8_t cases = IN[0], c, i, ok;
    zc_plan_t out;

    for (c = 0; c < cases; c++) {
        volatile uint8_t *o = OUT + (uint16_t)c * 20u;
        uint16_t t0 = get16(p), now = get16(p + 2), delay = get16(p + 4), margin = get16(p + 6);
        p += 8;
        for (i = 0; i < ZC_N; i++) {
            d[i] = (int16_t)get16(p);
            p += 2;
        }
        out.fire_tick = out.fire_cnt = out.chk_from = out.amp = out.phase = 0;
        out.zero = 0;
        out.shape = out.gap = 0;
        ok = zc_plan(d, t0, now, delay, margin, &out);
        o[0] = ok;
        put16(o + 1, out.fire_tick);
        put16(o + 3, out.fire_cnt);
        put16(o + 5, out.chk_from);
        put16(o + 7, (uint16_t)((uint32_t)out.zero >> 16));
        put16(o + 9, (uint16_t)out.zero);
        put16(o + 11, out.amp);
        put16(o + 13, out.phase);
        o[15] = out.shape;
        o[16] = out.gap;
    }
    sim_done();
}
