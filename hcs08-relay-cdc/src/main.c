/*
 * main.c - 6-channel relay board, controlled over USB CDC-ACM.
 *
 * Text protocol (case-insensitive, one command per line, CR and/or LF):
 *   ON <n|ALL>       pulse ON input of relay n (1..6) or of all relays
 *   OFF <n|ALL>      pulse OFF input of relay n or of all relays
 *   TOGGLE <n>       toggle relay n
 *   SET <hh>         set all relays from a hex bit mask (bit0 = relay 1, 00..3F)
 *   GET              -> "STATE hh"
 *   ONFOR <n|ALL> <s>   ON now, OFF after s seconds (1..65535)
 *   OFFFOR <n|ALL> <s>  OFF now, ON after s seconds
 *   TIMER            -> "TIMER 1:0 2:37 ..." seconds until the board switches itself
 *   SAFE [<n> ON|OFF|LAST]   safe state per relay (stored), without args: list
 *   LIMIT [<n> <s>]  max. seconds outside the safe state (stored, 0 = none)
 *   LOCK [<n> <m>]   relays n and m never ON together (stored, m = 0 clears)
 *   WATCHDOG [<s>]   no command line for s seconds -> safe states (stored, 0 = off)
 *   EVENTS           -> what the board switched by itself since the last EVENTS
 *   ID               -> identification string, incl. serial number
 *   SERIAL           -> "SERIAL <16 hex digits>" or "ERR no serial"
 *   CURRENT          -> "CURRENT 1:0.42 2:0.00 ... 6:0.00", 50 Hz RMS in A
 *   CURRENT RMS      -> same format, true RMS (incl. harmonics, noise and DC)
 *   CURRENT DC       -> same format, signed DC part ("?" = sensor zero not known yet)
 *   CURRENT ZERO     -> stores the present readings as zero points (no current!)
 *   ZC               -> zero-cross switching: on/off, delays, last switching
 *   ZC ON | ZC OFF   -> switch zero-cross switching on/off (stored)
 *   ZC CAL <n>       -> calibrate the OFF delay of relay n (AC load needed)
 *   DIAG             -> uptime, CPU reset cause, USB resets/errors, event log
 *   DIAG CLEAR       -> clear the counters and the log
 *   ADC              -> debug: mean and peak-peak of all ADC inputs, VDD
 *   HELP or ?        -> command list
 *   BOOTLOADER       -> "OK", then the board restarts as USB drive (bootloader)
 * Every command answers "OK", "STATE hh", "ID ..." or "ERR <reason>".
 */
#include "jm60.h"
#include "board.h"
#include "usb_cdc.h"
#include "relay.h"
#include "timer.h"
#include "layout.h"
#include "flash.h"
#include "serial.h"
#include "current.h"
#include "nvfix.h"
#include "diag.h"
#include "cal.h"
#include "zc.h"
#include "guard.h"

#define FW_VERSION "1.13"

/* NV option bytes, programmed together with the code.
 * NVOPT 0xFFBF: KEYEN=0, FNORED=1, SEC=10 (unsecured). NVPROT 0xFFBD: no protection. */
#ifndef HOST_TEST
const uint8_t __at(0xFFBD) nvprot = 0xFF;
const uint8_t __at(0xFFBF) nvopt  = 0x42;  /* standalone: FNORED = 1, real vectors */
#endif

