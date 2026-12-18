/*
 * zc.h - Zero-cross switching OFF of AC loads.
 *
 * Opening a relay contact while current flows draws an arc; with mains
 * loads it burns until the next current zero and its interference can
 * disturb USB. The firmware therefore times the OFF coil pulse so that the
 * contact opens just before a zero crossing of the load current:
 *
 *   1. The current sensor of the relay is recorded for 2 mains periods
 *      (40 samples at 1 kHz). A 50 Hz DFT gives the phase of the
 *      fundamental, its zero crossings are the target (sine loads). Loads
 *      with a rectifier (LED lamps, power supplies) draw current in pulses
 *      only: if the target lies in a current-free gap of >= 3 ms, the middle
 *      of the gap is the target instead (see zc_plan.c).
 *   2. The pulse start is placed at  target - margin - delay, where delay is
 *      the time from the start of the coil pulse to the opening of the
 *      contact (calibrated per relay, cal.c) and margin = 0.5 ms.
 *   3. The TPM2 interrupt starts the pulse at that moment (resolution of the
 *      timer, a few us), the main loop ends it after RELAY_PULSE_MS.
 *   4. From 1 to 8 ms after the target zero the current is checked: if it
 *      still flows, the contact opened too late ("late").
 *
 * Only used for AC loads with at least ZC_MIN_MA at 50 Hz whose current
 * really crosses zero; otherwise (DC, DC with ripple, no load, no
 * measurement) the relay is switched at once, as before.
 *
 * Calibration (ZC CAL n, AC load on relay n): bisection over the delay. For
 * a test delay D the contact opens at target - D + delay_true. Sine load:
 * "late" means delay_true > D; nine OFF switchings give the delay to about
 * 0.1 ms. Load with gaps (dimmer, LED lamp): "late" means the contact
 * opened after the end of the gap, half a gap after the target, so the
 * result is D + gap/2 (about +-0.5 ms: the gap is known to 1 ms).
 */
#ifndef ZC_H
#define ZC_H

#include <stdint.h>
#include "jm60.h"
#include "zc_plan.h"           /* ZC_UNIT */

/* how a relay was switched (event log, ZC status) */
#define ZC_MODE_DIRECT   0      /* ON, or zero-cross not applicable */
#define ZC_MODE_ZC       1      /* zero-cross, current stopped at the target zero */
#define ZC_MODE_LATE     2      /* zero-cross, but current flowed after the target zero */
#define ZC_MODE_LOW      3      /* direct: AC below ZC_MIN_MA, or DC larger than the AC peak */
#define ZC_MODE_NOSYNC   4      /* direct: no stable 50 Hz part in the current */
#define ZC_MODE_DISABLED 5      /* direct: zero-cross off or no measurement */
#define ZC_MODE_MISSED   7      /* direct: the interrupt did not start the pulse */

#define ZC_MIN_MA        50     /* 50 Hz current needed for zero-cross switching */
/* Delay from the start of the OFF coil pulse to the opening of the contact
 * for relays without calibration. Measured on the first board: 7.91 ms
 * (relay 1, Schrack RT33 bistable; data sheet: max. 10 ms). Rounded up:
 * opening a little early is harmless, opening late is not. */
#define ZC_DEFAULT_DELAY (8 * ZC_UNIT)
#define ZC_MARGIN        (ZC_UNIT / 2)  /* open 0.5 ms before the zero */

/* Called by relay_switch() for OFF. port/mask: the OFF pin (idle output).
 * Returns the mode; for ZC_MODE_ZC/LATE the pulse has been done here,
 * otherwise the caller pulses as usual. */
uint8_t zc_switch_off(uint8_t idx, volatile uint8_t *port, uint8_t mask) __reentrant;

/* Calibrates relay idx (needs an AC load). Returns 0 = ok (delay stored),
 * 1 = no/too small AC load, 2 = no zero crossings, 3 = flash error,
 * 4 = no current measurement. The relay ends in its previous state. */
uint8_t zc_calibrate(uint8_t idx) __reentrant;

uint8_t  zc_enabled(void) __reentrant;
void     zc_set_enabled(uint8_t on) __reentrant;        /* stored in flash */
uint16_t zc_delay(uint8_t idx) __reentrant;              /* used delay, 1/256 ms */
uint8_t  zc_quiet(void) __reentrant;                     /* 1 during calibration: no event log */

void     zc_put_mode(uint8_t mode) __reentrant;          /* " (zero-cross)" etc. */
void     zc_report(void) __reentrant;        /* ZC status lines */

#endif
