/* fm1-native: an FM-1 firmware compiled for the handheld itself (no emulated CPU), with the
 * handheld's screen, buttons, sound and MIDI standing in for the FM-1's panel.
 *
 *   fm1-native [--flash FILE] [--name NAME] [--bench SECONDS] [--shot FILE.ppm]
 *
 * Buttons:
 *   D-pad            SELECT knob (left/right), PRESETS knob (up/down)
 *   L1 / R1 tap      OCT- / OCT+
 *   L1 + D-pad       KNOB 1 (left/right), KNOB 2 (up/down)
 *   R1 + D-pad       KNOB 3 (left/right), KNOB 4 (up/down)
 *   A PLAY  B HOME  X SEQ  Y REC  Start EDIT
 *   R2 + Up/Right/Down/Left   FX / SCL / ENV / LFO
 *   R2 + X/A/B/Y              ARP / GLO / SAVE / EDIT
 *   R2 + L1/R1                ALGORITHM knob
 *   L2 + D-pad and face       eight notes, C to C (Left Up Right Down = C D E F, Y X A B = G A B C)
 *   Select tap       this help on / off
 *   Select + Up/Down volume
 *   Select + Start held 4 s, or Menu: quit (the flash is saved)
 * A MIDI keyboard (any ALSA sequencer port) plays it too.
 *
 * The firmware is not thread safe: it runs only on the audio thread, which applies the input the
 * main thread collected before each block and hands the screen back after it. */
#include <SDL.h>
#include <alsa/asoundlib.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "fw.h"

#define PERIOD 256u
#define BIT(b) (1u << (b))
#define SCR_W 640
#define SCR_H 480

/* ------------------------------------------------------- shared state --- */
static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint32_t buttons, keys, master;
    int enc[FWE_N];
    uint8_t midi[256][3];
    unsigned nmidi;
    int want_flash;            /* main asks for a copy of the flash */
} in;
static uint16_t scr[240 * 240];          /* the last screen, as the firmware drew it */
static uint32_t lit;
static uint8_t *flash_copy;              /* given back when want_flash was set */
static uint32_t flash_size, flash_copied_writes;
static int flash_ready;
static atomic_int running = 1, booted;
static atomic_uint audio_frames;

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

/* --------------------------------------------------------- the audio --- */
static snd_pcm_t *pcm;

static int open_pcm(unsigned rate)
{
    const char *dev = getenv("FM1_ALSA_DEVICE");
    snd_pcm_hw_params_t *hw;
    snd_pcm_uframes_t per = PERIOD, buf = PERIOD * 4;
    if (snd_pcm_open(&pcm, dev ? dev : "default", SND_PCM_STREAM_PLAYBACK, 0) < 0)
        return -1;
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(pcm, hw);
    if (snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED) < 0 ||
        snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE) < 0 ||
        snd_pcm_hw_params_set_channels(pcm, hw, 2) < 0 ||
        snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, 0) < 0 ||
        snd_pcm_hw_params_set_period_size_near(pcm, hw, &per, 0) < 0 ||
        snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buf) < 0 ||
        snd_pcm_hw_params(pcm, hw) < 0) {
        snd_pcm_close(pcm);
        pcm = NULL;
        return -1;
    }
    fprintf(stderr, "fm1-native: sound %u Hz, period %lu, buffer %lu\n", rate, (unsigned long)per, (unsigned long)buf);
    return 0;
}

static void apply_input(void)
{
    static uint32_t buttons = ~0u, keys = ~0u, master = ~0u;
    int enc[FWE_N], i;
    uint8_t midi[256][3];
    unsigned nmidi;
    uint32_t b, k, m;
    pthread_mutex_lock(&mx);
    b = in.buttons; k = in.keys; m = in.master;
    memcpy(enc, in.enc, sizeof enc);
    memset(in.enc, 0, sizeof in.enc);
    nmidi = in.nmidi;
    memcpy(midi, in.midi, nmidi * 3u);
    in.nmidi = 0;
    pthread_mutex_unlock(&mx);
    if (b != buttons) fw_buttons(buttons = b);
    if (k != keys) fw_keys(keys = k);
    if (m != master) fw_master(master = m);
    for (i = 0; i < FWE_N; i++)
        if (enc[i]) fw_enc(i, enc[i]);
    for (i = 0; i < (int)nmidi; i++)
        fw_midi(midi[i][0], midi[i][1], midi[i][2]);
}

