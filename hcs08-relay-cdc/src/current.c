/*
 * current.c - AC current measurement (see current.h).
 *
 * Integer only (no float library). Ranges for 12-bit samples, N = 100:
 *   d = x - mean            |d| <= 4095
 *   sum of d^2              <= 100 * 4095^2 = 1.7e9   (uint32)
 *   sum of d * table        <= 100 * 4095 * 127 = 52e6 (int32)
 */
#include "jm60.h"
#include "board.h"
#include "current.h"
#include "usb_cdc.h"
#include "timer.h"
#include "diag.h"
#include "relay.h"
#include "cal.h"

#define N CURRENT_SAMPLES
#define CH 6

/* cos/sin of 2*pi*k/20 (50 Hz at 1 kHz sampling), scaled by 127 */
static const int8_t cos_t[20] = {
    127, 121, 103, 75, 39, 0, -39, -75, -103, -121,
    -127, -121, -103, -75, -39, 0, 39, 75, 103, 121
};
static const int8_t sin_t[20] = {
    0, 39, 75, 103, 121, 127, 121, 103, 75, 39,
    0, -39, -75, -103, -121, -127, -121, -103, -75, -39
};
/* A 50 Hz sine of amplitude A (ADC steps) gives |X| = A * P * 5, with
 * P = sum over one period of cos_t[k] * cos(2 pi k / 20) = 1272.17 (127 * 10
 * without the rounding of the table). Its RMS is A / sqrt(2), so
 * rms * 16 = (|X| >> 5) * 2032 / RMS50_DIV, RMS50_DIV = 5 P sqrt(2) * 2032 / 512
 * = 35701 (checked in test/host_test.c). */
#define RMS50_DIV 35701UL

static const uint8_t channel[CH] = CURRENT_ADC_CHANNELS;

static __xdata uint16_t buf[N][CH];
static volatile uint8_t idx;           /* next sample row, N = window full */
static uint16_t *wp;                    /* write pointer of the ISR */
static uint8_t paused;
static uint8_t valid;
static uint8_t irq_ok;                  /* sampling interrupt usable */
static __xdata uint16_t ma50[CH], marms[CH];
static __xdata int16_t  madc[CH];
static __xdata uint16_t mean16[CH];     /* window mean, ADC steps * 16 */
static __xdata uint16_t zero16[CH];     /* zero point, ADC steps * 16 */
static __xdata uint8_t  zero_src[CH];   /* CURRENT_ZERO_NOMINAL / _KNOWN */
static __xdata uint8_t learn_skip;              /* windows not used to learn the zero */

__xdata zc_isr_t zci;
__xdata volatile uint16_t current_tick;

/* ------------------------------------------------------------------ */
/* Sampling                                                           */
/* ------------------------------------------------------------------ */

#if defined(HOST_TEST) || defined(SIM_TEST)
/* gcc host test / uCsim test: samples come from the test harness */
extern uint16_t host_adc(uint8_t ch);
#define ADC_READ(ch) host_adc(ch)
#if defined(HOST_TEST)
extern void host_zc_fire(uint16_t tick, uint16_t cnt);
#endif
#define ISR_SIGNATURE void current_isr(void)
#else
#define ISR_SIGNATURE void current_isr(void) __interrupt(VECTOR_TPM2_OVF)
static uint16_t adc_read(uint8_t ch)
{
    ADCSC1 = ch;                        /* starts the conversion */
    while (!(ADCSC1 & ADCSC1_COCO))
        ;
    return ((uint16_t)ADCRH << 8) | ADCRL;
}
#endif

/* 1 kHz: one row of samples. No function calls and no multiplications on
 * the target: SDCC library routines are not reentrant and the main loop may
 * be inside one when the interrupt hits. Hence the write pointers instead
 * of buf[idx] or zci.rec[n] (which would multiply). */
