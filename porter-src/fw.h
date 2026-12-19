/* fm1-native: the interface one FM-1 firmware's desktop build is wrapped in (adapters/generic.c). */
#ifndef FW_H
#define FW_H
#include <stdint.h>
/* the panel's buttons, by their printed labels */
enum { FWB_FX, FWB_SCL, FWB_ENV, FWB_LFO, FWB_EDIT, FWB_GLO, FWB_HOME, FWB_SAVE, FWB_ARP, FWB_SEQ,
       FWB_PLAY, FWB_REC, FWB_OCTDN, FWB_OCTUP, FWB_N };
/* the encoders, by role */
enum { FWE_SELECT, FWE_ALGO, FWE_PRESET, FWE_K1, FWE_K2, FWE_K3, FWE_K4, FWE_N };
extern const char *fw_name;                 /* the API family the adapter found */
uint32_t fw_rate(void);                      /* sample rate */
/* saves: one image of what the firmware keeps (its NOR flash, or its saved objects); 0 = none */
uint32_t fw_save_size(void);
void fw_save_get(uint8_t *buf);              /* fw_save_size() bytes */
void fw_save_put(const uint8_t *buf);        /* before fw_boot; NULL = blank */
uint32_t fw_save_writes(void);               /* changes when the firmware saved something */
void fw_boot(void);
void fw_render(uint32_t n, float *l, float *r);  /* n <= 1024 frames */
const uint16_t *fw_screen(void);             /* 240 x 240 RGB565, high byte first */
void fw_buttons(uint32_t labels);            /* bit FWB_x held */
void fw_keys(uint32_t mask);                 /* bit k = key k, F3 .. G5 (27 keys) */
void fw_enc(int role, int steps);
void fw_master(uint32_t v);                  /* 0..1023 */
void fw_midi(uint8_t status, uint8_t d1, uint8_t d2);
uint32_t fw_lit(void);                       /* bit FWB_x lit (bit 14: PLAY green) */
int fw_test_heavy(void);                     /* a heavy song for --bench, if the firmware has one: 1 */
#endif