static void after_block(void)
{
    static unsigned frames_since_screen;
    int want;
    frames_since_screen += PERIOD;
    pthread_mutex_lock(&mx);
    want = in.want_flash;
    pthread_mutex_unlock(&mx);
    if (want) {                                      /* a copy for main to write out */
        uint32_t w = fw_save_writes();
        pthread_mutex_lock(&mx);
        if (flash_copy && flash_size) {
            fw_save_get(flash_copy);
            flash_copied_writes = w;
            flash_ready = 1;
        }
        in.want_flash = 0;
        pthread_mutex_unlock(&mx);
    }
    if (frames_since_screen >= fw_rate() / 60u) {    /* the screen, about 60 times a second */
        frames_since_screen = 0;
        pthread_mutex_lock(&mx);
        memcpy(scr, fw_screen(), sizeof scr);
        lit = fw_lit();
        pthread_mutex_unlock(&mx);
    }
}

static void *audio_thread(void *arg)
{
    static float l[PERIOD], r[PERIOD];
    static int16_t s[PERIOD * 2];
    double t0 = now_s(), sent = 0;
    unsigned rate = fw_rate(), i;
    (void)arg;
    fw_boot();
    booted = 1;
    if (pcm) {                                        /* a little silence first */
        memset(s, 0, sizeof s);
        snd_pcm_writei(pcm, s, PERIOD);
        snd_pcm_writei(pcm, s, PERIOD);
    }
    while (running) {
        apply_input();
        fw_render(PERIOD, l, r);
        for (i = 0; i < PERIOD; i++) {
            float a = l[i] * 32767.0f, b = r[i] * 32767.0f;
            s[2 * i] = (int16_t)(a > 32767.0f ? 32767 : a < -32768.0f ? -32768 : a);
            s[2 * i + 1] = (int16_t)(b > 32767.0f ? 32767 : b < -32768.0f ? -32768 : b);
        }
        if (pcm) {
            snd_pcm_sframes_t w = snd_pcm_writei(pcm, s, PERIOD);
            if (w < 0 && snd_pcm_recover(pcm, (int)w, 1) < 0) {
                fprintf(stderr, "fm1-native: sound lost: %s\n", snd_strerror((int)w));
                snd_pcm_close(pcm);
                pcm = NULL;
            }
        } else {                                      /* no sound card: keep the device's time anyway */
            double ahead;
            sent += PERIOD;
            ahead = sent / rate - (now_s() - t0);
            if (ahead > 0.005)
                usleep((useconds_t)((ahead - 0.005) * 1e6));
        }
        audio_frames += PERIOD;
        after_block();
    }
    return NULL;
}

/* ---------------------------------------------------------- MIDI in --- */
static snd_seq_t *seq;
static int seq_port;

static void seq_connect_all(void)
{
    snd_seq_client_info_t *ci;
    snd_seq_port_info_t *pi;
    int me;
    if (!seq) return;
    me = snd_seq_client_id(seq);
    snd_seq_client_info_alloca(&ci);
    snd_seq_port_info_alloca(&pi);
    snd_seq_client_info_set_client(ci, -1);
    while (snd_seq_query_next_client(seq, ci) >= 0) {
        int c = snd_seq_client_info_get_client(ci);
        if (c == 0 || c == me || !strcmp(snd_seq_client_info_get_name(ci), "Midi Through"))
            continue;
        snd_seq_port_info_set_client(pi, c);
        snd_seq_port_info_set_port(pi, -1);
        while (snd_seq_query_next_port(seq, pi) >= 0) {
            unsigned caps = snd_seq_port_info_get_capability(pi);
            if ((caps & (SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ)) ==
                    (SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ) &&
                !(caps & SND_SEQ_PORT_CAP_NO_EXPORT))
                snd_seq_connect_from(seq, seq_port, c, snd_seq_port_info_get_port(pi));  /* again: refused, fine */
        }
    }
}

