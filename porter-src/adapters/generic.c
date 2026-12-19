/* fm1-native's adapter: links against the object fm1-port makes from a firmware's web/emu build (the
 * browser emulator's exports, compiled for the handheld instead of WebAssembly) and finds, at start,
 * which of the families' export names it has:
 *   Felucca and forks   web_screen, web_enc(role), web_midi, web_nor (a 1 MiB flash image)
 *   X0X and forks       web_fb, web_enc(role), web_store (saved objects), MASTER 0..4096
 *   melodee and forks   web_fb, web_encoder(matrix id), web_midi_in, matrix-id buttons, web_boot(master)
 * Profile defines from fm1-port: PORT_MATRIX (buttons, encoders and lights by matrix id),
 * PORT_MASTER_MAX (the MASTER pot's top), PORT_RATE (when the firmware does not say). */
#include <stddef.h>
#include <string.h>
#include "fw.h"

/* the MASTER pot's top: 0..4096 where saves are objects (X0X, fm1-base), else 0..1023 */
#ifndef PORT_MASTER_MAX
#define PORT_MASTER_MAX (web_store ? 4096u : 1023u)
#endif
#ifndef PORT_RATE
#define PORT_RATE 44100u
#endif
#define W __attribute__((weak))

extern void web_boot(uint32_t master) W;       /* (void) in most: the extra argument is ignored */
extern void web_render(uint32_t n) W;
extern float *web_out_l(void) W;
extern float *web_out_r(void) W;
extern uint32_t web_sample_rate(void) W;
extern uint16_t *web_screen(void) W;
extern uint16_t *web_fb(void) W;
extern void web_buttons(uint32_t m) W;
extern void web_keys(uint32_t m) W;
extern void web_enc(int role, int32_t n) W;
extern void web_encoder(uint32_t e, int32_t n) W;
extern void web_master(uint32_t v) W;
extern uint32_t web_midi(uint32_t st, uint32_t d1, uint32_t d2) W;
extern void web_midi_in(uint32_t st, uint32_t d1, uint32_t d2) W;
extern uint32_t web_lit_buttons(void) W;
extern uint32_t web_led_buttons(void) W;
extern uint8_t *web_nor(void) W;
extern uint32_t web_nor_size(void) W;
extern void web_nor_erase(void) W;
extern uint32_t web_flash_writes_count(void) W;
extern uint8_t *web_store(uint32_t obj) W;
extern int web_store_len(uint32_t obj) W;
extern void web_store_set_len(uint32_t obj, int n) W;
extern uint32_t web_store_writes(void) W;
extern uint32_t web_nobj(void) W;
extern uint32_t web_store_max(void) W;
extern void web_test_heavy(void) W;
extern uint32_t web_save_size(void) W;
extern void web_save_get(uint8_t *b) W;
extern void web_save_put(const uint8_t *b) W;
extern uint32_t web_save_writes(void) W;

const char *fw_name = "?";
/* buttons, encoders and lights by matrix id: the melodee family (web_encoder) */
#ifdef PORT_MATRIX
#define MATRIX 1
#else
#define MATRIX (web_encoder != 0)
#endif
static uint32_t master_now = 700;

/* PANEL_DEFAULT (panel.c, the same in every family): matrix id per label, matrix encoder per role */
static const uint8_t BTN_ID[FWB_N] = {2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 0, 1};
static const uint8_t ENC_ID[FWE_N] = {0, 1, 6, 2, 3, 4, 5};

static uint16_t blank[240 * 240];

uint32_t fw_rate(void) { return web_sample_rate ? web_sample_rate() : PORT_RATE; }

/* saves ------------------------------------------------------------------------------------------- */
/* the object store as one image: per object a 4-byte length (-1 = none) then web_store_max bytes */
static uint32_t store_slot(void) { return 4u + web_store_max(); }

uint32_t fw_save_size(void)
{
    if (web_save_size) return web_save_size();
    if (web_nor && web_nor_size) return web_nor_size();
    if (web_store && web_nobj && web_store_max && web_store_len && web_store_set_len) return web_nobj() * store_slot();
    return 0;
}

