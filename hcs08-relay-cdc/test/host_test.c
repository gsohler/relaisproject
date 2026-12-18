/*
 * host_test.c - Runs the firmware's USB stack and command parser on the host
 * against a simple model of the JM60 SIE (buffer descriptors + STAT FIFO of 1).
 *
 *   make test
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

uint8_t host_mem[0x10000];

#define main firmware_main
#include "../src/main.c"
#include "../src/nvstate.h"
#include "../src/current.h"
#include <math.h>

/* ---- ADC model: per channel a 50 Hz current (A rms), phase, harmonic,
 * noise; sampled at the simulated time in ms ---- */
static double sim_ms;
static double cur_a[16], cur_ph[16], cur_h3[16], cur_noise[16], cur_hz[16];
static uint16_t adc_fixed[32];
static double cur_dc[16], zero_adc = 2040;

/* ---- relay model (zero-cross tests): the contact opens delay_true ms after
 * the start of the OFF pulse; the arc then burns until the next current
 * zero, so the current stops at the first zero after the opening ---- */
static int relay_model;
static double coil_offset;      /* ADC steps added while a coil is energized */
static int conducting[16];
static double cut_ms[16], delay_true[16], open_ms[16], open_amp[16];
static int fired_zc[16];

/* load current without DC. shape 0: sine (+3rd harmonic); shape 1: a
 * rectifier/capacitor load (LED lamp) drawing a decaying pulse from 2.5 to
 * 7.5 ms of every half period, zero in between (like the measured trace) */
static int cur_shape[16];
static double i_model(int ch, double t)
{
    double f = cur_hz[ch] ? cur_hz[ch] : 50.0, w = 2 * M_PI * f * t / 1000.0 + cur_ph[ch];
    if (cur_shape[ch] == 1) {
        double ph = fmod(w, M_PI);
        if (ph < 0) ph += M_PI;
        double sg = fmod(w, 2 * M_PI);
        if (sg < 0) sg += 2 * M_PI;
        sg = sg < M_PI ? 1 : -1;
        if (ph < 0.25 * M_PI || ph > 0.75 * M_PI)
            return 0;
        return sg * cur_a[ch] * 2.0 * (1.0 - (ph - 0.25 * M_PI) / (0.5 * M_PI));
    }
    return cur_a[ch] * sqrt(2) * (sin(w) + cur_h3[ch] * sin(3 * w));
}

/* first time >= t at which the current is zero (the arc goes out) */
static double next_zero(int ch, double t)
{
    double f = cur_hz[ch] ? cur_hz[ch] : 50.0, w = 2 * M_PI * f / 1000.0;
    if (cur_shape[ch] == 0 && cur_h3[ch] == 0) {
        double k = ceil((w * t + cur_ph[ch]) / M_PI);
        return (k * M_PI - cur_ph[ch]) / w;
    }
    double i0 = i_model(ch, t);
    if (i0 == 0)
        return t;
    for (double u = t; u < t + 30; u += 0.002) {
        double i = i_model(ch, u);
        if (i == 0 || (i > 0) != (i0 > 0))
            return u;
    }
    return t + 30;
}

static void contact_opens(int ch, double t)
{
    open_ms[ch] = t;
    open_amp[ch] = i_model(ch, t);                  /* A at opening */
    cut_ms[ch] = cur_a[ch] ? next_zero(ch, t) : t;
}
static const uint8_t sensor_ch[6] = CURRENT_ADC_CHANNELS;
uint16_t host_adc(uint8_t adc_ch)
{
    int ch = -1;                        /* model arrays are indexed by relay */
    if (adc_ch >= 16)
        return adc_fixed[adc_ch & 31];
    for (int i = 0; i < 6; i++)
        if (sensor_ch[i] == adc_ch)
            ch = i;
    if (ch < 0)
        return 2040;                    /* not a sensor: idle level */
    double lsb_a = CURRENT_UA_PER_LSB / 1e6;            /* A per step */
    double f = cur_hz[ch] ? cur_hz[ch] : 50.0, w = 2 * M_PI * f * sim_ms / 1000.0;
    double i = i_model(ch, sim_ms) + cur_dc[ch];
    (void)w;
    if (relay_model && (!conducting[ch] || sim_ms >= cut_ms[ch]))
        i = 0;                                          /* contact open, arc out */
    double v = zero_adc + i / lsb_a + cur_noise[ch] * ((rand() % 2001) / 1000.0 - 1.0);
    if (relay_model && coil_offset) {               /* coil current shifts the ground */
        static const uint8_t pins_c[6][2] = RELAY_PINS;
        for (int r = 0; r < 6; r++)
            for (int o = 0; o < 2; o++)
                if ((host_mem[(pins_c[r][o] >> 4) * 2] >> (pins_c[r][o] & 7)) & 1)
                    v += coil_offset;
    }
    if (v < 0) v = 0;
    if (v > 4095) v = 4095;
    return (uint16_t)lround(v);
}

static void run_window(void)
{
    for (int k = 0; k < CURRENT_SAMPLES; k++) {
        current_isr();
        sim_ms += 1.0;
    }
    current_task();
}
#include "../src/usb_desc.h"
#undef main

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int bd_index(int ep, int in) { return ep == 0 ? (in ? 0 : 1) : 1 + ep; }
static volatile bd_t *bd(int ep, int in) { return &BDT[bd_index(ep, in)]; }
static uint8_t *bdbuf(volatile bd_t *b) { return host_mem + USB_RAM_BASE + ((unsigned)b->epadr << 2); }

static void token_done(int ep, int in)
{
    STAT = (uint8_t)((ep << 4) | (in ? STAT_IN : 0));
    INTSTAT |= INT_TOKDNE;
    usb_poll();
    CHECK(!(INTSTAT & INT_TOKDNE), "TOKDNE not cleared");
}

static void bus_reset(void)
{
    INTSTAT |= INT_USBRST;
    usb_poll();
}

/* host sends SETUP */
static void setup(uint8_t t, uint8_t r, uint16_t v, uint16_t i, uint16_t l)
{
    volatile bd_t *b = bd(0, 0);
    uint8_t pkt[8] = { t, r, v & 0xFF, v >> 8, i & 0xFF, i >> 8, l & 0xFF, l >> 8 };
    CHECK(b->stat & BD_OWN, "EP0 OUT not armed for SETUP (req %02x)", r);
    memcpy(bdbuf(b), pkt, 8);
    b->cnt = 8;
    b->stat = (uint8_t)(PID_SETUP << 2);
    CTL |= CTL_TSUSPEND;
    token_done(0, 0);
    CHECK(!(CTL & CTL_TSUSPEND), "TSUSPEND not cleared");
}

/* host sends IN token; returns length, -1 = NAK, -2 = STALL */
static int in_token(int ep, uint8_t *out, int *data1)
{
    volatile bd_t *b = bd(ep, 1);
    if (!(b->stat & BD_OWN))
        return -1;
    if ((b->stat & BD_BDTSTALL) || (EPCTL(ep) & EPCTL_EPSTALL))
        return -2;
    int n = b->cnt;
    memcpy(out, bdbuf(b), n);
    if (data1) *data1 = !!(b->stat & BD_DATA1);
    b->stat = (uint8_t)(PID_IN << 2);
    token_done(ep, 1);
    return n;
}

/* host sends OUT; returns 0 ok, -1 NAK */
static int out_token(int ep, const uint8_t *d, int n, int data1)
{
    volatile bd_t *b = bd(ep, 0);
    if (!(b->stat & BD_OWN))
        return -1;
    if ((b->stat & BD_DTS) && !!(b->stat & BD_DATA1) != data1)
        return -3;      /* toggle mismatch: data ignored */
    memcpy(bdbuf(b), d, n);
    b->cnt = (uint8_t)n;
    b->stat = (uint8_t)(PID_OUT << 2);
    token_done(ep, 0);
    return 0;
}