static void seq_open(const char *name)
{
    char cn[64];
    if (snd_seq_open(&seq, "default", SND_SEQ_OPEN_INPUT, SND_SEQ_NONBLOCK) < 0) {
        seq = NULL;
        return;
    }
    snprintf(cn, sizeof cn, "FM-1 %s", name);
    snd_seq_set_client_name(seq, cn);
    seq_port = snd_seq_create_simple_port(seq, "FM-1 in",
                                          SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE,
                                          SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION |
                                          SND_SEQ_PORT_TYPE_SYNTHESIZER);
    seq_connect_all();
}

static void midi_push(uint8_t s, uint8_t a, uint8_t b)
{
    pthread_mutex_lock(&mx);
    if (in.nmidi < 256u) {
        in.midi[in.nmidi][0] = s;
        in.midi[in.nmidi][1] = a & 127u;
        in.midi[in.nmidi][2] = b & 127u;
        in.nmidi++;
    }
    pthread_mutex_unlock(&mx);
}

static void seq_poll(void)
{
    snd_seq_event_t *ev;
    while (seq && snd_seq_event_input(seq, &ev) >= 0 && ev) {
        uint8_t ch = ev->data.note.channel & 15u;
        switch (ev->type) {
        case SND_SEQ_EVENT_NOTEON:
            midi_push(0x90 | ch, ev->data.note.note, ev->data.note.velocity); break;
        case SND_SEQ_EVENT_NOTEOFF:
            midi_push(0x80 | ch, ev->data.note.note, ev->data.note.velocity); break;
        case SND_SEQ_EVENT_KEYPRESS:
            midi_push(0xA0 | (ev->data.control.channel & 15u), ev->data.note.note, ev->data.note.velocity); break;
        case SND_SEQ_EVENT_CONTROLLER:
            midi_push(0xB0 | (ev->data.control.channel & 15u), (uint8_t)ev->data.control.param,
                      (uint8_t)ev->data.control.value); break;
        case SND_SEQ_EVENT_PGMCHANGE:
            midi_push(0xC0 | (ev->data.control.channel & 15u), (uint8_t)ev->data.control.value, 0); break;
        case SND_SEQ_EVENT_CHANPRESS:
            midi_push(0xD0 | (ev->data.control.channel & 15u), (uint8_t)ev->data.control.value, 0); break;
        case SND_SEQ_EVENT_PITCHBEND: {
            int v = ev->data.control.value + 8192;
            v = v < 0 ? 0 : v > 16383 ? 16383 : v;
            midi_push(0xE0 | (ev->data.control.channel & 15u), (uint8_t)(v & 127), (uint8_t)(v >> 7));
            break;
        }
        default: break;
        }
    }
}

/* ---------------------------------------------------------- the pad --- */
enum { P_A, P_B, P_X, P_Y, P_SEL, P_MENU, P_START, P_L1, P_R1, P_UP, P_DOWN, P_LEFT, P_RIGHT, P_L2, P_R2, P_N };
static uint32_t pad_btn[P_N], pad_key[P_N];          /* what each held pad button holds, fixed at press */
static int l1, r1, l2, r2, sel, l1_used, r1_used, sel_used, help, quit_now;
static int dpad = -1;
static double dpad_next, quit_at;
static uint32_t master = 900;

static void enc_turn(int role, int n)
{
    pthread_mutex_lock(&mx);
    in.enc[role] += n;
    pthread_mutex_unlock(&mx);
}

static void dpad_step(int p)
{
    int lr = p == P_LEFT ? -1 : p == P_RIGHT ? 1 : 0, ud = p == P_DOWN ? -1 : p == P_UP ? 1 : 0;
    if (sel) {                                         /* Select + Up/Down: volume */
        sel_used = 1;
        if (ud) {
            int m = (int)master + ud * 64;
            master = (uint32_t)(m < 0 ? 0 : m > 1023 ? 1023 : m);
        }
        return;
    }
    if (l1 || r1) {
        int base = l1 ? FWE_K1 : FWE_K3;
        if (l1) l1_used = 1; else r1_used = 1;
        if (lr) enc_turn(base, lr);
        if (ud) enc_turn(base + 1, ud);
        return;
    }
    if (lr) enc_turn(FWE_SELECT, lr);
    if (ud) enc_turn(FWE_PRESET, ud);
}