static void clock_init(void)
{
    /* PEE mode: crystal -> PLL -> 48 MHz MCGOUT, 24 MHz bus (AN3560) */
#if XTAL_MHZ == 12
#define RDIV_BITS 3     /* /8  -> 1.5 MHz */
#define VDIV_BITS 8     /* x32 -> 48 MHz  */
#elif XTAL_MHZ == 4
#define RDIV_BITS 1     /* /2  -> 2 MHz   */
#define VDIV_BITS 6     /* x24 -> 48 MHz  */
#elif XTAL_MHZ == 8
#define RDIV_BITS 2     /* /4  -> 2 MHz   */
#define VDIV_BITS 6
#elif XTAL_MHZ == 16
#define RDIV_BITS 3     /* /8  -> 2 MHz   */
#define VDIV_BITS 6
#else
#error "Unsupported XTAL_MHZ"
#endif

    MCGC2 = 0x36;                       /* RANGE=high, HGO, EREFS=xtal, ERCLKEN */
    while (!(MCGSC & MCGSC_OSCINIT))
        ;
    MCGC1 = 0x80 | (RDIV_BITS << 3) | 0x03;   /* CLKS=ext (FBE), IRCLKEN, IREFSTEN */
    while ((MCGSC & (MCGSC_IREFST | MCGSC_CLKST)) != 0x08)
        ;
    MCGC3 = 0x40 | VDIV_BITS;           /* PLLS -> PBE */
    while ((MCGSC & (MCGSC_PLLST | MCGSC_LOCK)) != (MCGSC_PLLST | MCGSC_LOCK))
        ;
    MCGC1 &= 0x3F;                      /* CLKS=PLL -> PEE */
    while ((MCGSC & MCGSC_CLKST) != 0x0C)
        ;
}

/* ------------------------------------------------------------------ */
/* Command parser                                                     */
/* ------------------------------------------------------------------ */

#define LINE_MAX 32
static char line[LINE_MAX];
static uint8_t line_len;
static uint8_t line_overflow;

static const char hexdig[] = "0123456789ABCDEF";

#define RELAY_ALL ((uint8_t)((1u << RELAY_COUNT) - 1))

static void put_hex8(uint8_t v)
{
    cdc_putc(hexdig[v >> 4]);
    cdc_putc(hexdig[v & 0x0F]);
}