/* complete control read: collects data, then does status OUT */
static int control_read(uint8_t t, uint8_t r, uint16_t v, uint16_t i, uint16_t l, uint8_t *buf)
{
    int total = 0, n, d1, expect = 1;
    setup(t, r, v, i, l);
    for (;;) {
        n = in_token(0, buf + total, &d1);
        if (n == -2) return -2;
        CHECK(n >= 0, "control read NAK");
        if (n < 0) return -1;
        CHECK(d1 == expect, "EP0 IN toggle wrong");
        expect ^= 1;
        total += n;
        if (n < EP0_SIZE || total >= l) break;
    }
    CHECK(out_token(0, (uint8_t *)"", 0, 1) == 0, "status OUT refused");
    return total;
}

static int control_write(uint8_t t, uint8_t r, uint16_t v, uint16_t i, const uint8_t *data, uint16_t l)
{
    uint8_t tmp[8];
    int d1;
    setup(t, r, v, i, l);
    if (l) {
        int rc = out_token(0, data, l, 1);
        CHECK(rc == 0, "data OUT refused rc=%d", rc);
    }
    int n = in_token(0, tmp, &d1);
    if (n == -2) return -2;
    CHECK(n == 0 && d1 == 1, "status IN not ZLP DATA1 (n=%d)", n);
    return 0;
}

static int ep3_toggle_host = 0;
static int bulk_rx(char *out)
{
    int total = 0, n, d1;
    for (int k = 0; k < 20; k++) {
        usb_poll();
        n = in_token(3, (uint8_t *)out + total, &d1);
        if (n < 0) break;
        CHECK(d1 == ep3_toggle_host, "EP3 toggle");
        ep3_toggle_host ^= 1;
        total += n;
    }
    out[total] = 0;
    return total;
}

/* ---- pulse log: records every pin at its active (high) level during a delay ---- */
static char pulse_log[1024];
static const char *inject_on_pause;     /* sent as bulk OUT during a >=1000 ms pause */
static int ep2_toggle_host;

static char capture[4096];
static int capture_len, capturing;

static int isr_in_delay;
static void relay_pins_model(void)
{
    if (!relay_model)
        return;
    static const uint8_t pins_h[6][2] = RELAY_PINS;
    for (int r = 0; r < 6; r++) {
        int on_act = (host_mem[(pins_h[r][0] >> 4) * 2] >> (pins_h[r][0] & 7)) & 1;
        int off_act = (host_mem[(pins_h[r][1] >> 4) * 2] >> (pins_h[r][1] & 7)) & 1;
        if (on_act) { conducting[r] = 1; cut_ms[r] = 1e18; fired_zc[r] = 0; }
        if (off_act && conducting[r] && cut_ms[r] > 1e17)   /* direct OFF pulse */
            contact_opens(r, sim_ms + delay_true[r]);
    }
}

/* zero-cross pulse started by the ISR at tick start + cnt / 24000 ms */
void host_zc_fire(uint16_t tick, uint16_t cnt)
{
    (void)tick;
    static const uint8_t pins_h[6][2] = RELAY_PINS;
    for (int r = 0; r < 6; r++)
        if (zci.fire_port == HW_PTR((pins_h[r][1] >> 4) * 2) &&
            zci.fire_mask == (1 << (pins_h[r][1] & 7))) {
            fired_zc[r] = 1;
            if (relay_model)
                contact_opens(r, sim_ms + cnt / 24000.0 + delay_true[r]);
        }
}

void host_delay_hook(uint16_t ms)
{
    relay_pins_model();
    if (isr_in_delay) {
        for (uint16_t k = 0; k < ms; k++) {
            current_isr();
            sim_ms += 1;
        }
    } else {
        sim_ms += ms;
    }
    if (capturing) {                    /* host keeps reading during long commands */
        int d1, n;
        usb_poll();
        n = in_token(3, (uint8_t *)capture + capture_len, &d1);
        if (n > 0 && capture_len + n < (int)sizeof(capture) - 64) {
            capture_len += n;
            ep3_toggle_host ^= 1;
        } else if (n == 0) {
            ep3_toggle_host ^= 1;
        }
    }
    for (int port = 0; port < 7; port++) {
        uint8_t act = host_mem[port * 2] & host_mem[port * 2 + 1];
        for (int bit = 0; bit < 8; bit++) {
            if (act & (1 << bit)) {
                char t[16];
                if (ms == RELAY_PULSE_MS) snprintf(t, sizeof t, "P%c%d ", 'A' + port, bit);
                else snprintf(t, sizeof t, "P%c%d:%d ", 'A' + port, bit, ms);
                if (strlen(pulse_log) + strlen(t) < sizeof pulse_log)
                    strcat(pulse_log, t);
            }
        }
    }
    if (inject_on_pause && ms >= 1000) {
        const char *c = inject_on_pause;
        inject_on_pause = 0;
        volatile bd_t *b = bd(2, 0);
        memcpy(bdbuf(b), c, strlen(c));
        b->cnt = (uint8_t)strlen(c);
        b->stat = (uint8_t)(PID_OUT << 2);
        ep2_toggle_host ^= 1;
        token_done(2, 0);
    }
}

/* time base of guard.c in the host test */
uint32_t host_now_ms(void) { return (uint32_t)sim_ms; }

/* main loop for n seconds: guard_poll() every 100 ms */
static void run_s(int n)
{
    for (int k = 0; k < n * 10; k++) {
        sim_ms += 100;
        guard_poll();
    }
}

static uint8_t header_ok_test(uint16_t p)
{
    return host_mem[p] != 0xFF && (uint8_t)~host_mem[p] == host_mem[p + 1];
}

static int reset_requested;
void host_reset_hook(void) { reset_requested = 1; }

static void expect_pulses(const char *want)
{
    size_t l = strlen(pulse_log);
    if (l && pulse_log[l - 1] == ' ') pulse_log[l - 1] = 0;
    CHECK(strcmp(pulse_log, want) == 0, "pulses: got '%s' want '%s'", pulse_log, want);
    pulse_log[0] = 0;
}

static void send_cmd(const char *s)
{
    uint8_t buf[64];
    int rc = out_token(2, (const uint8_t *)s, (int)strlen(s), ep2_toggle_host);
    CHECK(rc == 0, "bulk OUT refused rc=%d", rc);
    ep2_toggle_host ^= 1;
    /* firmware main loop body */
    usb_poll();
    uint8_t n;
    while ((n = cdc_read(buf)) != 0) {   /* main loop until nothing is pending */
        for (uint8_t i = 0; i < n; i++) feed((char)buf[i]);
        usb_poll();
    }
}

static void expect_reply(const char *cmd, const char *reply)
{
    char rx[512];
    send_cmd(cmd);
    bulk_rx(rx);
    CHECK(strcmp(rx, reply) == 0, "cmd '%s': got '%s' want '%s'", cmd, rx, reply);
}

static void reconnect(void)
{
    usb_init();
    bus_reset();
    CHECK(control_write(0x00, 5, 7, 0, 0, 0) == 0, "set address again");
    CHECK(control_write(0x00, 9, 1, 0, 0, 0) == 0, "set configuration again");
    CHECK(control_write(0x21, 0x22, 3, 0, 0, 0) == 0, "DTR again");
    ep2_toggle_host = ep3_toggle_host = 0;
}

