/*
 * guard.c - Timed switching and safety functions, see guard.h.
 *
 * "Unsafe" means: the relay has a safe state (SAFE ON/OFF) and is not in
 * it. LIMIT counts the seconds a relay is unsafe without interruption;
 * re-sending ON does not restart the count, so a host cannot extend it.
 *
 * A LOCK pair never contains a relay with SAFE ON (refused by the
 * commands), so every automatic switching into a safe state that is ON
 * concerns an unlocked relay and cannot violate a lock. The watchdog
 * switches the OFF relays first, then the ON relays.
 */
#include "jm60.h"
#include "layout.h"
#include "relay.h"
#include "current.h"
#include "diag.h"
#include "timer.h"
#include "guard.h"
#include <stddef.h>

#define BIT(i) ((uint8_t)(1u << (i)))

/* all in __xdata: the direct page (0x00B0-0x00FF) is full */

__xdata guard_cfg_t gcfg;

static __xdata uint16_t t_left[RELAY_COUNT];    /* ONFOR/OFFFOR seconds left, 0 = no timer */
static __xdata uint8_t  t_target;               /* state after the timer, bit per relay */
static __xdata uint16_t l_left[RELAY_COUNT];    /* LIMIT seconds left, 0 = not running */
static __xdata uint16_t wd_left;                /* watchdog seconds left */
static __xdata uint8_t  wd_fired;               /* fired, waits for the next command */
static __xdata uint8_t  ev[GEV_COUNT];          /* EVENTS, relay mask per reason */
static __xdata uint32_t last_ms;                /* time of the last one-second tick */

/* ------------------------------------------------------------------ */
/* Settings record                                                    */
/* ------------------------------------------------------------------ */

static uint8_t checksum(const uint8_t *p) __reentrant
{
    uint8_t s = 0, n;
    for (n = 0; n < (uint8_t)offsetof(guard_cfg_t, check); n++)
        s += p[n];
    return (uint8_t)~s;
}

static void defaults(void) __reentrant
{
    uint8_t i;
    gcfg.magic0 = 'G';
    gcfg.magic1 = 'D';
    gcfg.version = 1;
    gcfg.watchdog = 0;
    for (i = 0; i < RELAY_COUNT; i++) {
        gcfg.limit[i] = 0;
        gcfg.safe[i] = SAFE_LAST;
        gcfg.lock[i] = LOCK_NONE;
    }
}

static uint8_t plausible(void) __reentrant
{
    uint8_t i, s, l;
    for (i = 0; i < RELAY_COUNT; i++) {
        s = gcfg.safe[i];
        l = gcfg.lock[i];
        if (s != SAFE_OFF && s != SAFE_ON && s != SAFE_LAST)
            return 0;
        if (l != LOCK_NONE && (l >= RELAY_COUNT || l == i || gcfg.lock[l] != i))
            return 0;
        if (gcfg.limit[i] && s == SAFE_LAST)
            return 0;
    }
    return 1;
}

void guard_load(void) __reentrant
{
    uint8_t *d = (uint8_t *)&gcfg, n;
    for (n = 0; n < (uint8_t)sizeof(guard_cfg_t); n++)
        d[n] = *HW_PTR(CAL_PAGE + GUARD_OFFSET + n);
    if (gcfg.magic0 != 'G' || gcfg.magic1 != 'D' || gcfg.version != 1 ||
        gcfg.check != checksum(d) || !plausible())
        defaults();
}

void guard_seal(void) __reentrant
{
    gcfg.check = checksum((const uint8_t *)&gcfg);
}

/* ------------------------------------------------------------------ */
/* Runtime                                                            */
/* ------------------------------------------------------------------ */

#ifdef HOST_TEST
extern uint32_t host_now_ms(void);
#define NOW() host_now_ms()
#else
/* The TPM2 sampling interrupt counts exact ms. Without it (bootloader 1.0,
 * see current.c) the polled TPM1 tick is used; it loses ticks while the
 * main loop is busy, so timers may then run a little slow. */
#define NOW() (current_available() ? diag_uptime() : timer_ms())
#endif

static uint8_t unsafe(uint8_t i, uint8_t state) __reentrant
{
    uint8_t s = gcfg.safe[i];
    return s != SAFE_LAST && ((state >> i) & 1) != s;
}

void guard_init(void) __reentrant
{
    last_ms = NOW();
    wd_left = gcfg.watchdog;
    wd_fired = 0;
    guard_update();
}

uint8_t guard_boot_mask(uint8_t saved) __reentrant
{
    uint8_t i;
    for (i = 0; i < RELAY_COUNT; i++) {
        if (gcfg.safe[i] == SAFE_ON)
            saved |= BIT(i);
        else if (gcfg.safe[i] == SAFE_OFF)
            saved &= (uint8_t)~BIT(i);
    }
    return saved;
}

