/* SPDX-License-Identifier: GPL-3.0-only */
/* (rei01 0.3) El transporte, sin secuenciador: rei01 no tiene pasos ni patrones (los toca la SMK por MIDI). Queda
 * lo que el arpegiador necesita para ir a tiempo: START / STOP / CONTINUE del MIDI (ctl_seq_run), el pulso contado
 * en frames (seq_beat_cnt) y el enganche de fase al reloj MIDI del maestro (ext_measure / ext_latch, de OberVave 3.9).
 * Sin reloj de salida, sin click, sin cuenta previa. Corre en el ISR, por bloque de control, después de los arps. */
#define NTRK 4u                                 /* (las cuatro pistas A-D: cuatro sonidos, cada uno con su arp) */
#ifndef TRACE
#define TRACE(k, a, b) ((void)0)
#endif

/* main loop / midi_rt -> ISR */
static volatile uint32_t ctl_seq_run, ctl_seq_restart;
/* ISR -> main loop: los pulsos contados (la luz de G5 con GLO sostenido) */
static volatile uint32_t ui_seq_beat;
static uint32_t seq_was, seq_beat_cnt, seq_beat_n;

static int seq_phase(uint32_t *ph) { *ph = seq_beat_cnt; return ctl_seq_run && seq_was; }
static int seq_starting(void) { return ctl_seq_run && (!seq_was || ctl_seq_restart); }

/* MIDI clock lock. The clock's tempo alone lets our beat slide off the master's (its 48-frame rounding, the 0.3 % it
 * must move before it is taken, the jitter): ~0.4 s in 5 minutes. So where the master's quarter (24 clocks from its
 * START) falls against our beat is measured, and the next quarter of ours is stretched or shortened by part of it, a
 * PI loop: the proportional half takes the phase back, the integral the tempo's offset. Beat, tracks and arp all read
 * the one quarter latched on the beat (seq_q), so the tracks stay on the beat while it moves. */
static uint32_t ext_seen, ext_q0;
static int32_t ext_err, ext_i;                  /* frames, + = our beat came early */
/* (3.9, the user 2026-12-12: an FM-1 beside a VIBE "läuft auseinander") started here with PLAY while a clock comes in,
 * no START from the master: the tempo alone again, ~60 ms a minute at 97 BPM. ctl_ext_lock 2 = locked to the clock all
 * the same, where our beat stood against its quarters at the first one (ext_ref): that distance is kept. */
static int32_t ext_ref; static uint32_t ext_ref_ok;
static void ext_measure(void)                   /* (each block) a master's quarter began: how far off our beat is */
{
    uint32_t q = quarter_len();
    int32_t e;
    if (!ctl_ext_lock && ctl_ext_quarter) { ctl_ext_lock = 2u; ext_ref_ok = 0; ext_seen = ctl_ext_beats; return; }
    if (ext_seen == ctl_ext_beats) return;
    ext_seen = ctl_ext_beats;
    if (!ctl_ext_lock || !ctl_ext_quarter) return;
    e = seq_beat_cnt < q / 2u ? (int32_t)seq_beat_cnt : (int32_t)seq_beat_cnt - (int32_t)q;
    if (ctl_ext_lock == 2u) {
        if (!ext_ref_ok) { ext_ref = e; ext_ref_ok = 1; return; }
        e -= ext_ref;
        if (e > (int32_t)(q / 2u)) e -= (int32_t)q; else if (e < -(int32_t)(q / 2u)) e += (int32_t)q;
    }
    ext_err = e;
}
static void ext_latch(void)                     /* (on our beat) the quarter that starts now */
{
    int32_t q = (int32_t)ctl_ext_quarter, c = 0, lim;
    seq_q = tempo_quarter();
    if (!q) { ext_err = ext_i = 0; return; }
    lim = q / 64;
    if (ctl_ext_quarter != ext_q0) {            /* the tempo measured again: a small step is the measurement's own (its
                                                 * jitter, 256-frame blocks over 2 s), the quarter goes on as it was;
                                                 * a big one is a new tempo, its offset new too */
        int32_t d = (int32_t)ext_q0 - q;
        ext_i = ext_q0 && d >= -lim && d <= lim ? ext_i + d : 0;
        ext_q0 = ctl_ext_quarter;
    }
    if (ctl_ext_lock) {
        ext_i = clampi(ext_i + ext_err / 8, -lim, lim);
        lim = q / 32; c = clampi(ext_i + ext_err / 2, -lim, lim);   /* (at most ~3 % a quarter: no audible lurch) */
    }
    ext_err = 0;
    seq_q = (uint32_t)(q + c);
}


static void seq_tick(void)
{
    uint32_t q;
    if (!ctl_seq_run) {
        seq_q = 0;
        if (ctl_ext_lock == 2u) ctl_ext_lock = 0;   /* (our own lock: the next start finds its place anew) */
        seq_was = 0;
        return;
    }
    if (!seq_was || ctl_seq_restart) {          /* START: el pulso desde el 1 en este bloque */
        ctl_seq_restart = 0;
        seq_beat_cnt = 0;
        seq_beat_n = 0;
        seq_was = 1;
        seq_q = ext_q0 = 0; ext_err = ext_i = 0; ext_seen = ctl_ext_beats;   /* (the master's quarters from here) */
        ext_ref_ok = 0;
    }
    ext_measure();
    if (seq_beat_cnt < CTL) ext_latch();
    q = quarter_len();
    if (seq_beat_cnt < CTL) {                   /* un pulso en este bloque */
        TRACE('B', seq_beat_n, eng_t - CTL - seq_beat_cnt);   /* (tests/clock_sync_test.py: the beat's frame) */
        ui_seq_beat++;
        seq_beat_n++;
    }
    seq_beat_cnt += CTL;
    if (seq_beat_cnt >= q)                      /* the next beat: what is over keeps going (a DAW's quarter is any length) */
        seq_beat_cnt = seq_beat_cnt - q < CTL ? seq_beat_cnt - q : 0u;
}
