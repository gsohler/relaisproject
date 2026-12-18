/*
 * relay.c - Latching relay driver: every relay has an ON and an OFF input
 * that is pulsed for RELAY_PULSE_MS. The state is kept in flash
 * (nvstate.c) and restored after power-up.
 */
#include "relay.h"
#include "board.h"
#include "timer.h"
#include "nvstate.h"
#include "current.h"
#include "diag.h"
#include "zc.h"
#include "guard.h"

#define PIN_PORT(p) ((uint8_t)((p) >> 4))
#define PIN_BIT(p)  ((uint8_t)((p) & 0x07))
#define PIN_MASK(p) ((uint8_t)(1u << PIN_BIT(p)))
#define PIN_DATA(p) HW_PTR(PIN_PORT(p) * 2)      /* PTxD  */
#define PIN_DDR(p)  HW_PTR(PIN_PORT(p) * 2 + 1)  /* PTxDD */

#if RELAY_MAP_VALID
/* Drive pin to its inactive level and make it an output */
static void pin_idle_output(uint8_t pin, uint8_t active_low)
{
    uint8_t m = PIN_MASK(pin);
    if (active_low)
        *PIN_DATA(pin) |= m;
    else
        *PIN_DATA(pin) &= (uint8_t)~m;
    *PIN_DDR(pin) |= m;
}

/* One pulse of ms milliseconds on pin, then back to the inactive level */
static void pin_pulse(uint8_t pin, uint16_t ms, uint8_t active_low)
{
    uint8_t m = PIN_MASK(pin);

    pin_idle_output(pin, active_low);
    *PIN_DATA(pin) ^= m;                    /* active */
    delay_ms(ms);
    *PIN_DATA(pin) ^= m;                    /* inactive */
}

static const uint8_t pins[RELAY_COUNT][2] = RELAY_PINS;   /* {ON, OFF} */
#endif
static uint8_t state;

uint8_t relay_map_valid(void)
{
    return RELAY_MAP_VALID;
}

void relay_init(void) __reentrant
{
    uint8_t saved = nvstate_load() & (uint8_t)((1u << RELAY_COUNT) - 1);

    state = 0;
#if !RELAY_RESTORE_AT_BOOT
    saved = 0;
#endif
    saved = guard_boot_mask(saved);     /* SAFE ON/OFF relays start in their safe state */
#if RELAY_MAP_VALID
    {
        uint8_t i;
        for (i = 0; i < RELAY_COUNT; i++) {
            pin_idle_output(pins[i][0], RELAY_ACTIVE_LOW);
            pin_idle_output(pins[i][1], RELAY_ACTIVE_LOW);
        }
        /* pulse every relay into its saved state, so firmware and relays agree */
        for (i = 0; i < RELAY_COUNT; i++)
            relay_switch(i, (saved >> i) & 1);
    }
#else
    (void)saved;
#endif
}

uint8_t relay_save(void)
{
    /* relays with a running ONFOR/OFFFOR timer are stored in the state
     * they get when the timer ends: after a power failure they start so */
    return nvstate_save(guard_persist(state));
}

void relay_switch(uint8_t idx, uint8_t on) __reentrant
{
#if RELAY_MAP_VALID
    uint8_t pin, mode = ZC_MODE_DIRECT;
    if (idx >= RELAY_COUNT)
        return;
    pin = pins[idx][on ? 0 : 1];
    current_note_switch();
    if (!on) {                              /* AC load: open at a current zero */
        pin_idle_output(pin, RELAY_ACTIVE_LOW);
        mode = zc_switch_off(idx, PIN_DATA(pin), PIN_MASK(pin));
    }
    if (mode != ZC_MODE_ZC && mode != ZC_MODE_LATE)
        pin_pulse(pin, RELAY_PULSE_MS, RELAY_ACTIVE_LOW);
    delay_ms(RELAY_GAP_MS);
    if (!zc_quiet())
        diag_event(EV_RELAY, (uint8_t)(idx | (on ? 0x80 : 0)), mode);
    if (on)
        state |= (uint8_t)(1u << idx);
    else
        state &= (uint8_t)~(1u << idx);
#else
    (void)idx;
    (void)on;
#endif
}

void relay_set_mask(uint8_t mask)
{
    uint8_t i, m;
    for (i = 0; i < RELAY_COUNT; i++) {
        m = (uint8_t)(1u << i);
        if ((state ^ mask) & m)             /* pulse only relays that change */
            relay_switch(i, (mask & m) != 0);
    }
}

uint8_t relay_get_mask(void)
{
    return state;
}