static void tap_oct(int up)                           /* a tap: held for a few blocks, then let go */
{
    pad_btn[up ? P_R1 : P_L1] = 0;
    pthread_mutex_lock(&mx);
    in.buttons |= BIT(up ? FWB_OCTUP : FWB_OCTDN);
    pthread_mutex_unlock(&mx);
    SDL_Delay(30);
    pthread_mutex_lock(&mx);
    in.buttons &= ~BIT(up ? FWB_OCTUP : FWB_OCTDN);
    pthread_mutex_unlock(&mx);
}

static void pad(int p, int down)
{
    static const uint32_t L2_KEY[P_N] = {
        [P_LEFT] = 7, [P_UP] = 9, [P_RIGHT] = 11, [P_DOWN] = 12, [P_Y] = 14, [P_X] = 16, [P_A] = 18, [P_B] = 19 };
    static const int R2_BTN[P_N] = {
        [P_UP] = FWB_FX + 1, [P_RIGHT] = FWB_SCL + 1, [P_DOWN] = FWB_ENV + 1, [P_LEFT] = FWB_LFO + 1,
        [P_X] = FWB_ARP + 1, [P_A] = FWB_GLO + 1, [P_B] = FWB_SAVE + 1, [P_Y] = FWB_EDIT + 1 };
    static const int PLAIN_BTN[P_N] = {
        [P_A] = FWB_PLAY + 1, [P_B] = FWB_HOME + 1, [P_X] = FWB_SEQ + 1, [P_Y] = FWB_REC + 1, [P_START] = FWB_EDIT + 1 };
    if (!down) {
        pad_btn[p] = pad_key[p] = 0;
        switch (p) {
        case P_L1: l1 = 0; if (!l1_used && !r2 && !l2) tap_oct(0); break;
        case P_R1: r1 = 0; if (!r1_used && !r2 && !l2) tap_oct(1); break;
        case P_L2: l2 = 0; break;
        case P_R2: r2 = 0; break;
        case P_SEL: sel = 0; quit_at = 0; if (!sel_used) help = !help; break;
        case P_START: quit_at = 0; break;
        default: if (p == dpad) dpad = -1; break;
        }
        return;
    }
    if (sel && p != P_SEL) sel_used = 1;
    switch (p) {
    case P_SEL: sel = 1; sel_used = 0; return;
    case P_MENU: quit_now = 1; return;
    case P_L2: l2 = 1; return;
    case P_R2: r2 = 1; return;
    case P_START: if (sel) { quit_at = now_s() + 4.0; return; } break;
    default: break;
    }
    if (l2 && L2_KEY[p]) { pad_key[p] = BIT(L2_KEY[p]); return; }
    if ((l2 || r2) && (p == P_L1 || p == P_R1)) {
        if (r2) enc_turn(FWE_ALGO, p == P_L1 ? -1 : 1);
        else tap_oct(p == P_R1);
        if (p == P_L1) l1_used = 1; else r1_used = 1;
        return;
    }
    if (r2 && R2_BTN[p]) { pad_btn[p] = BIT(R2_BTN[p] - 1); return; }
    switch (p) {
    case P_L1: l1 = 1; l1_used = 0; return;
    case P_R1: r1 = 1; r1_used = 0; return;
    case P_UP: case P_DOWN: case P_LEFT: case P_RIGHT:
        dpad = p;
        dpad_next = now_s() + 0.30;
        dpad_step(p);
        return;
    default: break;
    }
    if (PLAIN_BTN[p]) pad_btn[p] = BIT(PLAIN_BTN[p] - 1);
}

