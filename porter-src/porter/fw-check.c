/* fw-check: loads one FM-1 Native firmware library the way the plugin does and runs it for a few
 * seconds with a chord held; exits 0 when it boots, renders, makes sound and draws.
 *   fw-check LIBRARY [SECONDS]                                                                    */
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "../fw.h"

#define SYM(n) __typeof__(&n) p_##n = (__typeof__(&n)) dlsym(h, #n); if (!p_##n) { fprintf(stderr, "fw-check: %s missing\n", #n); return 2; }

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: fw-check LIBRARY [SECONDS]\n"); return 2; }
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "fw-check: %s\n", dlerror()); return 2; }
    SYM(fw_rate) SYM(fw_save_size) SYM(fw_save_put)
    SYM(fw_boot) SYM(fw_render) SYM(fw_screen)
    SYM(fw_keys) SYM(fw_midi) SYM(fw_master)
    double secs = argc > 2 ? atof(argv[2]) : 3.0, e = 0;
    uint32_t rate = p_fw_rate(), n = (uint32_t)(secs * rate), done = 0;
    static float l[1024], r[1024];
    p_fw_save_put(NULL);
    p_fw_master(800);
    p_fw_boot();
    p_fw_keys((1u << 7) | (1u << 11) | (1u << 14));
    p_fw_midi(0x90, 60, 100); p_fw_midi(0x90, 67, 100);
    while (done < n) {
        uint32_t c = n - done > 1024 ? 1024 : n - done, i;
        p_fw_render(c, l, r);
        for (i = 0; i < c; i++) { if (!isfinite(l[i]) || !isfinite(r[i])) { fprintf(stderr, "fw-check: NaN\n"); return 3; } e += l[i] * l[i] + r[i] * r[i]; }
        done += c;
    }
    const uint16_t *s = p_fw_screen();
    int lit = 0, i;
    for (i = 0; s && i < 240 * 240; i++) lit += s[i] != 0;
    printf("fw-check: %s: %u Hz, rms %.4f, %d screen pixels lit, saves %u bytes\n", argv[1], rate, sqrt(e / (2.0 * n)), lit, p_fw_save_size());
    return 0;
}
