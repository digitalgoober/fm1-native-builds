/* fm1-native, the tests/host.c family: the firmware with its own host simulator (tests/host.c, the
 * zvenson/dinghy template: platform_poll, app_audio, fm1_in, host_enc, host_leds, fb, mq), made into
 * the web_* exports adapters/generic.c drives.
 *
 * The simulator's app_main never returns: it calls platform_poll every emulated millisecond, which
 * renders the audio blocks due and appends them to its WAV buffer (realloc first). Here app_main runs
 * on its own thread; hc_realloc (the prelude renames realloc) hands each finished block to a ring
 * that web_render drains, waits while the ring is full (that paces the firmware to the sound card),
 * and applies the runner's input. Built as one translation unit with the firmware:
 *   CC FLAGS -include hostc_prelude.h -DHC_SRC='"firmware/src/app.c"' [-DHC_NO_ENC] [-DHC_SAVES] -c hostc.c */
#ifndef HC_SRC
#error HC_SRC: the firmware's main source
#endif
#include HC_SRC
#undef realloc
#undef main
#include <pthread.h>
#ifndef HOST_NENC
#define HOST_NENC 7                              /* (older copies of the template: host_enc[7]) */
#endif
#include <string.h>

#define EXP __attribute__((used, visibility("default")))
#define HC_RING 2048u

static pthread_mutex_t hc_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hc_cv = PTHREAD_COND_INITIALIZER;
static float hc_ring[HC_RING * 2u], hc_l[1024], hc_r[1024];
static uint32_t hc_w, hc_r_;
static uint16_t hc_fb[240 * 240];
static uint32_t hc_lit;
/* input from the runner, applied on the firmware's thread */
static uint32_t hc_btn, hc_btn_applied, hc_keys;
static int32_t hc_enc[8];
static uint8_t hc_mq[64][3];
static uint32_t hc_mqn;

static void hc_apply(void)
{
    uint32_t i, down, up;
    down = hc_btn & ~hc_btn_applied;
    up = hc_btn_applied & ~hc_btn;
#ifndef HC_NO_EDGES
    host_edges |= down;
#endif
#ifndef HC_NO_REL
    host_rel |= up;
#endif
    (void)down; (void)up;
    fm1_in.buttons = hc_btn;
    hc_btn_applied = hc_btn;
    fm1_in.notes = hc_keys;
#ifndef HC_NO_ENC
    for (i = 0; i < 8u && i < (uint32_t)HOST_NENC; i++) { host_enc[i] += hc_enc[i]; hc_enc[i] = 0; }
#endif
#ifndef HC_NO_MQ
    for (i = 0; i < hc_mqn; i++) {
        mq[mq_w % 64u][0] = hc_mq[i][0]; mq[mq_w % 64u][1] = hc_mq[i][1]; mq[mq_w % 64u][2] = hc_mq[i][2];
        mq[mq_w % 64u][3] = 1;
        mq_w++;
    }
#endif
    hc_mqn = 0;
    memcpy(hc_fb, fb, sizeof hc_fb);
#ifndef HC_NO_LEDS
    hc_lit = (uint32_t)(host_leds & 0x3FFFu);
#endif
}

void *hc_realloc(void *p, size_t n)
{
    if (p && p == (void *)wav && wav_n) {        /* the blocks so far are whole: into the ring */
        uint32_t i;
        pthread_mutex_lock(&hc_mx);
        for (i = 0; i < wav_n; i++) {
            while (hc_w - hc_r_ >= HC_RING) pthread_cond_wait(&hc_cv, &hc_mx);
            hc_ring[(hc_w % HC_RING) * 2u] = wav[2u * i] / 32768.0f;
            hc_ring[(hc_w % HC_RING) * 2u + 1u] = wav[2u * i + 1u] / 32768.0f;
            hc_w++;
        }
        wav_n = 0;
        hc_apply();
        pthread_cond_broadcast(&hc_cv);
        pthread_mutex_unlock(&hc_mx);
        return p;                                /* (big enough: the buffer only grows) */
    }
    if (p == (void *)wav) {
        pthread_mutex_lock(&hc_mx);
        hc_apply();
        pthread_mutex_unlock(&hc_mx);
    }
    return realloc(p, n);
}

static void *hc_thread(void *a)
{
    static char out[] = "/tmp/fm1-native-host", *argv[] = {"fw", out, NULL};
    (void)a;
    fw_host_main(2, argv);
    return NULL;
}

