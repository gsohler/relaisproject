/*
 * zc_plan.h - Timing calculation for zero-cross switching, see zc_plan.c.
 */
#ifndef ZC_PLAN_H
#define ZC_PLAN_H

#include <stdint.h>
#include "jm60.h"

#define ZC_UNIT 256                     /* time unit: 1/256 ms */
#define ZC_N    40                      /* samples recorded before switching: 2 periods */

#define ZC_SHAPE_SINE 1                 /* target: zero of the fundamental */
#define ZC_SHAPE_GAP  2                 /* target: middle of a current-free gap */

typedef struct {
    uint16_t fire_tick;                 /* tick in which the pulse starts */
    uint16_t fire_cnt;                  /* TPM2 count within that tick (0..23999) */
    uint16_t chk_from;                  /* first tick >= target + 1 ms */
    int32_t  zero;                      /* target, 1/256 ms after t0 */
    uint16_t amp;                       /* amplitude of the 50 Hz part, ADC steps */
    uint16_t phase;                     /* first target after t0, 0..2559 (1/256 ms) */
    uint8_t  shape;                     /* ZC_SHAPE_* */
    uint8_t  gap;                       /* width of the current-free gap, ms (GAP) */
} zc_plan_t;

/* d: ZC_N samples (minus zero point), sample k taken at tick t0 + k.
 * now_tick: current tick. delay: coil pulse start to contact opening,
 * margin: opening before a sine zero (1/256 ms; not used for gaps).
 * Returns 0 if the 50 Hz part is too small (< 3 steps). */
uint8_t zc_plan(const int16_t *d, uint16_t t0, uint16_t now_tick, uint16_t delay,
                uint16_t margin, zc_plan_t *out) __reentrant;

#endif
