/*
 * cal.h - Calibration data in flash (page CAL_PAGE, see layout.h):
 *   - per relay the delay from the start of the OFF coil pulse to the
 *     opening of the contact (zero-cross switching, zc.c),
 *   - per sensor the ADC value at zero current (DC measurement),
 *   - zero-cross switching on/off.
 * The page lies outside the application area: firmware updates keep it,
 * a USBDM mass erase clears it (defaults are used then).
 */
#ifndef CAL_H
#define CAL_H

#include <stdint.h>
#include "board.h"
#include "jm60.h"

#define CAL_NONE        0xFFFFu     /* value not calibrated */
#define CAL_FLAG_ZC_OFF 0x01        /* zero-cross switching disabled */

typedef struct {
    uint8_t  magic0, magic1;        /* 'Z' 'C' */
    uint8_t  version;
    uint8_t  flags;
    uint16_t delay[RELAY_COUNT];    /* 1/256 ms, CAL_NONE = default */
    uint16_t zero[RELAY_COUNT];     /* ADC steps, CAL_NONE = learn / nominal */
    uint8_t  check;                 /* ~(sum of all bytes before) */
} cal_t;

extern __xdata cal_t cal;                   /* RAM copy, valid after cal_init() */

void    cal_init(void) __reentrant;             /* load from flash, defaults if missing */
uint8_t cal_save(void) __reentrant;             /* 1 = ok. Pauses the current sampling. */

#endif