static int pad_of(int b)
{
    switch (b) {
    case SDL_CONTROLLER_BUTTON_A: return P_A;
    case SDL_CONTROLLER_BUTTON_B: return P_B;
    case SDL_CONTROLLER_BUTTON_X: return P_X;
    case SDL_CONTROLLER_BUTTON_Y: return P_Y;
    case SDL_CONTROLLER_BUTTON_BACK: return P_SEL;
    case SDL_CONTROLLER_BUTTON_GUIDE: return P_MENU;
    case SDL_CONTROLLER_BUTTON_START: return P_START;
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return P_L1;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return P_R1;
    case SDL_CONTROLLER_BUTTON_DPAD_UP: return P_UP;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return P_DOWN;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return P_LEFT;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return P_RIGHT;
    default: return -1;
    }
}

static int key_pad(SDL_Keycode k)                     /* a computer keyboard, for trying it on a desktop */
{
    switch (k) {
    case SDLK_x: return P_A; case SDLK_z: return P_B; case SDLK_s: return P_X; case SDLK_a: return P_Y;
    case SDLK_RSHIFT: return P_SEL; case SDLK_RETURN: return P_START; case SDLK_ESCAPE: return P_MENU;
    case SDLK_q: return P_L1; case SDLK_w: return P_R1; case SDLK_1: return P_L2; case SDLK_2: return P_R2;
    case SDLK_UP: return P_UP; case SDLK_DOWN: return P_DOWN; case SDLK_LEFT: return P_LEFT; case SDLK_RIGHT: return P_RIGHT;
    default: return -1;
    }
}

/* ---------------------------------------------------------- drawing --- */
static const char *GLYPH = "A25755B65656C34443D65556E74647F74644G34553H55755I72227J11152K55655L44447M57755N65555O25552P65644Q25563R65655S34216T72222U55557V55552W55775X55255Y55222Z71247075557126227261247361216455711574616634757771222875757975716-00700+02720.00002:02020/11244";

static void text(SDL_Renderer *rd, int x, int y, int sc, const char *s)
{
    for (; *s; s++, x += 4 * sc) {
        char c = *s >= 'a' && *s <= 'z' ? (char)(*s - 32) : *s;
        const char *g;
        int row, col;
        for (g = GLYPH; *g && *g != c; g += 6) {}
        if (!*g) continue;
        for (row = 0; row < 5; row++)
            for (col = 0; col < 3; col++)
                if (((g[1 + row] - '0') >> (2 - col)) & 1) {
                    SDL_Rect q = {x + col * sc, y + row * sc, sc, sc};
                    SDL_RenderFillRect(rd, &q);
                }
    }
}

static void draw_panel(SDL_Renderer *rd, uint32_t lt)
{
    static const char *NAME[FWB_N] = {"FX", "SCL", "ENV", "LFO", "EDIT", "GLO", "HOME",
                                      "SAVE", "ARP", "SEQ", "PLAY", "REC", "OCT-", "OCT+"};
    char vol[16];
    int i;
    for (i = 0; i < FWB_N; i++) {
        int col = i / 7, row = i % 7, on = (lt >> i) & 1u, len = (int)strlen(NAME[i]);
        SDL_Rect q = {col ? 566 : 6, 8 + row * 60, 68, 50};
        if (i == FWB_PLAY && ((lt >> 14) & 1u)) SDL_SetRenderDrawColor(rd, 40, 200, 90, 255);
        else if (on) SDL_SetRenderDrawColor(rd, 240, 150, 30, 255);
        else SDL_SetRenderDrawColor(rd, 34, 34, 40, 255);
        SDL_RenderFillRect(rd, &q);
        if (i == FWB_PLAY && ((lt >> 14) & 1u)) on = 1;
        SDL_SetRenderDrawColor(rd, on ? 10 : 170, on ? 10 : 170, on ? 10 : 180, 255);
        text(rd, q.x + (68 - (len * 12 - 3)) / 2, q.y + 18, 3, NAME[i]);
    }
    SDL_SetRenderDrawColor(rd, 120, 120, 130, 255);
    text(rd, 10, 440, 2, r2 ? "R2" : l2 ? "L2 KEYS" : l1 ? "L1 K1 2" : r1 ? "R1 K3 4" : "");
    snprintf(vol, sizeof vol, "VOL %u", master * 100u / 1023u);
    text(rd, 566, 440, 2, vol);
}

