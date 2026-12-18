/*
 * cal.c - Calibration page, see cal.h.
 *
 * Saved rarely (calibration commands only): the page is erased and the
 * record programmed again. A power failure in between loses the
 * calibration (defaults are used then); it can simply be repeated.
 */
#include "jm60.h"
#include "layout.h"
#include "flash.h"
#include "current.h"
#include "cal.h"
#include <stddef.h>

__xdata cal_t cal;

static uint8_t checksum(const uint8_t *p) __reentrant
{
    uint8_t s = 0, n;
    for (n = 0; n < (uint8_t)offsetof(cal_t, check); n++)   /* gcc pads, SDCC not */
        s += p[n];
    return (uint8_t)~s;
}

static void defaults(void) __reentrant
{
    uint8_t i;
    cal.magic0 = 'Z';
    cal.magic1 = 'C';
    cal.version = 1;
    cal.flags = 0;                      /* zero-cross switching on */
    for (i = 0; i < RELAY_COUNT; i++) {
        cal.delay[i] = CAL_NONE;
        cal.zero[i] = CAL_NONE;
    }
}

void cal_init(void) __reentrant
{
    uint8_t *d = (uint8_t *)&cal, n;
    for (n = 0; n < (uint8_t)sizeof(cal_t); n++)
        d[n] = *HW_PTR(CAL_PAGE + n);
    if (cal.magic0 != 'Z' || cal.magic1 != 'C' || cal.version != 1 ||
        cal.check != checksum(d))
        defaults();
}

uint8_t cal_save(void) __reentrant
{
    uint8_t *d = (uint8_t *)&cal, n, ok;

    cal.check = checksum(d);
    current_pause();                    /* no interrupts during flash commands */
    ok = flash_erase_page(CAL_PAGE);
    for (n = 0; ok && n < (uint8_t)sizeof(cal_t); n++)
        ok = flash_program((uint16_t)(CAL_PAGE + n), d[n]);
    current_resume();
    return ok;
}
