/* fm1-native, the tests/host.c family (a fake FM-1 for the computer: platform_poll once a millisecond,
 * app_audio for each block, the blocks appended to a WAV buffer with realloc): included before the
 * firmware's source. The realloc that grows the WAV buffer is where the runner takes the sound. */
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
void *hc_realloc(void *p, size_t n);
#define realloc hc_realloc
#define main fw_host_main
