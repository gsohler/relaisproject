/*
 * guard.h - Timed switching and safety functions (firmware 1.13):
 *
 *   ONFOR / OFFFOR   switch now, switch back after a number of seconds
 *   SAFE             per relay safe state: ON, OFF or LAST (= none)
 *   LIMIT            at most n seconds outside the safe state
 *   LOCK             two relays never ON at the same time
 *   WATCHDOG         no command line for n seconds -> safe states
 *   EVENTS           what the board switched by itself since the last query
 *
 * The settings (SAFE, LIMIT, LOCK, WATCHDOG) are a second record on the
 * calibration page (CAL_PAGE + GUARD_OFFSET), written together with the
 * calibration record by cal_save(). Firmware 1.12 reads only the first
 * record and ignores this one. Erased or invalid record = defaults:
 * SAFE LAST, no limits, no locks, watchdog off, i.e. behaviour of 1.12.
 *
 * Time base: one tick per second from guard_poll() in the main loop.
 */
#ifndef GUARD_H
#define GUARD_H

#include <stdint.h>
#include "board.h"
#include "jm60.h"

#define GUARD_OFFSET    0x40u       /* record offset in CAL_PAGE (cal_t is ~30 bytes) */

#define SAFE_OFF        0x00
#define SAFE_ON         0x01
#define SAFE_LAST       0xFF        /* no safe state (default) */
#define LOCK_NONE       0xFF

/* reasons in EVENTS */
#define GEV_TIMER       0           /* ONFOR/OFFFOR time ran out */
#define GEV_LIMIT       1           /* LIMIT reached, back to the safe state */
#define GEV_WATCHDOG    2           /* watchdog: safe state */
#define GEV_LOCKED      3           /* timer end not executed: partner relay is ON */
#define GEV_COUNT       4

typedef struct {
    uint16_t limit[RELAY_COUNT];    /* s outside the safe state, 0 = no limit */
    uint16_t watchdog;              /* s without command line, 0 = off */
    uint8_t  magic0, magic1;        /* 'G' 'D' */
    uint8_t  version;               /* 1 */
    uint8_t  safe[RELAY_COUNT];     /* SAFE_OFF / SAFE_ON / SAFE_LAST */
    uint8_t  lock[RELAY_COUNT];     /* partner index 0..5 or LOCK_NONE */
    uint8_t  check;                 /* ~(sum of all bytes before) */
} guard_cfg_t;

extern __xdata guard_cfg_t gcfg;            /* RAM copy, valid after guard_load() */

/* Settings record (called by cal.c) */
void    guard_load(void) __reentrant;           /* from flash, defaults if missing */
void    guard_seal(void) __reentrant;           /* compute the check byte before programming */

/* Runtime */
void    guard_init(void) __reentrant;           /* after relay_init(): start watchdog, limits */
uint8_t guard_boot_mask(uint8_t saved) __reentrant; /* saved state -> state at power-up */
uint8_t guard_persist(uint8_t state) __reentrant;   /* state to store in flash (timer ends) */
uint8_t guard_locked(uint8_t mask) __reentrant;     /* 1 = mask has a locked pair ON */
void    guard_cancel(uint8_t mask) __reentrant;     /* commanded switching: end their timers */
void    guard_start(uint8_t mask, uint8_t on, uint16_t s) __reentrant; /* after ONFOR/OFFFOR */
void    guard_update(void) __reentrant;         /* state changed: arm/disarm limits */
void    guard_kick(void) __reentrant;           /* command line received: restart watchdog */
void    guard_poll(void) __reentrant;           /* main loop */
uint16_t guard_left(uint8_t idx) __reentrant;   /* s until the board switches relay idx itself */
uint8_t guard_events(uint8_t reason) __reentrant;   /* relay mask, see GEV_*; */
void    guard_events_clear(void) __reentrant;

#endif