/* NVFIX: boot page 0xFE00-0xFFFF as left by USBDM -unsecure */
extern int host_flash_ops;
static void nv_page(uint8_t nvprot, uint8_t nvopt, uint8_t fprot, uint8_t fopt, uint16_t reset_vec)
{
    int i;
    for (i = 0; i < 0x200; i++)
        host_mem[0xFE00 + i] = 0xFF;
    for (i = 0; i < 0x80; i++)               /* end of the bootloader code */
        host_mem[0xFE00 + i] = (uint8_t)(i * 7 + 1);
    memcpy(host_mem + 0xFFA0, "\x12\x34\x56\x78\x9A\xBC\xDE\xF0\x55\xAA", 10);
    for (i = 0xFFC0; i < 0xFFFE; i += 2) {   /* bootloader vectors */
        host_mem[i] = 0xF0; host_mem[i + 1] = (uint8_t)i;
    }
    host_mem[0xFFFE] = (uint8_t)(reset_vec >> 8);
    host_mem[0xFFFF] = (uint8_t)reset_vec;
    host_mem[0xFFBD] = nvprot;
    host_mem[0xFFBF] = nvopt;
    host_mem[0x1824] = fprot;                /* FPROT, FOPT: copies made by the reset */
    host_mem[0x1821] = fopt;
    reset_requested = 0;
    memset(host_mem + BOOT_MAGIC_ADDR, 0, 4);
}

static void test_nvfix(void)
{
    uint8_t save[0x200], want[0x200], fprot = host_mem[0x1824], fopt = host_mem[0x1821];
    int ops;
    memcpy(save, host_mem + 0xFE00, 0x200);

    /* correct and active */
    nv_page(0xDA, 0x3E, 0xDA, 0x02, 0xDC00);
    expect_reply("NVFIX\n", "OK nothing to do\r\n");
    CHECK(!reset_requested, "nvfix: no reset when ok");

    /* USBDM -unsecure: NVPROT erased, NVOPT 0xFE -> page erase + rewrite */
    nv_page(0xFF, 0xFE, 0xFF, 0xC2, 0xDC00);
    memcpy(want, host_mem + 0xFE00, 0x200);
    want[0x1BD] = 0xDA;
    want[0x1BF] = 0x3E;
    expect_reply("CURRENT\n", "ERR no interrupt vector - FOPT C2 FPROT FF - send NVFIX to repair\r\n");
    expect_reply("NVFIX\n", "OK fixed, restarting\r\n");
    CHECK(memcmp(host_mem + 0xFE00, want, 0x200) == 0, "nvfix: page rewritten");
    CHECK(reset_requested && !memcmp(host_mem + BOOT_MAGIC_ADDR, "RSET", 4) && USBCTL0 == 0,
          "nvfix: reset request");
    reconnect();

    /* both erased -> only two bytes programmed, no erase */
    nv_page(0xFF, 0xFF, 0xFF, 0xC2, 0xDC00);
    memcpy(want, host_mem + 0xFE00, 0x200);
    want[0x1BD] = 0xDA;
    want[0x1BF] = 0x3E;
    ops = host_flash_ops;
    expect_reply("NVFIX\n", "OK fixed, restarting\r\n");
    CHECK(host_flash_ops - ops == 2, "nvfix: %d flash ops, want 2", host_flash_ops - ops);
    CHECK(memcmp(host_mem + 0xFE00, want, 0x200) == 0, "nvfix: two bytes");
    reconnect();

    /* wrong values, but the page is protected */
    nv_page(0xC0, 0xFE, 0xC0, 0xC2, 0xDC00);
    memcpy(want, host_mem + 0xFE00, 0x200);
    expect_reply("NVFIX\n", "ERR nvfix 03 FOPT C2 FPROT C0\r\n");
    CHECK(memcmp(host_mem + 0xFE00, want, 0x200) == 0 && !reset_requested, "nvfix: protected untouched");

    /* reset vector not in the bootloader -> refuse */
    nv_page(0xFF, 0xFE, 0xFF, 0xC2, 0x1960);
    memcpy(want, host_mem + 0xFE00, 0x200);
    expect_reply("NVFIX\n", "ERR nvfix 04 FOPT C2 FPROT FF\r\n");
    CHECK(memcmp(host_mem + 0xFE00, want, 0x200) == 0 && !reset_requested, "nvfix: no bootloader");

    memcpy(host_mem + 0xFE00, save, 0x200);
    host_mem[0x1824] = fprot;
    host_mem[0x1821] = fopt;
}