static void draw_help(SDL_Renderer *rd)
{
    static const char *L[] = {
        "DPAD: SELECT AND PRESETS",
        "L1/R1: OCT- OCT+",
        "L1+DPAD: KNOBS 1 2",
        "R1+DPAD: KNOBS 3 4",
        "A PLAY  B HOME  X SEQ  Y REC",
        "START: EDIT",
        "R2+DPAD: FX SCL ENV LFO",
        "R2+X A B Y: ARP GLO SAVE EDIT",
        "R2+L1/R1: ALGORITHM",
        "L2+DPAD/FACE: NOTES C TO C",
        "SELECT+UP/DOWN: VOLUME",
        "SELECT+START 4S: QUIT",
        "SELECT: CLOSE THIS"};
    SDL_Rect q = {80, 0, 480, 480};
    unsigned i;
    SDL_SetRenderDrawBlendMode(rd, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(rd, 0, 0, 0, 215);
    SDL_RenderFillRect(rd, &q);
    SDL_SetRenderDrawColor(rd, 235, 235, 235, 255);
    for (i = 0; i < sizeof L / sizeof *L; i++)
        text(rd, 96, 26 + (int)i * 34, 3, L[i]);
}

/* ------------------------------------------------------------ saves --- */
static const char *flash_path;

static void flash_load(void)
{
    FILE *fp;
    flash_size = fw_save_size();
    fw_save_put(NULL);
    if (!flash_size) return;
    flash_copy = malloc(flash_size);
    if (!flash_copy || !flash_path || !(fp = fopen(flash_path, "rb")))
        return;
    if (fread(flash_copy, 1, flash_size, fp) == flash_size)
        fw_save_put(flash_copy);
    else
        fprintf(stderr, "fm1-native: %s is not a whole save image; starting fresh\n", flash_path);
    fclose(fp);
}

static void flash_save(void)
{
    char tmp[1024];
    FILE *fp;
    if (!flash_path || !flash_ready || !flash_size) return;
    snprintf(tmp, sizeof tmp, "%s.part", flash_path);
    if (!(fp = fopen(tmp, "wb"))) return;
    pthread_mutex_lock(&mx);
    if (fwrite(flash_copy, 1, flash_size, fp) != flash_size) {
        pthread_mutex_unlock(&mx);
        fclose(fp);
        unlink(tmp);
        fprintf(stderr, "fm1-native: card full? saves not written\n");
        return;
    }
    flash_ready = 0;
    pthread_mutex_unlock(&mx);
    if (fflush(fp) == 0 && fsync(fileno(fp)) == 0 && fclose(fp) == 0)
        rename(tmp, flash_path);
    else
        unlink(tmp);
}

/* ask the audio thread for a copy and wait for it (up to half a second) */
static int flash_fetch(void)
{
    int i, ok = 0;
    pthread_mutex_lock(&mx);
    in.want_flash = 1;
    pthread_mutex_unlock(&mx);
    for (i = 0; i < 50 && !ok; i++) {
        SDL_Delay(10);
        pthread_mutex_lock(&mx);
        ok = flash_ready;
        pthread_mutex_unlock(&mx);
    }
    return ok;
}

/* ------------------------------------------------------------- main --- */
/* a test hook: FM1_TEST="A R2+UP ..." presses each token (pad names, + for chords) every 0.6 s,
 * after a 2 s boot; FM1_TEST_SHOT=FILE.bmp saves the whole screen at the end and quits */
static int pad_named(const char *n)
{
    static const char *N[P_N] = {"A", "B", "X", "Y", "SEL", "MENU", "START", "L1", "R1",
                                 "UP", "DOWN", "LEFT", "RIGHT", "L2", "R2"};
    int i;
    for (i = 0; i < P_N; i++)
        if (!strcmp(n, N[i])) return i;
    return -1;
}

static int test_step(SDL_Renderer *rd, double t)
{
    static double t0, next;
    static char *tok, *save, buf[512];
    static int held[8], nheld, started;
    const char *script = getenv("FM1_TEST");
    if (!script) return 0;
    if (!started) { started = 1; t0 = t; next = t + 2.0; snprintf(buf, sizeof buf, "%s", script); tok = strtok_r(buf, " ", &save); }
    if (t < next) return 0;
    while (nheld) pad(held[--nheld], 0);             /* let go of the last chord */
    if (!tok) {
        const char *path = getenv("FM1_TEST_SHOT");
        if (path) {
            SDL_Surface *sf = SDL_CreateRGBSurfaceWithFormat(0, SCR_W, SCR_H, 32, SDL_PIXELFORMAT_ARGB8888);
            SDL_RenderReadPixels(rd, NULL, SDL_PIXELFORMAT_ARGB8888, sf->pixels, sf->pitch);
            SDL_SaveBMP(sf, path);
        }
        fprintf(stderr, "fm1-native: test done after %.1f s\n", t - t0);
        return 1;
    }
    {
        char part[64], *q, *sv2;
        snprintf(part, sizeof part, "%s", tok);
        for (q = strtok_r(part, "+", &sv2); q && nheld < 8; q = strtok_r(NULL, "+", &sv2)) {
            int p = pad_named(q);
            if (p >= 0) { pad(p, 1); held[nheld++] = p; }
        }
    }
    tok = strtok_r(NULL, " ", &save);
    next = t + 0.6;
    return 0;
}

static void on_signal(int s) { (void)s; running = 0; }

static int bench(double secs)
{
    static float l[1024], r[1024];
    unsigned n = (unsigned)(secs * fw_rate()), k;
    double t0;
    int heavy;
    fw_boot();
    for (k = 0; k < fw_rate(); k += PERIOD)          /* boot */
        fw_render(PERIOD, l, r);
    if ((heavy = fw_test_heavy())) {                  /* the firmware's own heaviest song, playing */
        fw_buttons(BIT(FWB_PLAY));
        fw_render(PERIOD, l, r);
        fw_render(PERIOD, l, r);
        fw_buttons(0);
    }
    t0 = now_s();
    for (k = 0; k < n; k += PERIOD)
        fw_render(PERIOD, l, r);
    t0 = now_s() - t0;
    printf("%s%s: %.1f s of sound in %.3f s: %.1fx real time\n", fw_name, heavy ? " (heavy song)" : "", secs, t0, secs / t0);
    return 0;
}

static int shot(const char *path)
{
    static float l[1024], r[1024];
    const uint16_t *s;
    FILE *fp = fopen(path, "wb");
    unsigned k, i;
    if (!fp) return 1;
    fw_boot();
    for (k = 0; k < fw_rate() * 2u; k += PERIOD)
        fw_render(PERIOD, l, r);
    s = fw_screen();
    fprintf(fp, "P6 240 240 255\n");
    for (i = 0; i < 240u * 240u; i++) {
        uint16_t v = (uint16_t)((s[i] >> 8) | (s[i] << 8));
        uint8_t c[3] = {(uint8_t)((v >> 11) << 3), (uint8_t)(((v >> 5) & 63u) << 2), (uint8_t)((v & 31u) << 3)};
        fwrite(c, 3, 1, fp);
    }
    fclose(fp);
    return 0;
}

int main(int argc, char **argv)
{
    const char *name = fw_name;
    SDL_Window *win;
    SDL_Renderer *rd;
    SDL_Texture *tex;
    pthread_t at;
    double last_save_check = 0, last_seq_scan = 0;
    uint32_t saved_writes = 0;
    static uint16_t px[240 * 240];
    int i;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--flash") && i + 1 < argc) flash_path = argv[++i];
        else if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else if (!strcmp(argv[i], "--bench") && i + 1 < argc) { flash_load(); return bench(atof(argv[++i])); }
        else if (!strcmp(argv[i], "--shot") && i + 1 < argc) { flash_load(); return shot(argv[++i]); }
        else { fprintf(stderr, "usage: %s [--flash FILE] [--name NAME] [--bench SECONDS] [--shot FILE.ppm]\n", argv[0]); return 2; }
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    flash_load();
    saved_writes = fw_save_writes();
    in.master = master;

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) < 0) {
        fprintf(stderr, "fm1-native: SDL: %s\n", SDL_GetError());
        return 1;
    }
    win = SDL_CreateWindow("FM-1", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, SCR_W, SCR_H,
                           getenv("FM1_WINDOWED") ? 0 : SDL_WINDOW_FULLSCREEN);
    rd = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_PRESENTVSYNC) : NULL;
    if (!rd && win) rd = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!rd) {
        fprintf(stderr, "fm1-native: no screen: %s\n", SDL_GetError());
        return 1;
    }
    SDL_RenderSetLogicalSize(rd, SCR_W, SCR_H);
    tex = SDL_CreateTexture(rd, SDL_PIXELFORMAT_RGB565, SDL_TEXTUREACCESS_STREAMING, 240, 240);
    SDL_ShowCursor(SDL_DISABLE);
    for (i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_IsGameController(i)) SDL_GameControllerOpen(i);

    if (open_pcm(fw_rate()) < 0)
        fprintf(stderr, "fm1-native: no sound card; running silent\n");
    seq_open(name);
    pthread_create(&at, NULL, audio_thread, NULL);

    while (running && !quit_now) {
        SDL_Event e;
        uint32_t b = 0, k = 0, lt;
        double t = now_s();
        while (SDL_PollEvent(&e)) {
            int p;
            switch (e.type) {
            case SDL_QUIT: running = 0; break;
            case SDL_CONTROLLERDEVICEADDED: SDL_GameControllerOpen(e.cdevice.which); break;
            case SDL_CONTROLLERBUTTONDOWN:
            case SDL_CONTROLLERBUTTONUP:
                if ((p = pad_of(e.cbutton.button)) >= 0) pad(p, e.type == SDL_CONTROLLERBUTTONDOWN);
                break;
            case SDL_CONTROLLERAXISMOTION:
                if (e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT && (e.caxis.value > 16000) != l2)
                    pad(P_L2, e.caxis.value > 16000);
                else if (e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT && (e.caxis.value > 16000) != r2)
                    pad(P_R2, e.caxis.value > 16000);
                break;
            case SDL_KEYDOWN:
            case SDL_KEYUP:
                if (!e.key.repeat && (p = key_pad(e.key.keysym.sym)) >= 0) pad(p, e.type == SDL_KEYDOWN);
                break;
            default: break;
            }
        }
        if (dpad >= 0 && t >= dpad_next) {           /* a held direction keeps turning */
            dpad_next = t + 0.08;
            dpad_step(dpad);
        }
        if (quit_at > 0 && t >= quit_at) break;
        for (i = 0; i < P_N; i++) { b |= pad_btn[i]; k |= pad_key[i]; }
        pthread_mutex_lock(&mx);
        in.buttons = (in.buttons & (BIT(FWB_OCTDN) | BIT(FWB_OCTUP))) | b;
        in.keys = k;
        in.master = master;
        memcpy(px, scr, sizeof px);
        lt = lit;
        pthread_mutex_unlock(&mx);

        seq_poll();
        if (t - last_seq_scan > 2.0) { last_seq_scan = t; seq_connect_all(); }
        if (booted && t - last_save_check > 5.0) {   /* the firmware saved something: write it to the card */
            last_save_check = t;
            if (flash_size && fw_save_writes() != saved_writes && flash_fetch()) {
                saved_writes = flash_copied_writes;
                flash_save();
            }
        }

        for (i = 0; i < 240 * 240; i++) px[i] = (uint16_t)((px[i] >> 8) | (px[i] << 8));
        SDL_UpdateTexture(tex, NULL, px, 240 * 2);
        SDL_SetRenderDrawColor(rd, 12, 12, 16, 255);
        SDL_RenderClear(rd);
        {
            SDL_Rect d = {80, 0, 480, 480};
            SDL_RenderCopy(rd, tex, NULL, &d);
        }
        draw_panel(rd, lt);
        if (help) draw_help(rd);
        if (test_step(rd, t)) break;
        SDL_RenderPresent(rd);
        if (!pcm) SDL_Delay(16);
    }
    running = 0;
    pthread_join(at, NULL);
    if (flash_size && fw_save_writes() != saved_writes) {   /* audio thread stopped: read it directly */
        fw_save_get(flash_copy);
        flash_ready = 1;
        flash_save();
    }
    if (pcm) { snd_pcm_drop(pcm); snd_pcm_close(pcm); }
    SDL_Quit();
    return 0;
}