static char upcase(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static char *skip_ws(char *p)
{
    while (*p == ' ' || *p == '\t')
        p++;
    return p;
}

/* Compare keyword at p; returns pointer after it (and after whitespace) or 0 */
static char *match(char *p, const char *kw)
{
    while (*kw) {
        if (*p++ != *kw++)
            return 0;
    }
    if (*p != 0 && *p != ' ' && *p != '\t')
        return 0;
    return skip_ws(p);
}

static int8_t hexval(char c)
{
    if (c >= '0' && c <= '9') return (int8_t)(c - '0');
    if (c >= 'A' && c <= 'F') return (int8_t)(c - 'A' + 10);
    return -1;
}

/* Parses "1".."RELAY_COUNT" or "ALL"; returns bit mask, 0 on error */
static uint8_t parse_target(char *p)
{
    if (match(p, "ALL"))
        return RELAY_ALL;
    if (p[0] >= '1' && p[0] <= '0' + RELAY_COUNT && (p[1] == 0 || p[1] == ' '))
        return (uint8_t)(1u << (p[0] - '1'));
    return 0;
}

/* New helpers are __reentrant (locals on the stack): the direct page is full.
 * Like parse_target, *rest = text after the target (whitespace skipped) */
static uint8_t parse_target_rest(char *p, char **rest) __reentrant
{
    char *a;
    if ((a = match(p, "ALL")) != 0) {
        *rest = a;
        return RELAY_ALL;
    }
    if (p[0] >= '1' && p[0] <= '0' + RELAY_COUNT && (p[1] == 0 || p[1] == ' ')) {
        *rest = skip_ws(p + 1);
        return (uint8_t)(1u << (p[0] - '1'));
    }
    return 0;
}

/* Decimal 0..65535, alone or followed by a space; *rest = text after it */
static uint8_t parse_u16(char *p, uint16_t *v, char **rest) __reentrant
{
    uint16_t n = 0;
    uint8_t d;
    if (*p < '0' || *p > '9')
        return 0;
    while (*p >= '0' && *p <= '9') {
        d = (uint8_t)(*p++ - '0');
        if (n > 6553u || (n == 6553u && d > 5))
            return 0;                   /* > 65535 (no 32-bit multiply: library RAM) */
        n = (uint16_t)(n * 10u + d);
    }
    if (*p != 0 && *p != ' ')
        return 0;
    *v = n;
    *rest = skip_ws(p);
    return 1;
}

static uint8_t mask_index(uint8_t m) __reentrant
{
    uint8_t i = 0;
    while (m > 1) {
        m >>= 1;
        i++;
    }
    return i;
}

static void put_u16(uint16_t v) __reentrant
{
    char b[6];
    uint8_t n = 0;
    do {
        b[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        cdc_putc(b[--n]);
}

/* " 1:" ... prefix of the per-relay lists */
static void put_relay_prefix(uint8_t i) __reentrant
{
    cdc_putc(' ');
    cdc_putc((char)('1' + i));
    cdc_putc(':');
}

static void ok(void)            { cdc_puts("OK\r\n"); }

static void put_amps(uint16_t ma);

/* signed mA -> "+1.23" / "-0.05" */
static void put_amps_signed(int16_t ma)
{
    cdc_putc(ma < 0 ? '-' : '+');
    put_amps((uint16_t)(ma < 0 ? -ma : ma));
}

/* mA -> "12.34" (A, two decimals, rounded) */
static void put_amps(uint16_t ma)
{
    uint16_t a = ma / 1000, frac = (uint16_t)((ma % 1000 + 5) / 10);
    if (frac == 100) {
        a++;
        frac = 0;
    }
    if (a >= 10)
        cdc_putc((char)('0' + a / 10));
    cdc_putc((char)('0' + a % 10));
    cdc_putc('.');
    cdc_putc((char)('0' + frac / 10));
    cdc_putc((char)('0' + frac % 10));
}

/* After switching: store the new state in flash, then answer.
 * No interrupts while the flash is busy, so sampling pauses. */
static void ok_saved(void)
{
    uint8_t saved;
    current_pause();
    saved = relay_save();
    current_resume();
    if (saved)
        cdc_puts("OK\r\n");
    else
        cdc_puts("ERR state not saved\r\n");
}
static void err(const char *s)  { cdc_puts("ERR "); cdc_puts(s); cdc_puts("\r\n"); }

#ifdef HOST_TEST
extern void host_reset_hook(void);
#endif

/* Restart: request word in RAM (survives the reset, see layout.h), USB
 * detach, then an illegal opcode resets the MCU.
 * "BOOT" = stay in the bootloader, "RSET" = intentional reset -> app. */
static void restart(const char *req)
{
    volatile uint8_t *magic = HW_PTR(BOOT_MAGIC_ADDR);

    delay_ms(20);                   /* let the answer reach the host */
    diag_intentional();             /* not counted as unexpected reset */
    DisableInterrupts();
    magic[0] = (uint8_t)req[0];
    magic[1] = (uint8_t)req[1];
    magic[2] = (uint8_t)req[2];
    magic[3] = (uint8_t)req[3];
    USBCTL0 = 0;                    /* pull-up off: host sees a disconnect */
#ifdef HOST_TEST
    host_reset_hook();
#else
    __asm__(".db 0x8D");            /* illegal opcode -> reset */
#endif
}

static __xdata uint8_t unknown_cmd;            /* set by execute_cmd() for an unknown command */

/* Switches the relays in m ON or OFF (always pulses) */
static void switch_mask(uint8_t m, uint8_t on) __reentrant
{
    uint8_t i;
    for (i = 0; i < RELAY_COUNT; i++)
        if (m & (1u << i))
            relay_switch(i, on);    /* always pulse, even if state says so */
}

/* SAFE, LIMIT, LOCK, WATCHDOG: store the settings, answer */
static void guard_saved(void) __reentrant
{
    if (cal_save())
        ok();
    else
        err("flash");
}

static void execute_cmd(char *p) __reentrant
{
    char *a;
    uint8_t m, i;
    uint16_t s;

    if ((a = match(p, "ON")) != 0 || (a = match(p, "OFF")) != 0) {
        uint8_t on = (p[1] == 'N');
        if (!relay_map_valid()) { err("no pin map"); return; }
        if (!(m = parse_target_rest(a, &a))) { err("relay"); return; }
        if (*a) { err("args"); return; }          /* 1.12 ignored extra text */
        if (on && guard_locked((uint8_t)(relay_get_mask() | m))) { err("locked"); return; }
        guard_cancel(m);
        switch_mask(m, on);
        guard_update();
        ok_saved();
    } else if ((a = match(p, "ONFOR")) != 0 || (a = match(p, "OFFFOR")) != 0) {
        uint8_t on = (p[1] == 'N');
        if (!relay_map_valid()) { err("no pin map"); return; }
        if (!(m = parse_target_rest(a, &a))) { err("relay"); return; }
        if (!parse_u16(a, &s, &a) || !s || *a) { err("time"); return; }
        if (on && guard_locked((uint8_t)(relay_get_mask() | m))) { err("locked"); return; }
        switch_mask(m, on);
        guard_start(m, on, s);                    /* before saving: stores the end state */
        guard_update();
        ok_saved();
    } else if ((a = match(p, "TOGGLE")) != 0) {
        if (!relay_map_valid()) { err("no pin map"); return; }
        if (!(m = parse_target_rest(a, &a))) { err("relay"); return; }
        if (*a) { err("args"); return; }
        if (guard_locked((uint8_t)(relay_get_mask() ^ m))) { err("locked"); return; }
        guard_cancel(m);
        relay_set_mask(relay_get_mask() ^ m);
        guard_update();
        ok_saved();
    } else if ((a = match(p, "SET")) != 0) {
        int8_t h = hexval(a[0]), l = hexval(a[1]);
        if (!relay_map_valid()) { err("no pin map"); return; }
        if (h < 0) { err("mask"); return; }
        if (l < 0) { m = (uint8_t)h; if (a[1] && a[1] != ' ') { err("mask"); return; } }
        else {
            m = (uint8_t)((h << 4) | l);
            if (a[2] && a[2] != ' ') { err("mask"); return; }
        }
        if (m & (uint8_t)~RELAY_ALL) { err("mask"); return; }
        if (guard_locked(m)) { err("locked"); return; }
        guard_cancel(RELAY_ALL);
        relay_set_mask(m);
        guard_update();
        ok_saved();
    } else if (match(p, "TIMER")) {
        cdc_puts("TIMER");
        for (i = 0; i < RELAY_COUNT; i++) {
            put_relay_prefix(i);
            put_u16(guard_left(i));
        }
        cdc_puts("\r\n");
    } else if ((a = match(p, "SAFE")) != 0) {
        if (!*a) {
            cdc_puts("SAFE");
            for (i = 0; i < RELAY_COUNT; i++) {
                put_relay_prefix(i);
                cdc_puts(gcfg.safe[i] == SAFE_ON ? "ON" : gcfg.safe[i] == SAFE_OFF ? "OFF" : "LAST");
            }
            cdc_puts("\r\n");
            return;
        }
        if (!(m = parse_target_rest(a, &a)) || m == RELAY_ALL) { err("relay"); return; }
        i = mask_index(m);
        if (match(a, "ON")) {
            if (gcfg.lock[i] != LOCK_NONE) { err("locked"); return; }
            gcfg.safe[i] = SAFE_ON;
        } else if (match(a, "OFF")) {
            gcfg.safe[i] = SAFE_OFF;
        } else if (match(a, "LAST")) {
            if (gcfg.limit[i]) { err("limit set"); return; }
            gcfg.safe[i] = SAFE_LAST;
        } else {
            err("args");
            return;
        }
        guard_update();
        guard_saved();
    } else if ((a = match(p, "LIMIT")) != 0) {
        if (!*a) {
            cdc_puts("LIMIT");
            for (i = 0; i < RELAY_COUNT; i++) {
                put_relay_prefix(i);
                put_u16(gcfg.limit[i]);
            }
            cdc_puts("\r\n");
            return;
        }
        if (!(m = parse_target_rest(a, &a)) || m == RELAY_ALL) { err("relay"); return; }
        if (!parse_u16(a, &s, &a) || *a) { err("time"); return; }
        i = mask_index(m);
        if (s && gcfg.safe[i] == SAFE_LAST) { err("no safe state"); return; }
        gcfg.limit[i] = s;
        guard_update();
        guard_saved();
    } else if ((a = match(p, "LOCK")) != 0) {
        uint8_t j, k;
        if (!*a) {
            cdc_puts("LOCK");
            for (i = 0; i < RELAY_COUNT; i++) {
                put_relay_prefix(i);
                if (gcfg.lock[i] == LOCK_NONE)
                    cdc_putc('-');
                else
                    cdc_putc((char)('1' + gcfg.lock[i]));
            }
            cdc_puts("\r\n");
            return;
        }
        if (!(m = parse_target_rest(a, &a)) || m == RELAY_ALL) { err("relay"); return; }
        i = mask_index(m);
        if (a[0] == '0' && a[1] == 0) {           /* LOCK n 0: remove the pair */
            j = gcfg.lock[i];
            if (j != LOCK_NONE)
                gcfg.lock[j] = LOCK_NONE;
            gcfg.lock[i] = LOCK_NONE;
            guard_saved();
            return;
        }
        if (!(m = parse_target_rest(a, &a)) || m == RELAY_ALL || *a) { err("relay"); return; }
        j = mask_index(m);
        if (j == i) { err("relay"); return; }
        if (gcfg.safe[i] == SAFE_ON || gcfg.safe[j] == SAFE_ON) { err("safe on"); return; }
        if ((relay_get_mask() & (1u << i)) && (relay_get_mask() & (1u << j))) { err("both on"); return; }
        k = gcfg.lock[i];                         /* old partners lose their pair */
        if (k != LOCK_NONE)
            gcfg.lock[k] = LOCK_NONE;
        k = gcfg.lock[j];
        if (k != LOCK_NONE)
            gcfg.lock[k] = LOCK_NONE;
        gcfg.lock[i] = j;
        gcfg.lock[j] = i;
        guard_saved();
    } else if ((a = match(p, "WATCHDOG")) != 0) {
        if (!*a) {
            cdc_puts("WATCHDOG ");
            put_u16(gcfg.watchdog);
            cdc_puts("\r\n");
            return;
        }
        if (!parse_u16(a, &s, &a) || *a) { err("time"); return; }
        gcfg.watchdog = s;
        guard_kick();
        guard_saved();
    } else if (match(p, "EVENTS")) {
        static const char *const why[GEV_COUNT] = { "TIMER", "LIMIT", "WATCHDOG", "LOCKED" };
        uint8_t r, any = 0;
        cdc_puts("EVENTS");
        for (i = 0; i < RELAY_COUNT; i++)
            for (r = 0; r < GEV_COUNT; r++)
                if (guard_events(r) & (1u << i)) {
                    put_relay_prefix(i);
                    cdc_puts(why[r]);
                    any = 1;
                }
        if (!any)
            cdc_puts(" -");
        cdc_puts("\r\n");
        guard_events_clear();
    } else if (match(p, "GET") || match(p, "STATE")) {
        cdc_puts("STATE ");
        put_hex8(relay_get_mask());
        cdc_puts("\r\n");
    } else if (match(p, "ID")) {
        static __xdata char ser[SERIAL_STR_LEN + 1];
        serial_get(ser);
        cdc_puts("ID " USB_PRODUCT_STR " FW " FW_VERSION " SN ");
        cdc_puts(ser);
        cdc_puts("\r\n");
    } else if (match(p, "SERIAL")) {
        static __xdata char ser[SERIAL_STR_LEN + 1];
        if (serial_get(ser)) {
            cdc_puts("SERIAL ");
            cdc_puts(ser);
            cdc_puts("\r\n");
        } else {
            err("no serial");
        }
    } else if ((a = match(p, "CURRENT")) != 0) {
        uint8_t rms = match(a, "RMS") != 0, dc = match(a, "DC") != 0;
        uint8_t zero = match(a, "ZERO") != 0;
        uint16_t i50, irms;
        char *tr = match(a, "TRACE");
        if (tr) {                       /* debug: raw samples of one sensor */
            if (!(m = parse_target(tr)) || m == RELAY_ALL) { err("relay"); return; }
            for (i = 0; m != 1; i++)
                m >>= 1;
            current_trace(i);
            ok();
            return;
        }
        if (*a && !rms && !dc && !zero) { err("args"); return; }
        if (!current_available()) {
            /* FOPT bit 6 (FNORED) must be 0 and FPROT must be 0xDA, see
             * layout.h. 0x7E/0xFF here means the programmer overwrote
             * NVOPT/NVPROT (USBDM -unsecure). */
            cdc_puts("ERR no interrupt vector - FOPT ");
            put_hex8(FOPT);
            cdc_puts(" FPROT ");
            put_hex8(FPROT);
            cdc_puts(" - send NVFIX to repair\r\n");
            return;
        }
        if (!current_get(0, &i50, &irms)) { err("no data yet"); return; }
        if (zero) {
            if (current_zero_store()) ok(); else err("flash");
            return;
        }
        cdc_puts("CURRENT");
        for (i = 0; i < RELAY_COUNT; i++) {
            cdc_putc(' ');
            cdc_putc((char)('1' + i));
            cdc_putc(':');
            if (dc) {
                int16_t idc;
                uint8_t src = current_get_dc(i, &idc);
                put_amps_signed(idc);
                if (src != CURRENT_ZERO_KNOWN)
                    cdc_putc('?');
            } else {
                current_get(i, &i50, &irms);
                put_amps(rms ? irms : i50);
            }
        }
        cdc_puts("\r\n");
    } else if ((a = match(p, "ZC")) != 0) {
        if (!*a) {
            zc_report();
            ok();
        } else if (match(a, "ON") || match(a, "OFF")) {
            zc_set_enabled(a[1] == 'N');
            ok();
        } else if ((a = match(a, "CAL")) != 0) {
            if (!(m = parse_target(a)) || m == RELAY_ALL) { err("relay"); return; }
            for (i = 0; m != 1; i++)
                m >>= 1;
            m = zc_calibrate(i);
            if (m == 0) {
                zc_report();
                ok_saved();
            } else {
                static const char *const why[] = { "", "no AC load", "no zero crossings",
                                                   "flash", "no current measurement" };
                err(why[m]);
            }
        } else {
            err("args");
        }
    } else if ((a = match(p, "DIAG")) != 0) {
        if (match(a, "CLEAR")) {
            diag_clear();
            ok();
        } else if (!*a) {
            diag_report();
            ok();
        } else {
            err("args");
        }
    } else if (match(p, "ADC")) {
        current_adc_report();
        ok();
    } else if (match(p, "BOOTLOADER")) {
        ok();
        restart("BOOT");
    } else if (match(p, "NVFIX")) {
        /* Not in HELP: repairs NVPROT/NVOPT of boards programmed with
         * USBDM -unsecure (see nvfix.c) */
        current_pause();
        m = nvfix_run();
        current_resume();
        if (m == NVFIX_OK) {
            cdc_puts("OK nothing to do\r\n");
        } else if (m == NVFIX_RESET) {
            cdc_puts("OK fixed, restarting\r\n");
            restart("RSET");
        } else {
            cdc_puts("ERR nvfix ");
            put_hex8(m);
            cdc_puts(" FOPT ");
            put_hex8(FOPT);
            cdc_puts(" FPROT ");
            put_hex8(FPROT);
            cdc_puts("\r\n");
        }
    } else if (match(p, "HELP") || match(p, "?")) {
        cdc_puts("ON <n|ALL>, OFF <n|ALL>, TOGGLE <n>, SET <hex>, GET, ID, SERIAL,\r\n"
                 "ONFOR <n|ALL> <s>, OFFFOR <n|ALL> <s>, TIMER, EVENTS,\r\n"
                 "SAFE [<n> ON|OFF|LAST], LIMIT [<n> <s>], LOCK [<n> <m>], WATCHDOG [<s>],\r\n"
                 "CURRENT [RMS|DC|ZERO], ZC [ON|OFF|CAL <n>], DIAG [CLEAR],\r\n"
                 "ADC, BOOTLOADER\r\n");
    } else {
        unknown_cmd = 1;
        /* Echo what was received, so wrong line endings or stray bytes
         * (backspace, escape sequences) can be seen. Non-printable bytes
         * are shown as <hh>. */
        cdc_puts("ERR command '");
        for (; *p; p++) {
            if (*p >= 0x20 && *p < 0x7F) {
                cdc_putc(*p);
            } else {
                cdc_putc('<');
                put_hex8((uint8_t)*p);
                cdc_putc('>');
            }
        }
        cdc_puts("'\r\n");
    }
}

static void execute(char *p) __reentrant
{
    p = skip_ws(p);
    if (*p == 0)
        return;
    unknown_cmd = 0;
    execute_cmd(p);
    if (!unknown_cmd)
        guard_kick();               /* any known command restarts the watchdog */
}

static void feed(char c)
{
    if (c == '\r' || c == '\n') {
        if (line_overflow) {
            err("too long");
        } else if (line_len) {
            line[line_len] = 0;
            execute(line);
        }
        line_len = 0;
        line_overflow = 0;
        return;
    }
    if (c == 0x08 || c == 0x7F) {       /* backspace / delete from a terminal */
        if (line_len)
            line_len--;
        return;
    }
    if (line_len < LINE_MAX - 1)
        line[line_len++] = upcase(c);
    else
        line_overflow = 1;
}

/* Called by the SDCC startup code before RAM initialisation. The COP
 * watchdog is enabled out of reset, so switch it off first thing. */
unsigned char _sdcc_external_startup(void)
{
    volatile uint8_t *p;
    SOPT1 = SOPT1_STOPE;        /* write-once: COP watchdog off, STOP allowed */
    /* The SDCC hc08 startup code does not clear uninitialised variables:
     * zero 0x00B0-0x0BFF (all variables; stack and request word untouched) */
    for (p = HW_PTR(0x00B0); p != HW_PTR(0x0C00); p++)
        *p = 0;
    return 0;                   /* 0 = go on and initialise RAM */
}

/* Tells the bootloader that this firmware starts fine (crash counter = 0,
 * see boot/decide.c). Missing TPM1 ticks consumed by delay_ms() only make
 * the confirmation come a bit later. */
static __xdata uint8_t confirmed;

static void boot_confirm(void)
{
    volatile uint8_t *cnt = HW_PTR(BOOT_COUNT_ADDR);
    cnt[0] = 0;
    cnt[1] = 0xFF;
}

/* __reentrant: the 32-bit compare would need direct page RAM in main() */
static void confirm_check(void) __reentrant
{
    if (!confirmed && timer_ms() >= APP_CONFIRM_MS) {
        confirmed = 1;
        boot_confirm();             /* running fine: clear crash counter */
    }
}

void main(void)
{
    uint8_t buf[64];
    uint8_t n, i;

    diag_init(SRS);             /* reset cause, before anything else */
    clock_init();
    timer_init();
    flash_init();               /* flash clock, for the saved relay state */
    cal_init();                 /* zero-cross delays, sensor zero points */
    relay_init();               /* relays to their saved state */
    usb_init();
    current_init();
    EnableInterrupts();         /* only the TPM2 sampling interrupt */
    guard_init();               /* watchdog, limits: after current_init (time base) */

    for (;;) {
        usb_poll();
        current_task();
        confirm_check();
        guard_poll();                   /* ONFOR/OFFFOR, LIMIT, WATCHDOG */
        n = cdc_read(buf);
        for (i = 0; i < n; i++)
            feed((char)buf[i]);
    }
}
