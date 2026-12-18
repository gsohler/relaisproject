/*
 * diag.h - Diagnostics: tells a CPU reset from a USB reset.
 *
 * A block in RAM that the startup code does not clear (DIAG_ADDR) keeps,
 * across CPU resets:
 *   - the uptime (ms, counted by the 1 kHz TPM2 interrupt),
 *   - the cause of the last reset (SRS) and the uptime before it,
 *   - the number of unexpected CPU resets,
 *   - counters for USB bus resets (sent by the host), USB errors, suspends,
 *   - a small event log (boot, relay switching, USB events).
 * Only a real power-off (RAM lost) clears it. A power-on reset with the
 * block still intact means the supply dipped only briefly.
 *
 * Command DIAG prints it, DIAG CLEAR clears the counters and the log.
 */
#ifndef DIAG_H
#define DIAG_H

#include <stdint.h>
#include "jm60.h"
#include "layout.h"

#define DIAG_EVENTS 12

/* event types */
#define EV_BOOT      'B'    /* data: SRS; data2: 1 = RAM block survived */
#define EV_USB_RESET 'U'    /* bus reset from the host */
#define EV_USB_ERROR 'E'    /* data: ERRSTAT */
#define EV_USB_SLEEP 'S'    /* suspend (bus idle > 3 ms) */
#define EV_RELAY     'R'    /* data: relay index | 0x80 = on; data2: mode, see ZC_MODE_* */

typedef struct {
    uint32_t t;             /* uptime in ms */
    uint8_t  type;
    uint8_t  data;
    uint8_t  data2;
} diag_event_t;

typedef struct {
    uint16_t magic;
    uint16_t magic_inv;
    volatile uint32_t uptime_ms;    /* incremented by the TPM2 interrupt */
    uint32_t prev_uptime_ms;        /* uptime when the last reset hit */
    uint8_t  srs;                   /* SRS after the last reset */
    uint8_t  intentional;           /* set by the firmware right before a wanted reset */
    uint8_t  survived;              /* 1: block was intact at the last boot */
    uint16_t resets;                /* unexpected CPU resets */
    uint16_t usb_resets;
    uint16_t usb_errors;
    uint16_t usb_sleeps;
    uint8_t  errstat;               /* all ERRSTAT bits seen */
    uint8_t  ev_next;
    uint8_t  ev_count;
    diag_event_t ev[DIAG_EVENTS];
} diag_t;

#define DIAG ((diag_t *)HW_PTR(DIAG_ADDR))

void     diag_init(uint8_t srs) __reentrant;    /* first thing in main(), SRS read at startup */
void     diag_clear(void) __reentrant;
void     diag_event(uint8_t type, uint8_t data, uint8_t data2) __reentrant;
void     diag_intentional(void) __reentrant;    /* before restart(): not counted as a crash */
uint32_t diag_uptime(void) __reentrant;         /* ms, consistent read */
void     diag_report(void) __reentrant;

#endif