void fw_save_get(uint8_t *buf)
{
    uint32_t o;
    if (web_save_size) { web_save_get(buf); return; }
    if (web_nor && web_nor_size) { memcpy(buf, web_nor(), web_nor_size()); return; }
    if (!fw_save_size()) return;
    for (o = 0; o < web_nobj(); o++) {
        uint8_t *p = buf + o * store_slot();
        int32_t n = web_store_len(o);
        memcpy(p, &n, 4);
        memset(p + 4, 0xFF, web_store_max());
        if (n > 0 && web_store(o)) memcpy(p + 4, web_store(o), (uint32_t)n);
    }
}

void fw_save_put(const uint8_t *buf)
{
    uint32_t o;
    if (web_save_size) { web_save_put(buf); return; }
    if (web_nor && web_nor_size) {
        if (web_nor_erase) web_nor_erase(); else memset(web_nor(), 0xFF, web_nor_size());
        if (buf) memcpy(web_nor(), buf, web_nor_size());
        return;
    }
    if (!fw_save_size()) return;
    for (o = 0; o < web_nobj(); o++) {
        int32_t n = -1;
        if (buf) memcpy(&n, buf + o * store_slot(), 4);
        if (n > (int32_t)web_store_max()) n = -1;
        if (n > 0 && web_store(o)) memcpy(web_store(o), buf + o * store_slot() + 4, (uint32_t)n);
        web_store_set_len(o, n);
    }
}

uint32_t fw_save_writes(void)
{
    if (web_save_writes) return web_save_writes();
    if (web_flash_writes_count) return web_flash_writes_count();
    if (web_store_writes) return web_store_writes();
    return 0;
}

/* the device ------------------------------------------------------------------------------------- */
void fw_boot(void)
{
    fw_name = web_nor ? "felucca" : web_store ? "x0x" : web_save_size ? "host-sim" : web_encoder ? "melodee" : "generic";
    if (web_boot) web_boot(master_now);
}

void fw_render(uint32_t n, float *l, float *r)
{
    if (!web_render) { memset(l, 0, n * sizeof *l); memset(r, 0, n * sizeof *r); return; }
    web_render(n);
    memcpy(l, web_out_l(), n * sizeof *l);
    memcpy(r, web_out_r(), n * sizeof *r);
    if (!web_master) {                             /* no MASTER pot in this build: the volume in software */
        float g = (float)master_now / 1023.0f;
        uint32_t i;
        for (i = 0; i < n; i++) { l[i] *= g; r[i] *= g; }
    }
}

/* PORT_FB_NATIVE: the build's screen is RGB565 as a number (its page reads it so), not the panel's byte order */
const uint16_t *fw_screen(void)
{
    const uint16_t *s = web_screen ? web_screen() : web_fb ? web_fb() : blank;
#ifdef PORT_FB_NATIVE
    static uint16_t sw[240 * 240];
    uint32_t i;
    for (i = 0; i < 240u * 240u; i++) sw[i] = (uint16_t)(s[i] >> 8 | s[i] << 8);
    s = sw;
#endif
    return s;
}

void fw_buttons(uint32_t labels)
{
    if (MATRIX) {
        uint32_t m = 0, b;
        for (b = 0; b < FWB_N; b++)
            if ((labels >> b) & 1u) m |= 1u << BTN_ID[b];
        labels = m;
    }
    if (web_buttons) web_buttons(labels);
}

void fw_keys(uint32_t mask) { if (web_keys) web_keys(mask & ((1u << 27) - 1u)); }

void fw_enc(int role, int steps)
{
    if (role < 0 || role >= FWE_N) return;
    if (web_enc) web_enc(role, steps);
    else if (web_encoder) {
        web_encoder(MATRIX ? ENC_ID[role] : (uint32_t)role, steps);
    }
}

void fw_master(uint32_t v)
{
    master_now = v;
    if (web_master) web_master(v * PORT_MASTER_MAX / 1023u);
}

void fw_midi(uint8_t s, uint8_t a, uint8_t b)
{
    if (web_midi) web_midi(s, a, b);
    else if (web_midi_in) web_midi_in(s, a, b);
}

uint32_t fw_lit(void)
{
    uint32_t m = web_lit_buttons ? web_lit_buttons() : web_led_buttons ? web_led_buttons() : 0;
    if (MATRIX) {
        uint32_t out = m & (1u << 14), b;
        for (b = 0; b < FWB_N; b++)
            if ((m >> BTN_ID[b]) & 1u) out |= 1u << b;
        m = out;
    }
    return m;
}

int fw_test_heavy(void)
{
    if (!web_test_heavy) return 0;
    web_test_heavy();
    return 1;
}