static uint8_t timer_mask(void) __reentrant
{
    uint8_t i, m = 0;
    for (i = 0; i < RELAY_COUNT; i++)
        if (t_left[i])
            m |= BIT(i);
    return m;
}

uint8_t guard_persist(uint8_t state) __reentrant
{
    uint8_t tm = timer_mask();
    return (uint8_t)((state & (uint8_t)~tm) | (t_target & tm));
}

uint8_t guard_locked(uint8_t mask) __reentrant
{
    uint8_t i, p;
    for (i = 0; i < RELAY_COUNT; i++) {
        p = gcfg.lock[i];
        if (p != LOCK_NONE && (mask & BIT(i)) && (mask & BIT(p)))
            return 1;
    }
    return 0;
}

void guard_cancel(uint8_t mask) __reentrant
{
    uint8_t i;
    for (i = 0; i < RELAY_COUNT; i++)
        if (mask & BIT(i))
            t_left[i] = 0;
}

void guard_start(uint8_t mask, uint8_t on, uint16_t s) __reentrant
{
    uint8_t i;
    for (i = 0; i < RELAY_COUNT; i++) {
        if (!(mask & BIT(i)))
            continue;
        t_left[i] = s;
        if (on)
            t_target &= (uint8_t)~BIT(i);   /* ONFOR: OFF afterwards */
        else
            t_target |= BIT(i);             /* OFFFOR: ON afterwards */
    }
}

void guard_update(void) __reentrant
{
    uint8_t i, st = relay_get_mask();
    for (i = 0; i < RELAY_COUNT; i++) {
        if (!gcfg.limit[i] || !unsafe(i, st))
            l_left[i] = 0;                  /* safe again (or no limit) */
        else if (!l_left[i])
            l_left[i] = gcfg.limit[i];      /* just became unsafe: start */
    }
}

void guard_kick(void) __reentrant
{
    wd_left = gcfg.watchdog;
    wd_fired = 0;
}

uint16_t guard_left(uint8_t idx) __reentrant
{
    uint16_t t = t_left[idx], l = l_left[idx];
    if (!t)
        return l;
    if (!l)
        return t;
    return t < l ? t : l;
}

uint8_t guard_events(uint8_t reason) __reentrant
{
    return ev[reason];
}

void guard_events_clear(void) __reentrant
{
    uint8_t r;
    for (r = 0; r < GEV_COUNT; r++)
        ev[r] = 0;
}

/* Switches relay i by itself and notes why */
static void auto_switch(uint8_t i, uint8_t on, uint8_t reason) __reentrant
{
    t_left[i] = 0;
    relay_switch(i, on);
    ev[reason] |= BIT(i);
}

/* Watchdog: all relays with a safe state into it, OFF ones first */
static uint8_t watchdog_fire(void) __reentrant
{
    uint8_t i, pass, st, changed = 0;
    for (pass = 0; pass < 2; pass++) {
        st = relay_get_mask();
        for (i = 0; i < RELAY_COUNT; i++) {
            if (gcfg.safe[i] != (pass ? SAFE_ON : SAFE_OFF))
                continue;
            t_left[i] = 0;                  /* no timer may undo it */
            if (unsafe(i, st)) {
                auto_switch(i, pass, GEV_WATCHDOG);
                changed = 1;
            }
        }
    }
    return changed;
}

static void second(void) __reentrant
{
    uint8_t i, on, changed = 0;

    for (i = 0; i < RELAY_COUNT; i++) {
        if (!t_left[i] || --t_left[i])
            continue;
        on = (t_target >> i) & 1;
        if (on && gcfg.lock[i] != LOCK_NONE && (relay_get_mask() & BIT(gcfg.lock[i]))) {
            ev[GEV_LOCKED] |= BIT(i);       /* would violate the lock: stay OFF */
            continue;
        }
        auto_switch(i, on, GEV_TIMER);
        changed = 1;
    }

    guard_update();
    for (i = 0; i < RELAY_COUNT; i++) {
        if (!l_left[i] || --l_left[i])
            continue;
        auto_switch(i, gcfg.safe[i], GEV_LIMIT);
        changed = 1;
    }

    if (gcfg.watchdog && !wd_fired && wd_left && !--wd_left) {
        wd_fired = 1;
        if (watchdog_fire())
            changed = 1;
    }

    if (changed) {
        current_pause();                    /* no interrupts during flash commands */
        relay_save();
        current_resume();
        guard_update();
    }
}

void guard_poll(void) __reentrant
{
    uint32_t now = NOW();
    if ((uint32_t)(now - last_ms) >= 1000u) {
        last_ms += 1000u;                   /* catches up one second per call */
        second();
    }
}