ISR_SIGNATURE
{
    uint8_t c;
    uint16_t *p;

    TPM2SC &= (uint8_t)~TPMSC_TOF;     /* read with TOF set, then write 0 */
    current_tick++;
    DIAG->uptime_ms++;

    if (zci.on) {                       /* zero-cross tracking of one channel */
        int16_t d;
#if defined(HOST_TEST) || defined(SIM_TEST)
        d = (int16_t)ADC_READ(zci.adc) - zci.zero;
#else
        ADCSC1 = zci.adc;
        while (!(ADCSC1 & ADCSC1_COCO))
            ;
        d = (int16_t)(((uint16_t)ADCRH << 8) | ADCRL) - zci.zero;
#endif
        if (zci.n < ZC_N) {             /* record 2 periods */
            if (zci.n == 0)
                zci.t0 = current_tick;
            *zci.wr++ = d;
            zci.n++;
        }

        if ((uint16_t)(current_tick - zci.chk_from) <= zci.chk_len) {
            if (d > zci.chk_hi)
                zci.chk_hi = d;
            if (d < zci.chk_lo)
                zci.chk_lo = d;
        }
        if ((uint16_t)(current_tick - zci.ref_from) < zci.ref_len) {
            zci.ref_sum += d;
            zci.ref_n++;
        }

        if (zci.fire == 1 && current_tick == zci.fire_tick) {
#if defined(HOST_TEST)
            host_zc_fire(current_tick, zci.fire_cnt);
#else
            uint16_t cnt;
            do {                        /* wait for the position within the ms */
                cnt = (uint16_t)TPM2CNTH << 8;
                cnt |= TPM2CNTL;
            } while (cnt < zci.fire_cnt);
#endif
            *zci.fire_port ^= zci.fire_mask;    /* coil pulse starts */
            zci.fire = 2;
            zci.n = 0;                  /* record the trace after the pulse start */
            zci.wr = zci.d;
        }
    }

    if (idx >= N)
        return;                         /* window full, waiting for main */
    if (idx == 0)
        wp = &buf[0][0];
    p = wp;
    for (c = 0; c < CH; c++) {
#if defined(HOST_TEST) || defined(SIM_TEST)
        *p++ = ADC_READ(channel[c]);
#else
        ADCSC1 = channel[c];
        while (!(ADCSC1 & ADCSC1_COCO))
            ;
        *p++ = ((uint16_t)ADCRH << 8) | ADCRL;
#endif
    }
    wp = p;
    idx++;
}

/* The CPU fetches the TPM2 vector from 0xFFDA, or - with vector
 * redirection (FNORED = 0 and flash protection on) - from the same offset
 * below the protected area. Interrupts are only enabled if that slot really
 * points to current_isr(). Bootloader 1.0 had redirection off by mistake:
 * enabling the interrupt there would jump into erased flash. */
static uint8_t vector_ok(void)
{
#if defined(HOST_TEST) || defined(SIM_TEST)
    return 1;
#else
    uint16_t va = 0xFFDA;
    if (!(FOPT & FOPT_FNORED) && !(FPROT & FPROT_FPDIS))
        va = (uint16_t)(((uint16_t)(FPROT & 0xFE) << 8) + 0x200 - 0x40 + (0xFFDA - 0xFFC0));
    return (((uint16_t)*HW_PTR(va) << 8) | *HW_PTR(va + 1)) == (uint16_t)current_isr;
#endif
}

uint8_t current_available(void)
{
    return irq_ok;
}

void current_init(void) __reentrant
{
    uint8_t c;

    /* ADC: bus/2/2 = 6 MHz ADC clock, 12 bit, software trigger */
    ADCCFG = (1 << 5) | (1 << 2) | 1;
    ADCSC2 = 0;
    for (c = 0; c < CH; c++) {          /* sensor pins: digital input off */
        if (channel[c] < 8)
            APCTL1 |= (uint8_t)(1u << channel[c]);
        else
            APCTL2 |= (uint8_t)(1u << (channel[c] - 8));
    }
    ADCSC1 = ADC_CH_OFF;

    idx = 0;
    paused = 0;
    valid = 0;
    learn_skip = 2;
    for (c = 0; c < CH; c++) {
        if (cal.zero[c] != CAL_NONE) {
            zero16[c] = cal.zero[c];
            zero_src[c] = CURRENT_ZERO_KNOWN;
        } else {
            zero16[c] = 2048u * 16u;    /* ratiometric sensor: VDD/2 */
            zero_src[c] = CURRENT_ZERO_NOMINAL;
        }
    }
    /* TPM2: bus clock, overflow every 24000 cycles = 1 ms, interrupt */
    TPM2SC = 0;
    TPM2MODH = (uint8_t)(23999u >> 8);
    TPM2MODL = (uint8_t)23999u;
    irq_ok = vector_ok();
    if (irq_ok)
        TPM2SC = TPMSC_TOIE | TPMSC_CLKSA;
}