EXP void web_boot(void)
{
    static int up;
    pthread_t t;
    if (up) return;
    up = 1;
#ifndef HC_NO_SCRIPT
    script_n = 0;                                /* no demo script; it runs until the runner stops */
#endif
#ifndef HC_NO_END
    end_ms = 0xFFFFFFFFu;
#endif
    pthread_create(&t, NULL, hc_thread, NULL);
}

EXP float *web_out_l(void) { return hc_l; }
EXP float *web_out_r(void) { return hc_r; }
EXP void web_render(uint32_t n)
{
    uint32_t k;
    if (n > 1024u) n = 1024u;
    pthread_mutex_lock(&hc_mx);
    while (hc_w - hc_r_ < n) pthread_cond_wait(&hc_cv, &hc_mx);
    for (k = 0; k < n; k++) {
        uint32_t i = (hc_r_++ % HC_RING) * 2u;
        hc_l[k] = hc_ring[i];
        hc_r[k] = hc_ring[i + 1u];
    }
    pthread_cond_broadcast(&hc_cv);
    pthread_mutex_unlock(&hc_mx);
}

/* the screen: fb holds RGB565 as a number (lcd_blit swapped it back); the runner wants the panel's order */
EXP uint16_t *web_fb(void)
{
    static uint16_t sw[240 * 240];
    uint32_t i;
    pthread_mutex_lock(&hc_mx);
    for (i = 0; i < 240u * 240u; i++) sw[i] = (uint16_t)(hc_fb[i] >> 8 | hc_fb[i] << 8);
    pthread_mutex_unlock(&hc_mx);
    return sw;
}

/* by matrix id, as fm1_in has them (adapters/generic.c maps the labels when web_encoder is there) */
EXP void web_buttons(uint32_t m) { pthread_mutex_lock(&hc_mx); hc_btn = m; pthread_mutex_unlock(&hc_mx); }
EXP void web_keys(uint32_t m) { pthread_mutex_lock(&hc_mx); hc_keys = m; pthread_mutex_unlock(&hc_mx); }
EXP void web_encoder(uint32_t e, int32_t n) { pthread_mutex_lock(&hc_mx); if (e < 8u) hc_enc[e] += n; pthread_mutex_unlock(&hc_mx); }
EXP void web_midi_in(uint32_t st, uint32_t d1, uint32_t d2)
{
    pthread_mutex_lock(&hc_mx);
    if (hc_mqn < 64u) { hc_mq[hc_mqn][0] = (uint8_t)st; hc_mq[hc_mqn][1] = (uint8_t)d1; hc_mq[hc_mqn][2] = (uint8_t)d2; hc_mqn++; }
    pthread_mutex_unlock(&hc_mx);
}
EXP uint32_t web_led_buttons(void) { return hc_lit; }

#ifdef HC_SAVES
/* saves: the settings, blobs and slots the simulator keeps in RAM, as one image */
EXP uint32_t web_save_size(void) { return (uint32_t)(sizeof host_set + sizeof host_blob + sizeof host_slot); }
EXP void web_save_get(uint8_t *b)
{
    pthread_mutex_lock(&hc_mx);
    memcpy(b, host_set, sizeof host_set); b += sizeof host_set;
    memcpy(b, host_blob, sizeof host_blob); b += sizeof host_blob;
    memcpy(b, host_slot, sizeof host_slot);
    pthread_mutex_unlock(&hc_mx);
}
EXP void web_save_put(const uint8_t *b)
{
    if (!b) return;
    memcpy(host_set, b, sizeof host_set); b += sizeof host_set;
    memcpy(host_blob, b, sizeof host_blob); b += sizeof host_blob;
    memcpy(host_slot, b, sizeof host_slot);
}
/* a cheap fingerprint of the saves: it changes when the firmware saved */
EXP uint32_t web_save_writes(void)
{
    uint32_t h = 2166136261u, i;
    const uint8_t *p;
    pthread_mutex_lock(&hc_mx);
    for (p = host_set, i = 0; i < sizeof host_set; i++) h = (h ^ p[i]) * 16777619u;
    for (p = (const uint8_t *)host_blob, i = 0; i < sizeof host_blob; i++) h = (h ^ p[i]) * 16777619u;
    for (p = (const uint8_t *)host_slot, i = 0; i < sizeof host_slot; i += 64u) h = (h ^ p[i]) * 16777619u;
    pthread_mutex_unlock(&hc_mx);
    return h;
}
#endif
