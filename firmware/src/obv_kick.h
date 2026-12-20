/* SPDX-License-Identifier: GPL-3.0-only */
/* rei01: el BOMBO. Un sintetizado mono que toca por el canal MIDI 10, aparte de las 8 voces: un seno que arranca
 * agudo y cae a su nota (BARRIDO), con su caída (CAÍDA), un golpe de ruido corto encima (CLIC), todo por una
 * saturación (SATURACIÓN). La nota da la altura (36 = Do 2, 65 Hz) y TONO la corre hasta +-6 semitonos. Va a la
 * mezcla antes de la etapa de salida y manda a la REVERB y al DELAY (arrancan en 0). El volumen: CC 7 del canal 10
 * (el VOL MIDI de la SMK) y la velocidad del golpe. Cada memoria guarda su bombo (kick_t, detrás de psnd_t).
 * El ISR lo toca (kick_render); el main loop manda golpes por kq y los parámetros por ctl_kick. */
#include "obv_kick_tables.h"

#define KICK_CH 10u                             /* el canal MIDI del bombo (1..16) */
enum { KB_TONO, KB_CAIDA, KB_BARRIDO, KB_CLIC, KB_SAT, KB_REV, KB_DLY, NKB };
#define KICK_MAGIC 0x4B4F4D42u                  /* "BMOK" */
#define NKPRE 8u
typedef struct { uint32_t magic; uint8_t v[NKB], preset; uint8_t duck, ott, pad[6]; } kick_t;   /* 20 bytes: una memoria;
                                                   (0.7) duck y ott van acá (las memorias viejas: 0 = apagados) */

static const char *const KICK_LABEL[NKB] = {"TONO", "CAIDA", "BARRIDO", "CLIC", "SATUR", "REVERB", "DELAY"};
static const char *const KICK_PRE_NAME[NKPRE] = {"TECHNO", "HARD", "909", "808 LARGO", "INDUSTRIAL", "DARK DISCO", "SUAVE", "RUMBLE"};
/*                                              TONO CAIDA BARR CLIC SAT  REV  DLY */
static const uint8_t KICK_PRE[NKPRE][NKB] = {{64,  68,   62,  48,  40,   0,   0},    /* TECHNO */
                                              {64,  60,   84,  84, 110,   0,   0},    /* HARD */
                                              {67,  56,   70,  70,  24,   0,   0},    /* 909 */
                                              {58, 104,   22,  12,  18,   0,   0},    /* 808 LARGO */
                                              {60,  74,   92, 104, 127,  18,   0},    /* INDUSTRIAL */
                                              {64,  52,   46,  34,  30,   0,   0},    /* DARK DISCO */
                                              {64,  48,   30,   8,   0,   0,   0},    /* SUAVE */
                                              {56,  96,   40,  40,  80,  56,   0}};   /* RUMBLE */

static void kick_preset(kick_t *k, uint32_t n)
{
    uint32_t i;
    n %= NKPRE;
    k->magic = KICK_MAGIC; k->preset = (uint8_t)n;
    for (i = 0; i < NKB; i++) k->v[i] = KICK_PRE[n][i];
    for (i = 0; i < sizeof k->pad; i++) k->pad[i] = 0;
}

/* main loop -> ISR */
static volatile uint8_t ctl_kick[NKB] = {64, 68, 62, 48, 40, 0, 0}, ctl_kick_vol = 100;   /* vol: CC 7 del canal 10 */
#define KQ 8u
static volatile uint32_t kq[KQ], kq_w, kq_r;   /* golpes: nota | velocidad << 8 */
static volatile uint32_t ui_kick_hit;           /* ISR -> pantalla: cuenta los golpes */

static void kick_hit(uint32_t note, uint32_t vel)   /* (main loop) */
{
    if (kq_w - kq_r >= KQ) return;
    kq[kq_w % KQ] = (note & 127u) | (vel & 127u) << 8;
    __asm__ volatile("" ::: "memory");
    kq_w++;
}

/* ---- el ISR */
static struct {
    uint32_t ph, noise, on;
    int32_t amp, cl;                            /* Q30: la caída y el clic */
    int32_t sw;                                 /* el barrido: semitonos Q8 << 8 que faltan caer */
    int32_t note8, lvl;                         /* la nota Q8 (con TONO), el nivel del golpe Q15 */
    uint32_t kd, ks;                            /* los multiplicadores por muestra (Q30) de este golpe */
    int32_t last, tail, tail_n;                 /* el golpe nuevo funde lo que quedaba del anterior en KICK_XF muestras */
} kk = {.noise = 0x2545F491u};
#define KICK_XF 64

/* seno aproximado (parábola con corrección, error < 0,1 %): fase de 32 bits -> -32767 .. 32767 */
static inline __attribute__((always_inline)) int32_t kick_sin(uint32_t ph)
{
    int32_t x = (int32_t)(ph >> 16) - 32768;      /* -pi .. pi como -32768 .. 32767 */
    int32_t ax = x < 0 ? -x : x;
    int32_t y = (int32_t)(((int64_t)x * (32768 - ax)) >> 13);   /* 4x(1-|x|): Q15 */
    int32_t ay = y < 0 ? -y : y;
    y = y + (int32_t)(((int64_t)(((int64_t)y * ay) >> 15) - y) * 7373 >> 15);   /* + 0,225 (y|y| - y) */
    return -clampi(y, -32767, 32767);           /* (la fase 0 está en -pi: el signo lo deja como sin) */
}