void current_pause(void)
{
    DisableInterrupts();
    paused = 1;
}

void current_resume(void)
{
    if (idx < N)
        idx = 0;                        /* the gap would distort this window */
    paused = 0;
    EnableInterrupts();
}

/* ------------------------------------------------------------------ */
/* Evaluation                                                         */
/* ------------------------------------------------------------------ */

static uint16_t isqrt32(uint32_t v) __reentrant
{
    uint32_t bit = 1UL << 30, r = 0;
    while (bit > v)
        bit >>= 2;
    while (bit) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return (uint16_t)r;
}

/* RMS in ADC steps * 16 -> mA */
static uint16_t x16_to_ma(uint32_t x16) __reentrant
{
    uint32_t ma = x16 * CURRENT_UA_PER_LSB / 16000UL;
    return ma > 65535UL ? 65535u : (uint16_t)ma;
}

/* __reentrant: the many 32-bit locals live on the stack, not in the small
 * direct page */
static void evaluate(uint8_t c, uint8_t learn) __reentrant
{
    uint32_t sum = 0, sq = 0, mag, ac2;
    int32_t re = 0, im = 0, dc16;
    uint16_t mean;
    uint8_t k, t = 0, shift = 0;

    for (k = 0; k < N; k++)
        sum += buf[k][c];
    mean = (uint16_t)((sum + N / 2) / N);
    mean16[c] = (uint16_t)((sum * 16 + N / 2) / N);

    for (k = 0; k < N; k++) {
        int16_t d = (int16_t)(buf[k][c] - mean);
        sq += (uint32_t)((int32_t)d * d);
        re += (int32_t)d * cos_t[t];
        im += (int32_t)d * sin_t[t];
        if (++t == 20)
            t = 0;
    }

    /* zero point: the relay is off, so no current flows through the sensor */
    if (learn && !(relay_get_mask() & (1u << c))) {
        zero16[c] = mean16[c];
        zero_src[c] = CURRENT_ZERO_KNOWN;
    }

    /* DC part, signed */
    dc16 = (int32_t)mean16[c] - (int32_t)zero16[c];
    {
        int32_t ma = dc16 * (int32_t)CURRENT_UA_PER_LSB / 16000L;
        madc[c] = ma > 32767L ? 32767 : ma < -32767L ? -32767 : (int16_t)ma;
    }

    /* true RMS: AC part, plus the DC part once the zero point is known.
     * (sq / N) << 8 = RMS^2 * 256 in steps^2, at most 4095^2 * 256 < 2^32 */
    ac2 = (sq / N) << 8;
    if (zero_src[c] == CURRENT_ZERO_KNOWN) {
        uint32_t dc2 = (uint32_t)(dc16 < 0 ? -dc16 : dc16);
        dc2 = dc2 * dc2;                /* (steps * 16)^2 = steps^2 * 256 */
        ac2 = (ac2 > 0xFFFFFFFFUL - dc2) ? 0xFFFFFFFFUL : ac2 + dc2;
    }
    marms[c] = x16_to_ma(isqrt32(ac2));

    /* 50 Hz: |X| = sqrt(re^2 + im^2), scaled down until the squares fit */
    if (re < 0) re = -re;
    if (im < 0) im = -im;
    while (re > 46000L || im > 46000L) {
        re >>= 1;
        im >>= 1;
        shift++;
    }
    mag = (uint32_t)isqrt32((uint32_t)(re * re) + (uint32_t)(im * im)) << shift;
    ma50[c] = x16_to_ma((mag >> 5) * 2032UL / RMS50_DIV);
}

void current_task(void)
{
    uint8_t c, learn;
    if (idx < N || paused)
        return;
    learn = learn_skip == 0;
    for (c = 0; c < CH; c++)
        evaluate(c, learn);
    if (learn_skip)
        learn_skip--;
    valid = 1;
    idx = 0;                            /* next window */
}

void current_note_switch(void) __reentrant
{
    learn_skip = 2;                     /* this window and the next one */
}

