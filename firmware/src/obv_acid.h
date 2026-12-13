/* SPDX-License-Identifier: GPL-3.0-only */
/* (rei01 0.4) la voz ÁCIDA: mono, en la pista A cuando está prendida (acid_live.on). Sierra o cuadrada, filtro de
 * escalera con saturación en cada etapa y un pasa-altos en la realimentación (el carácter "de diodo"), envolvente de
 * filtro que cae (DECAY), ACENTO = una nota fuerte (vel >= ACID_ACC_VEL): más volumen y un golpe de filtro que se
 * acumula con acentos seguidos; SLIDE = una nota que llega antes de ACID_SLIDE_WIN después de soltar la anterior (un
 * paso largo de la SMK) o con otra tecla apretada: la altura se desliza y la envolvente no vuelve a empezar.
 * El main loop manda los parámetros (ctl_acid); las notas vienen del motor (voice_trigger / voice_release de la pista A). */
enum { AB_CUT, AB_RESO, AB_ENV, AB_DEC, AB_ACC, AB_SLIDE, AB_DRIVE, AB_WAVE, NAB };
#define ACID_MAGIC 0x44494341u                  /* "ACID" */
typedef struct { uint32_t magic; uint8_t v[NAB], preset, on, pad[6]; } acid_t;   /* 20 bytes: una memoria */
#define NAPRE 8u
static const char *const ACID_LABEL[NAB] = {"CUTOFF", "RESO", "ENV MOD", "DECAY", "ACENTO", "SLIDE", "DRIVE", "ONDA"};
static const char *const ACID_PRE_NAME[NAPRE] = {"CLASICO", "SQUELCH", "SUCIO", "OSCURO", "GOMA", "CHILLON", "SUAVE", "HARD"};
static const uint8_t ACID_PRE[NAPRE][NAB] = {   /* CUTOFF RESO ENV DECAY ACENTO SLIDE DRIVE ONDA */
    {40,  90,  70,  50,  70,  40,  10,   0},   /* CLASICO */
    {30, 118, 100,  40, 100,  45,  20,   0},   /* SQUELCH */
    {45,  95,  75,  55,  80,  40,  90,   0},   /* SUCIO */
    {22,  80,  50,  70,  50,  50,  30, 127},   /* OSCURO */
    {35, 105,  60,  30,  60,  70,  15, 127},   /* GOMA */
    {55, 122,  90,  35, 110,  35,  40,   0},   /* CHILLON */
    {50,  60,  40,  80,  30,  50,   0, 127},   /* SUAVE */
    {38, 110,  95,  45, 120,  30, 110,   0}};  /* HARD */
static void acid_preset(acid_t *a, uint32_t n)  /* (deja on como estaba) */
{
    uint32_t i;
    n %= NAPRE;
    a->magic = ACID_MAGIC;
    for (i = 0; i < NAB; i++) a->v[i] = ACID_PRE[n][i];
    a->preset = (uint8_t)n;
}

#define ACID_ACC_VEL 101u                       /* (los pasos de la SMK salen a 100: esos no son acento) */
#define ACID_SLIDE_WIN 441u                     /* 10 ms: un paso de gate largo de la SMK deja menos que eso */
static volatile uint8_t ctl_acid[NAB], ctl_acid_on;   /* main loop -> ISR */

static struct {
    uint32_t ph, rel, on, note, nheld;
    uint8_t held[8];
    int32_t p8, t8, amp, fenv, acc, s[4], hp, last, gate_amp;
} ac;

static void acid_note_on(uint32_t note, uint32_t vel)   /* (ISR) */
{
    uint32_t i, slide = ac.on && (ac.nheld || ac.rel);
    for (i = 0; i < ac.nheld && ac.held[i] != note; i++) ;
    if (i == ac.nheld && ac.nheld < 8u) ac.held[ac.nheld++] = (uint8_t)note;
    ac.note = note; ac.t8 = (int32_t)note << 8; ac.rel = 0;
    ac.gate_amp = vel >= ACID_ACC_VEL ? 32767 : 22000;
    if (vel >= ACID_ACC_VEL) ac.acc += ((32767 - ac.acc) * (int32_t)ctl_acid[AB_ACC]) >> 8;   /* se acumula */
    if (slide) return;
    ac.p8 = ac.t8; ac.fenv = 32767; ac.on = 1;
}
static void acid_note_off(uint32_t note)        /* (ISR) */
{
    uint32_t i, j;
    for (i = j = 0; i < ac.nheld; i++) if (ac.held[i] != note) ac.held[j++] = ac.held[i];
    ac.nheld = j;
    if (j && note == ac.note) { ac.note = ac.held[j - 1u]; ac.t8 = (int32_t)ac.note << 8; return; }   /* legato: slide */
    if (!j && note == ac.note && ac.on) ac.rel = ACID_SLIDE_WIN;
}
static void acid_all_off(void) { ac.nheld = 0; if (ac.on) ac.rel = 1; }
static void acid_cut(void) { ac.on = ac.rel = ac.nheld = 0; ac.amp = ac.fenv = ac.acc = 0; ac.s[0] = ac.s[1] = ac.s[2] = ac.s[3] = ac.hp = ac.last = 0; }