static void kick_trigger(uint32_t note, uint32_t vel)
{
    uint32_t b = ctl_kick[KB_BARRIDO];
    kk.tail = kk.on ? kk.last : 0; kk.tail_n = kk.on ? KICK_XF : 0;
    kk.ph = 0;
    kk.amp = 1 << 30; kk.cl = 1 << 30;
    kk.note8 = (int32_t)note * 256 + ((int32_t)ctl_kick[KB_TONO] - 64) * 24;   /* +-6 semitonos */
    kk.sw = (int32_t)(b * 48u * 256u / 127u) << 8;   /* hasta 4 octavas arriba */
    kk.kd = KICK_DEC[ctl_kick[KB_CAIDA] & 127u];
    kk.ks = KICK_SWP[b & 127u];
    kk.lvl = (int32_t)((vel ? vel : 1u) * 32767u / 127u);   /* (rei01 2.0) lineal: 90 = -3 dB */
    kk.on = 1;
    ui_kick_hit++;
}

static void kick_cut(void) { kk.on = 0; kk.amp = kk.cl = 0; kk.tail = kk.tail_n = 0; kk.last = 0; }

/* n muestras a la mezcla (out: estéreo, escala del bus) y a los envíos (escala del bus, mono) */
/* (rei01 0.7) los golpes de este bloque, y el DUCK: cada golpe baja un momento lo que ya está en la mezcla (las voces,
 * el ácido) y sus envíos, hasta -20 dB, y vuelve en ~150 ms. Antes de kick_render: el bombo no se baja a sí mismo */
static int32_t kd_env, kd_g = 32768;
static int32_t kick_g12;                        /* (rei01 2.0) EN VIVO: el nivel y el mute del bombo, deslizado */
static void kick_duck(int32_t *out, int32_t *s1, int32_t *s2, int32_t *s3, int32_t *s4, uint32_t n)
{
    uint32_t i, d = ctl_duck;
    while (kq_r != kq_w) { uint32_t e = kq[kq_r % KQ]; kq_r++; kick_trigger(e & 127u, e >> 8 & 127u); if (kick_g12) kd_env = 32767; }   /* (2.0: muteado no baja nada) */
    if (!d && kd_g == 32768) return;
    for (i = 0; i < n; i++) {
        int32_t gt = 32768 - (int32_t)((uint32_t)kd_env * d * 29u / (127u * 32u)), g;
        kd_env = (kd_env * 32763) >> 15;
        kd_g += (gt - kd_g) >> 5;               /* (~0,7 ms: sin clic al bajar) */
        if (!d && kd_g > 32760) kd_g = 32768;
        g = kd_g;
        out[2u * i] = (int32_t)(((int64_t)out[2u * i] * g) >> 15); out[2u * i + 1u] = (int32_t)(((int64_t)out[2u * i + 1u] * g) >> 15);
        s1[i] = (int32_t)(((int64_t)s1[i] * g) >> 15); s2[i] = (int32_t)(((int64_t)s2[i] * g) >> 15);
        s3[i] = (int32_t)(((int64_t)s3[i] * g) >> 15); s4[i] = (int32_t)(((int64_t)s4[i] * g) >> 15);
    }
}
static uint32_t kick_render(int32_t *out, int32_t *snd_d, int32_t *snd_r, uint32_t n, int32_t g12)   /* -> el pico */
{
    uint32_t i, pk = 0;
    int32_t g, clv, rv, dv, vol;
    if (!kk.on && !kk.tail_n) { kick_g12 = g12; return 0; }
    g = 256 + (int32_t)ctl_kick[KB_SAT] * 2816 / 127;   /* SATURACIÓN: x1 .. x12 (Q8) */
    clv = (int32_t)ctl_kick[KB_CLIC] * 150;              /* el ruido del clic, hasta ~0,6 */
    rv = ctl_kick[KB_REV]; dv = ctl_kick[KB_DLY];
    vol = (int32_t)ctl_kick_vol * ctl_kick_vol;          /* CC 7: 0 .. 16129, como el de las voces */
    for (i = 0; i < n; i++) {
        int32_t y = 0;
        if (kk.on) {
            int32_t s, c, x;
            kk.ph += pitch_inc(kk.note8 + (kk.sw >> 8));
            kk.sw = (int32_t)(((int64_t)kk.sw * kk.ks) >> 30);
            s = (int32_t)(((int64_t)kick_sin(kk.ph) * (kk.amp >> 15)) >> 15);
            c = (int32_t)(((int64_t)((int32_t)xorshift(&kk.noise) >> 17) * (kk.cl >> 15)) >> 15);
            c = (c * clv) >> 14;
            x = s + c;
            x = softclip((x * g) >> 8);
            y = (int32_t)(((int64_t)x * kk.lvl) >> 15);
            kk.amp = (int32_t)(((int64_t)kk.amp * kk.kd) >> 30);
            kk.cl = (int32_t)(((int64_t)kk.cl * KICK_CLK_K) >> 30);
            if (kk.amp < (1 << 14)) kk.on = 0;   /* -96 dB: listo */
        }
        if (kk.tail_n) { y += kk.tail * kk.tail_n / KICK_XF; kk.tail_n--; }
        kk.last = y;
        y = (int32_t)(((int64_t)y * vol * 23) >> 18);   /* x1,4 a CC 7 = 127: a la escala del bus (~-5 dBFS de pico a 100) */
        kick_g12 += (g12 - kick_g12) >> 6;
        if (kick_g12 - g12 < 64 && g12 - kick_g12 < 64) kick_g12 = g12;
        y = (int32_t)(((int64_t)y * kick_g12) >> 12);
        if ((uint32_t)(y < 0 ? -y : y) > pk) pk = (uint32_t)(y < 0 ? -y : y);
        out[2u * i] += y; out[2u * i + 1u] += y;
        snd_r[i] += (y * rv) >> 7; snd_d[i] += (y * dv) >> 7;
    }
    return pk;
}