static void put_dec(uint16_t v) __reentrant;

void current_trace(uint8_t c) __reentrant
{
    uint8_t k, w;
    uint16_t guard = 0;
    if (c >= CH || !irq_ok)
        return;
    idx = 0;                            /* start a fresh window */
    while (idx < N && ++guard < 500)
        delay_ms(1);
    for (k = 0; k < N; k += 10) {
        cdc_puts("TRACE ");
        put_dec(k);
        cdc_putc(':');
        for (w = 0; w < 10; w++) {
            cdc_putc(' ');
            put_dec(buf[k + w][c]);
        }
        cdc_puts("\r\n");
    }
    cdc_puts("TRACE zero ");
    put_dec((uint16_t)(zero16[c] >> 4));
    cdc_puts(zero_src[c] == CURRENT_ZERO_KNOWN ? " (known)\r\n" : " (nominal)\r\n");
    idx = 0;                            /* evaluation skipped: next window */
}

uint8_t current_adc_channel(uint8_t i) __reentrant
{
    return channel[i];
}

uint16_t current_mean16(uint8_t i) __reentrant
{
    return i < CH ? mean16[i] : 0;
}

uint8_t current_get_dc(uint8_t i, int16_t *ma) __reentrant
{
    if (i >= CH || !valid)
        return 0;
    *ma = madc[i];
    return zero_src[i];
}

uint8_t current_zero_store(void) __reentrant
{
    uint8_t c;
    if (!valid)
        return 0;
    for (c = 0; c < CH; c++) {
        zero16[c] = mean16[c];
        zero_src[c] = CURRENT_ZERO_KNOWN;
        cal.zero[c] = mean16[c];
    }
    return cal_save();
}

uint8_t current_get(uint8_t i, uint16_t *ma_50hz, uint16_t *ma_rms)
{
    if (i >= CH || !valid)
        return 0;
    *ma_50hz = ma50[i];
    *ma_rms = marms[i];
    return 1;
}

/* ------------------------------------------------------------------ */
/* ADC debug report                                                   */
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

#if defined(HOST_TEST) || defined(SIM_TEST)
#define DEBUG_READ(ch) host_adc(ch)
#else
#define DEBUG_READ(ch) adc_read(ch)
#endif

void current_adc_report(void) __reentrant
{
    static const uint8_t list[13] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, ADC_CH_BANDGAP };
    uint8_t i, k, save1 = APCTL1, save2 = APCTL2;
    uint16_t bg = 0;

    TPM2SC &= (uint8_t)~TPMSC_TOIE;     /* stop the sampling interrupt */
    APCTL1 = 0xFF;                      /* AD0-AD7 = PTB0-PTB7 analog */
    APCTL2 = 0x0F;                      /* AD8-AD11 = PTD0, PTD1, PTD3, PTD4 */
    SPMSC1 |= SPMSC1_BGBE;              /* bandgap buffer on */

    for (i = 0; i < 13; i++) {
        uint8_t ch = list[i];
        uint16_t v, lo = 0xFFFF, hi = 0;
        uint32_t sum = 0;
        for (k = 0; k < 64; k++) {      /* 64 ms = 3.2 mains periods */
            v = DEBUG_READ(ch);
            sum += v;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            delay_ms(1);
        }
        v = (uint16_t)(sum / 64);
        if (ch == ADC_CH_BANDGAP) {
            bg = v;
            continue;
        }
        cdc_puts("ADC ");
        put_dec(ch);
        cdc_puts(" mean ");
        put_dec(v);
        cdc_puts(" pp ");
        put_dec((uint16_t)(hi - lo));
        cdc_puts("\r\n");
    }
    /* bandgap 1.20 V typical: VDD = 1200 mV * 4096 / reading */
    cdc_puts("ADC VDD ");
    put_dec(bg ? (uint16_t)(1200UL * 4096UL / bg) : 0);
    cdc_puts(" mV (bandgap ");
    put_dec(bg);
    cdc_puts(")\r\n");

    APCTL1 = save1;
    APCTL2 = save2;
    ADCSC1 = ADC_CH_OFF;
    idx = 0;
    if (irq_ok)
        TPM2SC |= TPMSC_TOIE;
}