/* CTL muestras de la pista A a su bus (estéreo, la escala de las voces). 1 = sonó algo */
static uint32_t acid_render(int32_t *out, uint32_t n)
{
    uint32_t i, inc, dec, wave;
    int32_t k, idx, g, drv, sl;
    if (!ac.on) return 0;
    sl = 65536 * 16 / (int32_t)(10u + ctl_acid[AB_SLIDE] * 2u) / 44;   /* SLIDE: tau ~10..265 ms, Q16 por bloque */
    ac.p8 += (int32_t)(((int64_t)(ac.t8 - ac.p8) * sl) >> 16);
    if (ac.p8 != ac.t8 && (ac.t8 - ac.p8 < 2 && ac.p8 - ac.t8 < 2)) ac.p8 = ac.t8;
    inc = pitch_inc(ac.p8 + ctl_tune8);
    dec = KICK_DEC[50u + ctl_acid[AB_DEC] * 77u / 127u - (ac.acc > 16384 ? 30u : 0u)];   /* DECAY: -60 dB en ~0,3 .. 3 s; con acento, más rápido */
    idx = 60 + (int32_t)ctl_acid[AB_CUT] * 130 / 127 + ((ac.fenv * (int32_t)ctl_acid[AB_ENV]) >> 15) + ((ac.acc * (int32_t)ctl_acid[AB_ENV]) >> 16);
    g = ACID_G[clampi(idx, 0, 255)];
    k = (int32_t)ctl_acid[AB_RESO] * 5600 / 127;   /* realimentación Q10: hasta ~4,2 (chilla, casi oscila) */
    drv = 256 + (int32_t)ctl_acid[AB_DRIVE] * 12;  /* x1 .. x7 (Q8) */
    wave = ctl_acid[AB_WAVE] >= 64u;
    for (i = 0; i < n; i++) {
        int32_t x, fb, y, j;
        uint32_t ph = ac.ph += inc;
        x = (int32_t)(ph >> 16) - 32768;          /* sierra */
        if (wave) x = ph < 0x80000000u ? -24000 : 24000;   /* shortcut: cuadrada sin polyBLEP (aliasing arriba de ~2 kHz), mejorar si se oye */
        else if (ph < inc) { int32_t t = (int32_t)(((uint64_t)ph << 15) / inc); x += (32768 - t) * (32768 - t) >> 15; }   /* polyBLEP del salto */
        fb = ac.s[3] - ac.hp;                     /* el pasa-altos de la realimentación (~150 Hz): menos graves en la resonancia */
        ac.hp += (fb * 700) >> 15;
        x = softclip((x >> 1) - ((fb * k) >> 10));   /* (la mitad: deja lugar a la resonancia antes de saturar) */
        for (j = 0; j < 4; j++) { ac.s[j] += (g * (x - ac.s[j])) >> 15; x = j < 3 ? softclip(ac.s[j]) : ac.s[j]; }
        y = softclip((x * drv) >> 7);              /* (x2: lo que se sacó a la entrada) */
        y = (y * (ac.amp >> 15)) >> 15;
        ac.last = y;
        out[2u * i] += (y * 2896) >> 12; out[2u * i + 1u] += (y * 2896) >> 12;
        /* las envolventes (la del filtro se lee por bloque, cae por muestra) */
        ac.fenv = (int32_t)(((int64_t)ac.fenv * dec) >> 30);
        if (ac.rel && ac.rel != 1u) ac.rel--;
        if (ac.rel == 1u) { ac.amp -= ac.amp >> 8; if (ac.amp < (1 << 16)) { ac.on = 0; ac.rel = 0; ac.amp = 0; } }   /* ~6 ms */
        else ac.amp += ((ac.gate_amp << 15) - ac.amp) >> 6;   /* ataque ~1,5 ms */
    }
    ac.acc -= ac.acc >> 9;                        /* el acento acumulado se va en ~0,2 s */
    return 1;
}
