/*
 * current.h - AC current measurement with the ACS712 sensors.
 *
 * TPM2 interrupt at 1 kHz: each tick converts the six sensor channels.
 * After 100 ms (100 samples per channel = 5 mains periods) the main loop
 * evaluates the window: mean (sensor offset) removed, then
 *   - the 50 Hz component (single-bin DFT, rejects noise and harmonics),
 *   - the true RMS of the AC part (includes harmonics and noise).
 * Then the next window starts, so values are at most ~0.2 s old.
 * The DC part (mean minus the zero point of the sensor) is reported too.
 */
#ifndef CURRENT_H
#define CURRENT_H

#include <stdint.h>
#include "jm60.h"
#include "zc_plan.h"

#define CURRENT_SAMPLES 100     /* per channel and window, at 1 kHz */

void    current_init(void) __reentrant;     /* ADC + TPM2; interrupts must be enabled afterwards */
void    current_task(void);     /* call from the main loop */

/* 0 if the sampling interrupt cannot be used (vector check failed, e.g.
 * bootloader 1.0 without vector redirection). ADC report still works. */
uint8_t current_available(void);

/* Latest values of relay idx (0..5) in mA. Returns 0 before the first window.
 * ma_rms is the true RMS including the DC part once the zero point of the
 * sensor is known (learned or calibrated, see below). */
uint8_t current_get(uint8_t idx, uint16_t *ma_50hz, uint16_t *ma_rms);

/* DC part (mean) in mA, signed. Returns 0 before the first window,
 * CURRENT_ZERO_NOMINAL if the sensor zero point is not known yet (nominal
 * VDD/2 assumed: up to about +-0.15 A off), CURRENT_ZERO_KNOWN otherwise.
 * The zero point is learned automatically whenever the relay is off for a
 * whole window, and can be stored with current_zero_store(). */
#define CURRENT_ZERO_NOMINAL 1
#define CURRENT_ZERO_KNOWN   2
uint8_t current_get_dc(uint8_t idx, int16_t *ma) __reentrant;

/* Stores the mean of the last window of every channel as its zero point
 * (no current may flow). Returns 0 without data or on a flash error. */
uint8_t current_zero_store(void) __reentrant;

/* Mean of the last window in ADC steps * 16 */
uint16_t current_mean16(uint8_t idx) __reentrant;

/* Debug: prints the next full window (100 raw samples at 1 kHz) of the
 * sensor of relay idx, 10 per line: "TRACE <k>: v v v ...", then the mean. */
void    current_trace(uint8_t idx) __reentrant;

/* ADC channel of the sensor of relay idx */
uint8_t current_adc_channel(uint8_t idx) __reentrant;

/* Called by the relay driver on every switching: the windows around it are
 * not used to learn the zero point. */
void    current_note_switch(void) __reentrant;

/* Around flash writes (no interrupts allowed while the flash is busy):
 * pause stops sampling, resume restarts the window that was disturbed. */
void    current_pause(void);
void    current_resume(void);

/* Debug: mean and peak-peak of all ADC inputs AD0..AD11 and an estimate of
 * VDD from the bandgap, printed over CDC. Takes about 1 s. */
void    current_adc_report(void) __reentrant;

/* ---- Zero-cross support for zc.c ----
 * While zci.on is set the interrupt also converts ADC channel zci.adc every
 * ms (even while the evaluation window is full) and
 *   - stores the first ZC_N values of (sample - zero) in zci.d, zci.t0 = tick
 *     of the first one (zci.n counts them),
 *   - keeps min/max of (sample - zero) in ticks chk_from..chk_from+chk_len,
 *     and sum/count in ticks ref_from..ref_from+ref_len-1 (reference),
 *   - with fire == 1: at tick fire_tick, as soon as the TPM2 counter reaches
 *     fire_cnt (0..23999 = position within the ms), toggles fire_mask in
 *     *fire_port (starts the relay coil pulse) and sets fire = 2; then it
 *     records the next ZC_N samples into zci.d again (trace after the pulse
 *     start, zci.t0 = tick of the first one).
 * Time unit: tick = 1 ms (sample taken at the start of the tick). */
typedef struct {
    volatile uint8_t on;
    uint8_t  adc;
    int16_t  zero;
    volatile uint8_t n;
    uint16_t t0;
    int16_t  *wr;
    int16_t  d[ZC_N];
    uint16_t chk_from, chk_len;
    volatile int16_t chk_lo, chk_hi;    /* min/max in the check window */
    uint16_t ref_from, ref_len;
    volatile int32_t ref_sum;           /* sum/number of samples in the reference window */
    volatile uint8_t ref_n;
    volatile uint8_t fire;
    uint16_t fire_tick, fire_cnt;
    volatile uint8_t *fire_port;
    uint8_t  fire_mask;
} zc_isr_t;

extern __xdata zc_isr_t zci;
extern __xdata volatile uint16_t current_tick;  /* ms, incremented by the interrupt */

/* TPM2 overflow interrupt. SDCC only builds the vector table entry if this
 * prototype is visible in the file with main(). */
#if defined(HOST_TEST) || defined(SIM_TEST)
void    current_isr(void);
#else
void    current_isr(void) __interrupt(VECTOR_TPM2_OVF);
#endif

#endif