int main(void)
{
    uint8_t buf[256];
    int n;

    memset(host_mem + 0x10B0, 0xFF, 0x1800 - 0x10B0);   /* erased flash block */
    cal_init();                          /* erased: defaults */
    relay_init();                        /* nothing saved: all OFF */
    expect_pulses("PE1 PE3 PE5 PE7 PF1 PF3");
    CHECK(PTEDD == 0xFF && PTED == 0x00 && PTFDD == 0x0F, "relay init");
    usb_init();
    CHECK((USBCTL0 & 0x45) == 0x45 && (CTL & CTL_USBEN), "usb_init regs");
    bus_reset();

    n = control_read(0x80, 6, 0x0100, 0, 64, buf);
    CHECK(n == 18 && buf[0] == 18 && buf[1] == 1 && buf[7] == EP0_SIZE, "device desc n=%d", n);

    CHECK(control_write(0x00, 5, 7, 0, 0, 0) == 0, "set address");
    CHECK(ADDR == 7, "address not applied (ADDR=%d)", ADDR);

    n = control_read(0x80, 6, 0x0200, 0, 9, buf);
    CHECK(n == 9 && buf[2] == USB_CONFIG_DESC_LEN, "config desc header");
    n = control_read(0x80, 6, 0x0200, 0, 255, buf);
    CHECK(n == USB_CONFIG_DESC_LEN, "config desc full n=%d", n);
    /* walk descriptors: lengths must add up exactly */
    { int p = 0, cnt = 0; while (p < n) { CHECK(buf[p] > 0, "zero length desc"); p += buf[p]; cnt++; }
      CHECK(p == n && cnt == 10, "descriptor chain p=%d cnt=%d", p, cnt); }
    /* exactly 64 requested -> 2 full packets, no ZLP needed */
    n = control_read(0x80, 6, 0x0200, 0, 64, buf);
    CHECK(n == 64, "config 64 n=%d", n);

    n = control_read(0x80, 6, 0x0300, 0, 255, buf);
    CHECK(n == 4 && buf[2] == 0x09 && buf[3] == 0x04, "lang id");
    n = control_read(0x80, 6, 0x0302, 0x0409, 255, buf);
    CHECK(n == 2 + 2 * (int)strlen(USB_PRODUCT_STR), "product string n=%d", n);
    CHECK(control_read(0x80, 6, 0x0600, 0, 10, buf) == -2, "device qualifier must stall");
    /* after a stall the next SETUP must work */
    n = control_read(0x80, 6, 0x0100, 0, 18, buf);
    CHECK(n == 18, "request after stall");

    CHECK(control_write(0x00, 9, 1, 0, 0, 0) == 0, "set configuration");
    n = control_read(0x80, 8, 0, 0, 1, buf);
    CHECK(n == 1 && buf[0] == 1, "get configuration");

    uint8_t lc[7] = { 0x80, 0x25, 0, 0, 0, 0, 8 };     /* 9600 8N1 */
    CHECK(control_write(0x21, 0x20, 0, 0, lc, 7) == 0, "set line coding");
    n = control_read(0xA1, 0x21, 0, 0, 7, buf);
    CHECK(n == 7 && memcmp(buf, lc, 7) == 0, "get line coding");

    /* port closed (DTR low): output is dropped, relays still switch */
    send_cmd("ON 1\n");
    expect_pulses("PE0");
    char rx[512];
    CHECK(bulk_rx(rx) == 0, "no output without DTR");

    CHECK(control_write(0x21, 0x22, 3, 0, 0, 0) == 0, "set control line state");

    expect_reply("on 3\r\n", "OK\r\n");
    expect_pulses("PE4");
    CHECK(PTED == 0 && PTFD == 0, "pins back to idle");
    expect_reply("GET\n", "STATE 05\r\n");
    expect_reply("ON 3\n", "OK\r\n");      /* ON always pulses */
    expect_pulses("PE4");
    expect_reply("SET 25\n", "OK\r\n");    /* 05 -> 25: only R6 changes */
    expect_pulses("PF2");
    expect_reply("GET\n", "STATE 25\r\n");
    expect_reply("SET 7F\n", "ERR mask\r\n");  /* only 6 relays */
    expect_reply("OFF ALL\n", "OK\r\n");
    expect_pulses("PE1 PE3 PE5 PE7 PF1 PF3");
    expect_reply("TOGGLE 6\n", "OK\r\n");
    expect_pulses("PF2");
    expect_reply("ON 7\n", "ERR relay\r\n");
    expect_reply("ON 9\n", "ERR relay\r\n");
    expect_reply("FOO\n", "ERR command 'FOO'\r\n");
    expect_reply("\x1b[AX\n", "ERR command '<1B>[AX'\r\n");
    expect_reply("IDX\x7f\n", "ID 6-Channel Relay Board FW 1.13 SN NOSERIAL\r\n");  /* backspace */
    expect_reply("ON 2\nON 4\nGET\n", "OK\r\nOK\r\nSTATE 2A\r\n");
    expect_pulses("PE2 PE6");
    /* command split across two packets */
    send_cmd("ON ");
    expect_reply("5\n", "OK\r\n");
    expect_pulses("PF0");

    /* debug commands are gone */
    expect_reply("PULSE PTA3\n", "ERR command 'PULSE PTA3'\r\n");
    expect_reply("SCAN\n", "ERR command 'SCAN'\r\n");
    expect_pulses("");

    /* BOOTLOADER: OK, magic word in RAM, USB detached, reset */
    expect_reply("BOOTLOADER\n", "OK\r\n");
    CHECK(reset_requested && !memcmp(host_mem + BOOT_MAGIC_ADDR, "BOOT", 4) && USBCTL0 == 0,
          "bootloader request");
    memset(host_mem + BOOT_MAGIC_ADDR, 0, 4);
    reconnect();                            /* back to normal for the rest */

    test_nvfix();

    /* long output (>64 bytes) spans packets */
    send_cmd("HELP\n");
    n = bulk_rx(rx);
    CHECK(strstr(rx, "TOGGLE") != NULL, "help n=%d", n);
    /* 16 commands in one 64-byte packet -> 160 bytes reply over 3 packets */
    send_cmd("GET\nGET\nGET\nGET\nGET\nGET\nGET\nGET\nGET\nGET\nGET\nGET\nGET\nGET\nGET\nGET\n");
    n = bulk_rx(rx);
    CHECK(n == 160, "multi-packet reply n=%d", n);
    /* 64-byte reply ends on packet boundary -> must be followed by a ZLP */
    {
        uint8_t tmp[64]; int d1, n1, n2, n3;
        send_cmd("GET\nGET\nON 9\nON 9\nON 9\nON 9\n");  /* 2*10 + 4*11 = 64 */
        usb_poll();
        n1 = in_token(3, tmp, &d1); ep3_toggle_host ^= 1; usb_poll();
        n2 = in_token(3, tmp, &d1); ep3_toggle_host ^= 1; usb_poll();
        n3 = in_token(3, tmp, &d1);
        CHECK(n1 == 64 && n2 == 0 && n3 == -1, "ZLP n1=%d n2=%d n3=%d", n1, n2, n3);
    }

    /* endpoint halt on EP3 + clear */
    CHECK(control_write(0x02, 3, 0, 0x83, 0, 0) == 0, "set halt");
    n = control_read(0x82, 0, 0, 0x83, 2, buf);
    CHECK(n == 2 && buf[0] == 1, "ep halted status");
    CHECK(control_write(0x02, 1, 0, 0x83, 0, 0) == 0, "clear halt");
    ep3_toggle_host = 0;
    expect_reply("GET\n", "STATE 3A\r\n");

    /* unknown class request stalls, recovers */
    CHECK(control_read(0xA1, 0x55, 0, 0, 4, buf) == -2, "unknown class req stall");
    n = control_read(0x80, 0, 0, 0, 2, buf);
    CHECK(n == 2, "get status after stall");

    /* ---- serial number (slot in the bootloader area) ---- */
    memset(host_mem + SERIAL_ADDR, 0xFF, 10);
    expect_reply("SERIAL\n", "ERR no serial\r\n");
    n = control_read(0x80, 6, 0x0303, 0x0409, 255, buf);
    CHECK(n == 2 + 2 * 8 && buf[2] == 'N', "USB serial NOSERIAL n=%d", n);
    {
        /* CRC 0x904C computed by tools/mkfw.py crc16() - cross-checks C and Python */
        static const uint8_t slot[10] = { 0x3F, 0x9A, 0x07, 0xC2, 0xD4, 0x1B, 0x88, 0xE5, 0x90, 0x4C };
        memcpy(host_mem + SERIAL_ADDR, slot, 10);
        expect_reply("SERIAL\n", "SERIAL 3F9A07C2D41B88E5\r\n");
        expect_reply("ID\n", "ID 6-Channel Relay Board FW 1.13 SN 3F9A07C2D41B88E5\r\n");
        n = control_read(0x80, 6, 0x0303, 0x0409, 255, buf);
        char sn[17] = { 0 };
        for (int k = 0; k < 16; k++) sn[k] = (char)buf[2 + 2 * k];
        CHECK(n == 34 && !strcmp(sn, "3F9A07C2D41B88E5"), "USB serial '%s'", sn);
        host_mem[SERIAL_ADDR + 9] ^= 1;            /* damaged CRC */
        expect_reply("SERIAL\n", "ERR no serial\r\n");
        memset(host_mem + SERIAL_ADDR, 0, 10);
    }

    /* ---- relay state in flash ---- */
    expect_reply("SET 25\n", "OK\r\n");
    pulse_log[0] = 0;
    CHECK(nvstate_load() == 0x25, "saved state %02x", nvstate_load());
    relay_init();                       /* "power cycle": restore 25 = R1, R3, R6 on */
    expect_pulses("PE0 PE3 PE4 PE7 PF1 PF2");
    CHECK(relay_get_mask() == 0x25, "restored mask");
    expect_reply("GET\n", "STATE 25\r\n");
    expect_reply("OFF 1\n", "OK\r\n");
    pulse_log[0] = 0;
    CHECK(nvstate_load() == 0x24, "OFF saved");
    {
        /* many changes: page switches, old page erased, last value wins */
        int i, pages_ok = 1;
        for (i = 0; i < 700; i++) {
            uint8_t v = (uint8_t)(i % 64);
            if (!nvstate_save(v) || nvstate_load() != v) pages_ok = 0;
        }
        CHECK(pages_ok, "700 saves");
        uint8_t a = header_ok_test(NV_PAGE_A), b = header_ok_test(NV_PAGE_B);
        CHECK(a + b == 1, "exactly one page active (a=%d b=%d)", a, b);
        /* interrupted programming of the next entry: previous value stays */
        uint8_t last = nvstate_load();
        uint16_t pg = a ? NV_PAGE_A : NV_PAGE_B, off = 2;
        while (host_mem[pg + off] != 0xFF || host_mem[pg + off + 1] != 0xFF) off += 2;
        host_mem[pg + off] = 0x12;          /* value written, complement not */
        CHECK(nvstate_load() == last, "damaged entry ignored");
        CHECK(nvstate_save(0x07) && nvstate_load() == 0x07, "save after damaged entry");
        /* both pages valid (power failed before the old page was erased) */
        uint16_t other = pg == NV_PAGE_A ? NV_PAGE_B : NV_PAGE_A;
        memset(host_mem + other, 0xFF, 512);
        host_mem[other] = (uint8_t)(host_mem[pg] == 0 ? 254 : host_mem[pg] - 1);  /* older */
        host_mem[other + 1] = (uint8_t)~host_mem[other];
        host_mem[other + 2] = 0x3F; host_mem[other + 3] = 0xC0;
        CHECK(nvstate_load() == 0x07, "newer page wins");
        /* nothing saved after mass erase */
        memset(host_mem + 0x10B0, 0xFF, 0x1800 - 0x10B0);
        CHECK(nvstate_load() == 0, "erased -> 0");
    }

    /* ---- current measurement ---- */
    {
        uint16_t i50, irms;
        /* constant used in current.c */
        {
            double P = 0;
            for (int k = 0; k < 20; k++)
                P += round(127 * cos(2 * M_PI * k / 20)) * cos(2 * M_PI * k / 20);
            CHECK(fabs(P * CURRENT_SAMPLES / 20 * sqrt(2) * 2032 / 512 - 35701) < 1, "RMS50_DIV constant");
        }

        current_init();
        CHECK(!current_get(0, &i50, &irms), "no data before the first window");
        expect_reply("CURRENT\n", "ERR no data yet\r\n");
        cur_a[0] = 1.0;                                 /* 1 A */
        cur_a[1] = 5.0; cur_h3[1] = 0.3;                /* 5 A + 30 % 3rd harmonic */
        cur_noise[2] = 3;                               /* no load, noise */
        cur_a[3] = 10.0; cur_ph[3] = 1.0;               /* 10 A, other phase */
        cur_a[4] = 2.0; cur_hz[4] = 49.8;               /* mains frequency off */
        cur_a[5] = 14.0;                                /* near full scale */
        run_window();
        static const double want50[6] = { 1.0, 5.0, 0.0, 10.0, 2.0, 14.0 };
        for (int c = 0; c < 6; c++) {
            CHECK(current_get(c, &i50, &irms), "data ch %d", c);
            double tol = want50[c] * 0.01 + 0.03;
            CHECK(fabs(i50 / 1000.0 - want50[c]) <= tol, "ch %d: 50 Hz %.3f A, want %.3f",
                  c, i50 / 1000.0, want50[c]);
        }
        current_get(1, &i50, &irms);
        CHECK(fabs(irms / 1000.0 - 5.0 * sqrt(1.09)) < 0.06, "true RMS with harmonic %.3f", irms / 1000.0);
        current_get(2, &i50, &irms);
        CHECK(i50 < 30 && irms < 40, "noise only: 50 Hz %u mA, rms %u mA", i50, irms);
        expect_reply("CURRENT\n", "CURRENT 1:1.00 2:5.00 3:0.00 4:10.00 5:2.00 6:14.00\r\n");
        {
            char rx[256];
            send_cmd("CURRENT RMS\n");
            bulk_rx(rx);
            CHECK(!strncmp(rx, "CURRENT 1:1.00 2:5.2", 20), "CURRENT RMS '%s'", rx);
        }
        expect_reply("CURRENT X\n", "ERR args\r\n");

        /* a flash write in the middle restarts the window */
        for (int k = 0; k < 50; k++) { current_isr(); sim_ms += 1; }
        current_pause();
        current_resume();
        current_task();                                 /* not complete: nothing */
        cur_a[0] = 3.0;
        run_window();
        current_get(0, &i50, &irms);
        CHECK(fabs(i50 / 1000.0 - 3.0) < 0.05, "after restart %.3f", i50 / 1000.0);

        /* ADC debug report */
        adc_fixed[ADC_CH_BANDGAP] = 983;                /* 1.2 V at VDD 5 V */
        {
            char rx[1024];
            capture_len = 0;
            capturing = 1;
            send_cmd("ADC\n");
            capturing = 0;
            bulk_rx(rx);
            strcat(capture, rx);
            CHECK(strstr(capture, "ADC 0 mean 20") && strstr(capture, "ADC 11 mean") &&
                  strstr(capture, "ADC VDD 5000 mV") && strstr(capture, "OK\r\n"),
                  "ADC report '%s'", capture);
        }
        pulse_log[0] = 0;
    }

    /* ---- DC part and zero point ---- */
    {
        uint16_t i50, irms;
        int16_t dc;
        char rx[256];
        for (int c = 0; c < 6; c++) { cur_a[c] = cur_h3[c] = cur_ph[c] = cur_hz[c] = cur_noise[c] = 0; }
        relay_set_mask(0);                              /* all off: zero can be learned */
        zero_adc = 2052;                                /* real zero, nominal is 2048 */
        current_init();
        run_window();
        CHECK(current_get_dc(0, &dc) == CURRENT_ZERO_NOMINAL, "zero not learned yet");
        send_cmd("CURRENT DC\n");
        bulk_rx(rx);
        CHECK(!strncmp(rx, "CURRENT 1:+0.05? 2:+0.05?", 25), "CURRENT DC nominal '%s'", rx);
        run_window();
        run_window();                                   /* learn_skip over: learned */
        CHECK(current_get_dc(0, &dc) == CURRENT_ZERO_KNOWN && abs(dc) <= 2, "learned zero, dc %d", dc);
        relay_switch(0, 1);                             /* DC load on relay 1 */
        cur_dc[0] = 1.5;
        cur_dc[1] = -0.8;                               /* relay 2 off: must not be learned as zero */
        run_window(); run_window(); run_window();
        current_get_dc(0, &dc);
        CHECK(abs(dc - 1500) <= 15, "DC 1.5 A: %d mA", dc);
        current_get(0, &i50, &irms);
        CHECK(i50 < 30 && abs((int)irms - 1500) <= 15, "DC: 50 Hz %u, RMS %u", i50, irms);
        current_get_dc(1, &dc);
        CHECK(dc == 0, "relay off: the reading becomes the zero (%d)", dc);
        cur_dc[1] = 0;
        run_window(); run_window(); run_window();
        current_get_dc(1, &dc);
        CHECK(abs(dc) <= 2, "relay 2 zero relearned (%d)", dc);
        send_cmd("CURRENT DC\n");
        bulk_rx(rx);
        CHECK(!strncmp(rx, "CURRENT 1:+1.50 2:+0.00", 23), "CURRENT DC '%s'", rx);
        /* AC + DC: true RMS = sqrt(ac^2 + dc^2) */
        cur_a[0] = 1.0;
        run_window(); run_window();
        current_get(0, &i50, &irms);
        CHECK(abs((int)i50 - 1000) <= 15 && abs((int)irms - 1803) <= 20, "AC+DC: 50 Hz %u, RMS %u", i50, irms);
        /* CURRENT ZERO stores the zero points in flash */
        cur_a[0] = 0; cur_dc[0] = 0;
        run_window(); run_window();
        expect_reply("CURRENT ZERO\n", "OK\r\n");
        cal_init();
        CHECK(cal.zero[0] >= 2051 * 16 && cal.zero[0] <= 2053 * 16, "stored zero %u", cal.zero[0]);
        current_init();                                 /* stored zero used at once */
        run_window();
        CHECK(current_get_dc(0, &dc) == CURRENT_ZERO_KNOWN && abs(dc) <= 2, "stored zero after init %d", dc);
        relay_switch(0, 0);
        expect_reply("CURRENT FOO\n", "ERR args\r\n");
    }

    /* ---- zero-cross switching OFF ---- */
    {
        char rx[1024];
        uint16_t i50, irms;
        int late = 0, worst_i = 0;
        double worst_gap = 0, best_gap = 99;
        relay_model = 1;
        isr_in_delay = 1;
        coil_offset = 25;                               /* like the real board: ~29 steps */
        for (int c = 0; c < 6; c++) { cur_a[c] = cur_dc[c] = 0; conducting[c] = 0; delay_true[c] = 5.0; }
        cur_a[0] = 0.18;                                /* 40 W lamp at 230 V */
        cur_ph[0] = 0.7;
        cur_noise[0] = 2;
        delay_true[0] = 6.3;                            /* real contact delay */
        relay_switch(0, 1);
        for (int k = 0; k < 400; k++) { delay_ms(1); current_task(); }
        current_get(0, &i50, &irms);
        CHECK(abs((int)i50 - 180) <= 10, "lamp current %u mA", i50);

        /* without calibration (default 8 ms, true 6.3 ms): opens ~2 ms early, not late */
        relay_switch(0, 0);
        CHECK(fired_zc[0], "zero-cross pulse fired");
        {
            send_cmd("ZC\n");
            bulk_rx(rx);
            CHECK(strstr(rx, "ZC ON delay ms 1:8.00?") && strstr(rx, "(zero-cross)"), "uncalibrated: '%s'", rx);
        }

        {   /* details of the last attempt, raw samples */
            char big[2048];
            capture_len = 0;
            memset(capture, 0, sizeof capture);
            capturing = 1;
            send_cmd("ZC\n");
            capturing = 0;
            bulk_rx(big);
            strcat(capture, big);
            CHECK(strstr(capture, "ZC load: sine, target = zero crossing") && strstr(capture, "lead ") &&
                  strstr(capture, "OK\r\n"), "ZC details '%s'", capture);
            relay_switch(0, 1);
            for (int k = 0; k < 300; k++) { delay_ms(1); current_task(); }
            capture_len = 0;
            memset(capture, 0, sizeof capture);
            capturing = 1;
            send_cmd("CURRENT TRACE 1\n");
            capturing = 0;
            bulk_rx(big);
            strcat(capture, big);
            CHECK(strstr(capture, "TRACE 0: ") && strstr(capture, "TRACE 90: ") &&
                  strstr(capture, "TRACE zero ") && strstr(capture, "OK\r\n"), "TRACE '%s'", capture);
            expect_reply("CURRENT TRACE 9\n", "ERR relay\r\n");
        }

        /* calibration */
        relay_switch(0, 1);
        for (int k = 0; k < 400; k++) { delay_ms(1); current_task(); }
        capture_len = 0;
        memset(capture, 0, sizeof capture);
        capturing = 1;
        send_cmd("ZC CAL 1\n");
        capturing = 0;
        bulk_rx(rx);
        strcat(capture, rx);
        CHECK(strstr(capture, "OK\r\n"), "ZC CAL reply '%s'", capture);
        CHECK(fabs(cal.delay[0] / 256.0 - 6.3) < 0.35, "calibrated delay %.2f ms (true 6.30)", cal.delay[0] / 256.0);
        CHECK(relay_get_mask() & 1, "relay back on after calibration");

        /* now many OFF switchings with different phases and mains frequency */
        for (int r = 0; r < 20; r++) {
            cur_ph[0] = r * 0.37;
            cur_hz[0] = r % 3 == 0 ? 49.9 : r % 3 == 1 ? 50.1 : 50.0;
            relay_switch(0, 1);
            for (int k = 0; k < 300; k++) { delay_ms(1); current_task(); }
            fired_zc[0] = 0;
            relay_switch(0, 0);
            CHECK(fired_zc[0], "run %d: zero-cross used", r);
            double gap = next_zero(0, open_ms[0]) - open_ms[0];   /* opened before the zero by */
            if (gap > worst_gap) worst_gap = gap;
            if (gap < best_gap) best_gap = gap;
            int amp = (int)lround(fabs(open_amp[0]) / (0.18 * sqrt(2)) * 100);
            if (amp > worst_i) worst_i = amp;
            if (gap > 9.0) late++;                      /* opened after a zero */
        }
        CHECK(late == 0 && worst_gap < 1.2 && worst_i < 35,
              "zero-cross: late %d, worst opening %.2f ms before zero, worst current %d %% of peak",
              late, worst_gap, worst_i);
        printf("zero-cross: calibrated delay %.2f ms (true 6.30), opening %.2f..%.2f ms before the zero, "
               "current at opening <= %d %% of peak\n", cal.delay[0] / 256.0, best_gap, worst_gap, worst_i);

        /* a 2 A load (e.g. a motor or a heater): larger signal, tighter timing */
        {
            double wg = 0, bg = 99;
            int wi = 0, lt = 0;
            cur_a[0] = 2.0;
            for (int r = 0; r < 20; r++) {
                cur_ph[0] = r * 0.53;
                cur_hz[0] = r % 2 ? 49.9 : 50.1;
                relay_switch(0, 1);
                for (int k = 0; k < 300; k++) { delay_ms(1); current_task(); }
                relay_switch(0, 0);
                double gap = next_zero(0, open_ms[0]) - open_ms[0];
                int amp = (int)lround(fabs(open_amp[0]) / (2.0 * sqrt(2)) * 100);
                if (gap > wg) wg = gap;
                if (gap < bg) bg = gap;
                if (amp > wi) wi = amp;
                if (gap > 9.0) lt++;
            }
            CHECK(lt == 0 && wg < 0.9 && wi < 25, "2 A: late %d, opening %.2f..%.2f ms, current %d %%", lt, bg, wg, wi);
            printf("zero-cross 2 A: opening %.2f..%.2f ms before the zero, current at opening <= %d %% of peak\n",
                   bg, wg, wi);
            cur_a[0] = 0.18;
            cur_hz[0] = 0;
        }

        /* LED lamp (pulses near the voltage peaks, zero in between): the
         * contact must open inside a current-free gap */
        {
            int in_gap = 0, runs = 20;
            char big[2048];
            cur_shape[0] = 1;
            cur_a[0] = 0.18;
            for (int r = 0; r < runs; r++) {
                cur_ph[0] = r * 0.41;
                cur_hz[0] = r % 2 ? 49.9 : 50.1;
                relay_switch(0, 1);
                for (int k = 0; k < 300; k++) { delay_ms(1); current_task(); }
                fired_zc[0] = 0;
                relay_switch(0, 0);
                CHECK(fired_zc[0], "LED run %d: zero-cross used", r);
                if (open_amp[0] == 0)
                    in_gap++;
            }
            CHECK(in_gap == runs, "LED lamp: opened in a gap %d of %d times", in_gap, runs);
            printf("zero-cross LED lamp: opened without current %d of %d times\n", in_gap, runs);
            capture_len = 0;
            memset(capture, 0, sizeof capture);
            capturing = 1;
            send_cmd("ZC\n");
            capturing = 0;
            bulk_rx(big);
            strcat(capture, big);
            CHECK(strstr(capture, "ZC load: pulses, target = middle of a ") && strstr(capture, "(zero-cross)"),
                  "ZC LED details '%s'", capture);
            /* calibration with a load with gaps (dimmer/LED): result = boundary + half gap.
             * With a too short default delay (5 ms, true 8.6 ms) the OFF is LATE first. */
            {
                uint16_t keep = cal.delay[0];
                double keep_true = delay_true[0];
                delay_true[0] = 8.6;
                cal.delay[0] = CAL_NONE;
                relay_switch(0, 1);
                for (int k = 0; k < 300; k++) { delay_ms(1); current_task(); }
                capture_len = 0;
                memset(capture, 0, sizeof capture);
                capturing = 1;
                send_cmd("ZC CAL 1\n");
                capturing = 0;
                bulk_rx(big);
                strcat(capture, big);
                CHECK(strstr(capture, "OK\r\n"), "ZC CAL with LED '%s'", capture);
                CHECK(fabs(cal.delay[0] / 256.0 - 8.6) < 0.8, "gap calibration %.2f ms (true 8.60)",
                      cal.delay[0] / 256.0);
                printf("zero-cross LED calibration: %.2f ms (true 8.60)\n", cal.delay[0] / 256.0);
                int ok_runs = 0;
                for (int r = 0; r < 10; r++) {
                    cur_ph[0] = r * 0.61;
                    relay_switch(0, 1);
                    for (int k = 0; k < 300; k++) { delay_ms(1); current_task(); }
                    relay_switch(0, 0);
                    if (open_amp[0] == 0)
                        ok_runs++;
                }
                CHECK(ok_runs == 10, "LED after calibration: %d of 10 without current", ok_runs);
                cal.delay[0] = keep;
                delay_true[0] = keep_true;
            }
            relay_switch(0, 0);
            cur_shape[0] = 0;
            cur_hz[0] = 0;
        }

        /* DC or no load: switched at once */
        relay_switch(0, 1);
        cur_a[0] = 0; cur_dc[0] = 2.0;
        for (int k = 0; k < 300; k++) { delay_ms(1); current_task(); }
        fired_zc[0] = 0;
        relay_switch(0, 0);
        CHECK(!fired_zc[0], "DC load: direct");
        /* DC with AC ripple (never crosses zero): direct as well */
        relay_switch(0, 1);
        cur_a[0] = 0.3; cur_dc[0] = 2.0;
        for (int k = 0; k < 300; k++) { delay_ms(1); current_task(); }
        fired_zc[0] = 0;
        relay_switch(0, 0);
        CHECK(!fired_zc[0], "DC + ripple: direct");
        cur_dc[0] = 0;

        /* ZC OFF: direct, setting stored */
        expect_reply("ZC OFF\n", "OK\r\n");
        cal_init();
        CHECK(!zc_enabled(), "ZC OFF stored");
        cur_a[0] = 0.18;
        relay_switch(0, 1);
        for (int k = 0; k < 300; k++) { delay_ms(1); current_task(); }
        fired_zc[0] = 0;
        relay_switch(0, 0);
        CHECK(!fired_zc[0], "ZC OFF: direct");
        expect_reply("ZC ON\n", "OK\r\n");
        expect_reply("ZC CAL 7\n", "ERR relay\r\n");
        cur_a[0] = 0;
        expect_reply("ZC CAL 2\n", "ERR no AC load\r\n");
        expect_reply("ZC FOO\n", "ERR args\r\n");

        /* event log */
        capture_len = 0;
        memset(capture, 0, sizeof capture);
        capturing = 1;
        send_cmd("DIAG\n");
        capturing = 0;
        bulk_rx(rx);
        strcat(capture, rx);
        CHECK(strstr(capture, "relay 1 off (zero-cross)") && strstr(capture, "relay 1 off (direct: zero-cross off)"),
              "DIAG relay events '%s'", capture);
        relay_model = 0;
        coil_offset = 0;
        isr_in_delay = 0;
        cur_noise[0] = 0;
        cur_ph[0] = 0; cur_hz[0] = 0;
    }

    /* ---- diagnostics: CPU reset vs. USB reset ---- */
    {
        char rx[1024];
        memset(host_mem + DIAG_ADDR, 0x5A, DIAG_SIZE);  /* garbage after a real power-off */
        diag_init(SRS_POR);
        CHECK(DIAG->resets == 0 && !DIAG->survived, "power-on: fresh block");
        for (int k = 0; k < 1234; k++) current_isr();  /* uptime 1.234 s */
        diag_init(SRS_LVD);                             /* supply dip: CPU reset */
        CHECK(DIAG->resets == 1 && DIAG->prev_uptime_ms == 1234, "LVD reset counted, uptime %u",
              (unsigned)DIAG->prev_uptime_ms);
        diag_intentional();                             /* e.g. BOOTLOADER command */
        diag_init(SRS_ILOP);
        CHECK(DIAG->resets == 1, "intended reset not counted");
        diag_init(SRS_POR | SRS_LVD);                   /* short power-on reset, RAM kept */
        CHECK(DIAG->resets == 2 && DIAG->survived, "short power dip counted");
        for (int k = 0; k < 500; k++) current_isr();
        bus_reset();                                    /* host resets the bus */
        reconnect();
        CHECK(DIAG->usb_resets >= 1, "USB reset counted");
        capture_len = 0;
        memset(capture, 0, sizeof capture);
        capturing = 1;
        send_cmd("DIAG\n");
        capturing = 0;
        bulk_rx(rx);
        strcat(capture, rx);
        CHECK(strstr(capture, "DIAG unexpected CPU resets 2") &&
              strstr(capture, "CPU start, cause low-voltage") &&
              strstr(capture, "CPU start, cause illegal-opcode (intended)") &&
              strstr(capture, "(RAM kept: no power-off)") &&
              strstr(capture, "USB bus reset by host") && strstr(capture, "OK\r\n"),
              "DIAG report '%s'", capture);
        expect_reply("DIAG CLEAR\n", "OK\r\n");
        CHECK(DIAG->resets == 0 && DIAG->ev_count == 0 && DIAG->usb_resets == 0, "DIAG CLEAR");
    }

    /* ---- firmware 1.13: ONFOR/OFFFOR, TIMER, SAFE, LIMIT, LOCK, WATCHDOG, EVENTS ---- */
    {
        guard_init();
        expect_reply("OFF ALL\n", "OK\r\n");
        pulse_log[0] = 0;
        /* defaults = behaviour of 1.12 */
        expect_reply("SAFE\n", "SAFE 1:LAST 2:LAST 3:LAST 4:LAST 5:LAST 6:LAST\r\n");
        expect_reply("LIMIT\n", "LIMIT 1:0 2:0 3:0 4:0 5:0 6:0\r\n");
        expect_reply("LOCK\n", "LOCK 1:- 2:- 3:- 4:- 5:- 6:-\r\n");
        expect_reply("WATCHDOG\n", "WATCHDOG 0\r\n");
        expect_reply("TIMER\n", "TIMER 1:0 2:0 3:0 4:0 5:0 6:0\r\n");
        expect_reply("EVENTS\n", "EVENTS -\r\n");

        /* 1.12 ignored text after the relay; 1.13 refuses it (ON 3 45 must not mean ON 3) */
        expect_reply("ON 3 45\n", "ERR args\r\n");
        expect_reply("OFF ALL X\n", "ERR args\r\n");
        expect_reply("TOGGLE 2 1\n", "ERR args\r\n");
        expect_pulses("");

        /* ONFOR: ON now, OFF after the time; flash already holds the end state */
        expect_reply("ONFOR 3 45\n", "OK\r\n");
        expect_pulses("PE4");
        expect_reply("GET\n", "STATE 04\r\n");
        CHECK(nvstate_load() == 0x00, "ONFOR stores the end state, got %02X", nvstate_load());
        run_s(20);
        expect_reply("TIMER\n", "TIMER 1:0 2:0 3:25 4:0 5:0 6:0\r\n");
        run_s(24);
        expect_pulses("");
        run_s(1);
        expect_pulses("PE5");
        expect_reply("GET\n", "STATE 00\r\n");
        expect_reply("EVENTS\n", "EVENTS 3:TIMER\r\n");
        expect_reply("EVENTS\n", "EVENTS -\r\n");          /* cleared by reading */

        /* OFFFOR: OFF now, ON again afterwards (feeding pause) */
        expect_reply("ON 2\n", "OK\r\n");
        expect_reply("OFFFOR 2 10\n", "OK\r\n");
        expect_pulses("PE2 PE3");
        CHECK(nvstate_load() == 0x02, "OFFFOR stores ON, got %02X", nvstate_load());
        run_s(10);
        expect_pulses("PE2");
        expect_reply("GET\n", "STATE 02\r\n");

        /* a plain ON/OFF ends the timer */
        expect_reply("ONFOR 1 10\n", "OK\r\n");
        expect_reply("ON 1\n", "OK\r\n");
        expect_reply("TIMER\n", "TIMER 1:0 2:0 3:0 4:0 5:0 6:0\r\n");
        run_s(15);
        expect_reply("GET\n", "STATE 03\r\n");
        expect_reply("ONFOR 1 0\n", "ERR time\r\n");
        expect_reply("ONFOR 1 65536\n", "ERR time\r\n");
        expect_reply("ONFOR 1\n", "ERR time\r\n");
        expect_reply("ONFOR 7 5\n", "ERR relay\r\n");
        expect_reply("OFF ALL\n", "OK\r\n");
        expect_reply("EVENTS\n", "EVENTS 2:TIMER\r\n");
        pulse_log[0] = 0;

        /* SAFE + LIMIT: aquarium pump (relay 2) never longer than 5 s OFF */
        expect_reply("LIMIT 2 5\n", "ERR no safe state\r\n");
        expect_reply("SAFE 2 ON\n", "OK\r\n");
        expect_reply("LIMIT 2 5\n", "OK\r\n");
        expect_reply("SAFE 2 LAST\n", "ERR limit set\r\n");
        expect_reply("SAFE 2 MAYBE\n", "ERR args\r\n");
        expect_reply("TIMER\n", "TIMER 1:0 2:5 3:0 4:0 5:0 6:0\r\n");  /* OFF = unsafe */
        run_s(5);
        expect_pulses("PE2");
        expect_reply("EVENTS\n", "EVENTS 2:LIMIT\r\n");
        expect_reply("OFF 2\n", "OK\r\n");                 /* counts again from 5 */
        run_s(3);
        expect_reply("OFF 2\n", "OK\r\n");                 /* re-sending does not extend */
        run_s(2);
        expect_reply("GET\n", "STATE 02\r\n");
        expect_reply("OFFFOR 2 60\n", "OK\r\n");           /* LIMIT wins over a longer pause */
        run_s(5);
        expect_reply("GET\n", "STATE 02\r\n");
        expect_reply("TIMER\n", "TIMER 1:0 2:0 3:0 4:0 5:0 6:0\r\n");
        expect_reply("EVENTS\n", "EVENTS 2:LIMIT\r\n");
        pulse_log[0] = 0;

        /* LOCK: gate motor up (3) / down (4) */
        expect_reply("LOCK 2 3\n", "ERR safe on\r\n");
        expect_reply("LOCK 3 3\n", "ERR relay\r\n");
        expect_reply("SAFE 3 OFF\n", "OK\r\n");
        expect_reply("SAFE 4 OFF\n", "OK\r\n");
        expect_reply("LOCK 3 4\n", "OK\r\n");
        expect_reply("LOCK\n", "LOCK 1:- 2:- 3:4 4:3 5:- 6:-\r\n");
        expect_reply("SAFE 3 ON\n", "ERR locked\r\n");
        expect_reply("ON 3\n", "OK\r\n");
        expect_pulses("PE4");
        expect_reply("ON 4\n", "ERR locked\r\n");
        expect_reply("TOGGLE 4\n", "ERR locked\r\n");
        expect_reply("SET 0E\n", "ERR locked\r\n");
        expect_reply("ON ALL\n", "ERR locked\r\n");
        expect_reply("ONFOR 4 5\n", "ERR locked\r\n");
        expect_pulses("");                                  /* nothing switched */
        expect_reply("OFF 4\n", "OK\r\n");                 /* OFF is never blocked */
        expect_reply("OFFFOR 4 2\n", "OK\r\n");            /* end would violate the lock */
        run_s(2);
        expect_reply("GET\n", "STATE 06\r\n");
        expect_reply("EVENTS\n", "EVENTS 4:LOCKED\r\n");
        expect_reply("LIMIT 3 8\n", "OK\r\n");
        run_s(8);                                           /* motor never longer than 8 s */
        expect_reply("GET\n", "STATE 02\r\n");
        expect_reply("EVENTS\n", "EVENTS 3:LIMIT\r\n");
        pulse_log[0] = 0;

        /* WATCHDOG: no command line -> safe states, once (limits off for this part) */
        expect_reply("LIMIT 2 0\n", "OK\r\n");
        expect_reply("LIMIT 3 0\n", "OK\r\n");
        expect_reply("WATCHDOG 10\n", "OK\r\n");
        expect_reply("ON 3\n", "OK\r\n");
        expect_reply("OFF 2\n", "OK\r\n");
        expect_reply("ON 5\n", "OK\r\n");                  /* SAFE LAST: untouched */
        pulse_log[0] = 0;
        run_s(9);
        expect_reply("GET\n", "STATE 14\r\n");             /* GET restarts the watchdog */
        run_s(9);
        expect_pulses("");
        run_s(1);
        expect_pulses("PE5 PE2");                           /* OFF ones first, then ON */
        run_s(30);
        expect_pulses("");                                  /* fired once */
        expect_reply("EVENTS\n", "EVENTS 2:WATCHDOG 3:WATCHDOG\r\n");
        expect_reply("FOO\n", "ERR command 'FOO'\r\n");    /* unknown: no restart */
        expect_reply("WATCHDOG\n", "WATCHDOG 10\r\n");
        expect_reply("WATCHDOG 0\n", "OK\r\n");
        expect_reply("OFF ALL\n", "OK\r\n");
        expect_reply("LIMIT 2 5\n", "OK\r\n");
        expect_reply("LIMIT 3 8\n", "OK\r\n");
        expect_reply("ON 2\n", "OK\r\n");
        pulse_log[0] = 0;

        /* settings survive a restart and a calibration save */
        expect_reply("ZC OFF\n", "OK\r\n");                /* cal_save() erases the page */
        expect_reply("ZC ON\n", "OK\r\n");
        cal_init();
        expect_reply("SAFE\n", "SAFE 1:LAST 2:ON 3:OFF 4:OFF 5:LAST 6:LAST\r\n");
        expect_reply("LIMIT\n", "LIMIT 1:0 2:5 3:8 4:0 5:0 6:0\r\n");
        expect_reply("LOCK\n", "LOCK 1:- 2:- 3:4 4:3 5:- 6:-\r\n");
        CHECK(host_mem[CAL_PAGE] == 'Z' && host_mem[CAL_PAGE + 1] == 'C' && host_mem[CAL_PAGE + 2] == 1,
              "calibration record unchanged for firmware 1.12");
        host_mem[CAL_PAGE + GUARD_OFFSET + 3] ^= 0x01;      /* damaged record -> defaults */
        cal_init();
        expect_reply("SAFE\n", "SAFE 1:LAST 2:LAST 3:LAST 4:LAST 5:LAST 6:LAST\r\n");
        host_mem[CAL_PAGE + GUARD_OFFSET + 3] ^= 0x01;
        cal_init();
        expect_reply("LIMIT\n", "LIMIT 1:0 2:5 3:8 4:0 5:0 6:0\r\n");

        /* power-up: SAFE relays start in their safe state, LAST ones as stored */
        expect_reply("SET 0D\n", "ERR locked\r\n");
        expect_reply("SET 25\n", "OK\r\n");                /* 1, 3, 6 ON; 2 OFF */
        expect_reply("ONFOR 5 100\n", "OK\r\n");
        pulse_log[0] = 0;
        relay_init();                                       /* power failure */
        guard_init();
        expect_pulses("PE0 PE2 PE5 PE7 PF1 PF2");           /* 1 ON, 2 ON, 3 OFF, 4 OFF, 5 OFF (timer), 6 ON */
        expect_reply("GET\n", "STATE 23\r\n");

        /* back to the defaults */
        expect_reply("LOCK 3 0\n", "OK\r\n");
        expect_reply("LOCK\n", "LOCK 1:- 2:- 3:- 4:- 5:- 6:-\r\n");
        expect_reply("LIMIT 2 0\n", "OK\r\n");
        expect_reply("LIMIT 3 0\n", "OK\r\n");
        expect_reply("SAFE 2 LAST\n", "OK\r\n");
        expect_reply("SAFE 3 LAST\n", "OK\r\n");
        expect_reply("SAFE 4 LAST\n", "OK\r\n");
        expect_reply("OFF ALL\n", "OK\r\n");
        expect_reply("EVENTS\n", "EVENTS -\r\n");
        pulse_log[0] = 0;
    }

    /* bus reset deconfigures */
    bus_reset();
    CHECK(!cdc_is_configured() && ADDR == 0, "reset");

    printf(failures ? "%d FAILURES\n" : "all tests passed\n", failures);
    return failures != 0;
}
