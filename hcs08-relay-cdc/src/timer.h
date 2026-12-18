#ifndef TIMER_H
#define TIMER_H

#include <stdint.h>

void timer_init(void);          /* TPM1: 1 ms overflow at 24 MHz bus clock */

/* Waits ms milliseconds while keeping USB serviced. */
void delay_ms(uint16_t ms);

/* Milliseconds since timer_init(), counted from the polled TPM1 overflow
 * (here and in delay_ms). Ticks are lost while nobody polls for more than
 * 1 ms, so this clock can run slow; guard.c uses it only when the exact
 * TPM2 interrupt (diag uptime) is not available. */
uint32_t timer_ms(void);

#endif
