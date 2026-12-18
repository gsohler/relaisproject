/*
 * diag.c - Diagnostics block, see diag.h.
 */
#include "diag.h"
#include "usb_cdc.h"
#include "zc.h"

#define DIAG_MAGIC 0xD1A6u

#ifndef HOST_TEST
/* the block must fit below the stacks (gcc pads the struct, SDCC does not) */
typedef char diag_size_check[(sizeof(diag_t) <= DIAG_SIZE) ? 1 : -1];
#endif

static uint8_t block_ok(void) __reentrant
{
    return DIAG->magic == DIAG_MAGIC && DIAG->magic_inv == (uint16_t)~DIAG_MAGIC;
}

static void wipe(void) __reentrant
{
    volatile uint8_t *p = HW_PTR(DIAG_ADDR);
    uint8_t n;
    for (n = 0; n < (uint8_t)sizeof(diag_t); n++)
        *p++ = 0;
    DIAG->magic = DIAG_MAGIC;
    DIAG->magic_inv = (uint16_t)~DIAG_MAGIC;
}

void diag_init(uint8_t srs) __reentrant
{
    uint8_t ok = block_ok();
    uint8_t intentional = ok && DIAG->intentional;

    if (!ok)
        wipe();
    DIAG->survived = ok;
    DIAG->prev_uptime_ms = ok ? DIAG->uptime_ms : 0;
    DIAG->uptime_ms = 0;
    DIAG->srs = srs;
    DIAG->intentional = 0;
    /* A power-on reset with the block intact is a short supply dip; the
     * bootloader's intentional resets (BOOTLOADER command, update, NVFIX)
     * do not count. */
    if (ok && !intentional)
        DIAG->resets++;
    diag_event(EV_BOOT, srs, (uint8_t)(ok | (intentional << 1)));
}

void diag_clear(void) __reentrant
{
    uint32_t up = diag_uptime();
    uint8_t srs = DIAG->srs;
    wipe();
    DIAG->uptime_ms = up;
    DIAG->srs = srs;
}

void diag_intentional(void) __reentrant
{
    DIAG->intentional = 1;
}

uint32_t diag_uptime(void) __reentrant
{
    uint32_t a, b;
    do {                                /* the interrupt may update it in between */
        a = DIAG->uptime_ms;
        b = DIAG->uptime_ms;
    } while (a != b);
    return a;
}

void diag_event(uint8_t type, uint8_t data, uint8_t data2) __reentrant
{
    diag_event_t *e;
    uint8_t i = DIAG->ev_next;

    /* a burst of USB errors becomes one entry: bits ORed, count in data2 */
    if (type == EV_USB_ERROR && DIAG->ev_count) {
        e = &DIAG->ev[i == 0 ? DIAG_EVENTS - 1 : i - 1];
        if (e->type == EV_USB_ERROR) {
            e->data |= data;
            if (e->data2 < 255)
                e->data2++;
            return;
        }
        data2 = 1;
    }
    if (i >= DIAG_EVENTS)
        i = 0;
    e = &DIAG->ev[i];
    e->t = diag_uptime();
    e->type = type;
    e->data = data;
    e->data2 = data2;
    DIAG->ev_next = (uint8_t)(i + 1 >= DIAG_EVENTS ? 0 : i + 1);
    if (DIAG->ev_count < DIAG_EVENTS)
        DIAG->ev_count++;
}

/* ------------------------------------------------------------------ */
/* Report                                                             */
/* ------------------------------------------------------------------ */

static const char hexd[] = "0123456789ABCDEF";

static void put_hex(uint8_t v) __reentrant
{
    cdc_putc(hexd[v >> 4]);
    cdc_putc(hexd[v & 15]);
}

static void put_u32(uint32_t v) __reentrant
{
    char s[11];
    uint8_t n = 0;
    do {
        s[n++] = (char)('0' + (uint8_t)(v % 10));
        v /= 10;
    } while (v);
    while (n)
        cdc_putc(s[--n]);
}

/* ms -> "12.345 s" */
static void put_secs(uint32_t ms) __reentrant
{
    uint16_t frac = (uint16_t)(ms % 1000);
    put_u32(ms / 1000);
    cdc_putc('.');
    cdc_putc((char)('0' + frac / 100));
    cdc_putc((char)('0' + frac / 10 % 10));
    cdc_putc((char)('0' + frac % 10));
    cdc_puts(" s");
}

static void put_cause(uint8_t srs) __reentrant
{
    if (srs & SRS_POR) cdc_puts(" power-on");
    if (srs & SRS_LVD) cdc_puts(" low-voltage");
    if (srs & SRS_PIN) cdc_puts(" reset-pin");
    if (srs & SRS_COP) cdc_puts(" watchdog");
    if (srs & SRS_ILOP) cdc_puts(" illegal-opcode");
    if (srs & SRS_ILAD) cdc_puts(" illegal-address");
    if (srs & SRS_LOC) cdc_puts(" clock-loss");
    if (!srs) cdc_puts(" none");
}

static void put_event(diag_event_t *e) __reentrant
{
    cdc_puts("DIAG ");
    put_secs(e->t);
    cdc_puts("  ");
    switch (e->type) {
    case EV_BOOT:
        cdc_puts("CPU start, cause");
        put_cause(e->data);
        if (e->data2 & 2)
            cdc_puts(" (intended)");
        else if (e->data2 & 1)
            cdc_puts(" (RAM kept: no power-off)");
        break;
    case EV_USB_RESET:
        cdc_puts("USB bus reset by host");
        break;
    case EV_USB_ERROR:
        cdc_puts("USB error, ERRSTAT ");
        put_hex(e->data);
        if (e->data2 > 1) {
            cdc_puts(", ");
            put_u32(e->data2);
            cdc_puts(" times");
        }
        break;
    case EV_USB_SLEEP:
        cdc_puts("USB suspend");
        break;
    case EV_RELAY:
        cdc_puts("relay ");
        cdc_putc((char)('1' + (e->data & 7)));
        cdc_puts(e->data & 0x80 ? " on" : " off");
        zc_put_mode(e->data2);
        break;
    default:
        cdc_putc((char)e->type);
        break;
    }
    cdc_puts("\r\n");
}

void diag_report(void) __reentrant
{
    uint8_t i, n = DIAG->ev_count;

    cdc_puts("DIAG uptime ");
    put_secs(diag_uptime());
    cdc_puts(", last CPU start:");
    put_cause(DIAG->srs);
    cdc_puts(" (SRS ");
    put_hex(DIAG->srs);
    cdc_puts(")\r\n");

    cdc_puts("DIAG unexpected CPU resets ");
    put_u32(DIAG->resets);
    if (DIAG->survived) {
        cdc_puts(", uptime before the last one ");
        put_secs(DIAG->prev_uptime_ms);
    }
    cdc_puts("\r\n");

    cdc_puts("DIAG USB bus resets ");
    put_u32(DIAG->usb_resets);
    cdc_puts(", errors ");
    put_u32(DIAG->usb_errors);
    cdc_puts(" (ERRSTAT ");
    put_hex(DIAG->errstat);
    cdc_puts("), suspends ");
    put_u32(DIAG->usb_sleeps);
    cdc_puts("\r\n");

    /* oldest first */
    i = (uint8_t)(n < DIAG_EVENTS ? 0 : DIAG->ev_next);
    while (n--) {
        put_event(&DIAG->ev[i]);
        if (++i >= DIAG_EVENTS)
            i = 0;
    }
}
