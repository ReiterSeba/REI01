/* SPDX-License-Identifier: GPL-3.0-only */
/* rei01: firmware for the M-VAVE FM-1 as a sound module of the SMK-37 Elite (FNTSMG-37), forked from OberVave 3.9
 * (zvenson/obervave, GPL-3), an analog-style polysynth in the spirit of the classic American poly synths of 1979-84.
 * Four tracks A-D, each with its own sound and arpeggiator, sharing the eight voices (MIDI channel and the next three);
 * a mixer (level, pan, four effect sends, mute, solo) with a MASTER (DJ filter, drive, compressor); a synthesized kick
 * on MIDI channel 10 (obv_kick.h); 8 memories of sounds, mix and kick. (rei01 0.3) No sequencer: the SMK plays it.
 * Built on Dinghy's platform (platform.c).
 *
 *   obv_dsp.h       oscillators (polyBLEP events), filter (trapezoidal SVF), tanh
 *   obv_params.h    the parameter table: patches, pages, MIDI CC
 *   obv_fx.h        chorus, ping-pong delay, plate reverb (after the voices, same ISR)
 *   obv_kick.h      (rei01) the kick: sine, pitch sweep, click, saturation; 8 factory kicks
 *   obv_engine.h    the voices, envelopes, LFO, arpeggiator: all in the audio ISR
 *   obv_transport.h (rei01 0.3) MIDI START / STOP and the clock's phase lock, for the arps
 *   obv_patches.h   the factory programs
 *   this file       the panel, MIDI, the screen, the storage
 *
 * Integers only (no FPU, no 64-bit division); tests/host.c runs this on a computer. */
#if BOARD_SMK37
#error "rei01 is for the FM-1 only (OberVave's SMK-37 build needs its sequencer, gone in rei01 0.3)"
#endif
static void app_idle(void);
#define LCD_IDLE() app_idle()                   /* (lcd.c: while the DMA runs) */
#include <stdint.h>
static void midi_rt(uint32_t st);
#define MIDI_RT_HOOK(st) midi_rt(st)            /* (usb.c, midi_uart.c: clock and transport as they arrive) */
#define LCD_MIRROR 1                            /* (lcd.c: what is painted also goes to FM-1 Mirror – obv_mirror.h) */
#include "platform.c"
#include "obv_mirror.h"
#include "obv_dsp.h"
#include "obv_params.h"
#include "obv_fx.h"
#include "obv_kick.h"                            /* (rei01) el BOMBO: canal 10 */
#include "obv_engine.h"
#include "obv_transport.h"                       /* (rei01 0.3) solo el transporte: sin secuenciador */
#include "obv_patches.h"
#include "cpu_meter.h"

static cpu_meter_t cpu_m;                     /* the GLOBAL page: the slowest half of the last 2 s, the late ones */

static void app_audio(int32_t *out, uint32_t n)
{
#ifndef OBV_HOST
    uint32_t t0 = fm1_ticks();
#endif
    engine_audio(out, n);
#ifndef OBV_HOST
    ui_render_us = (fm1_ticks() - t0) / FM1_TICKS_PER_US;
    cpu_meter_add(&cpu_m, ui_render_us, fm1_ms);
#endif
}

/* ---- what survives a power-off: the user programs and the globals, one settings sector */
#define NFXP (P_REV_MIX - P_CHO_RATE + 1u)     /* the effects' parameters */
#define SET_VERSION 7u                          /* 7: 3.0, four tracks and the mixer; 3: 1.5, the programs in their own sectors;
                                                   2: 1.4, 32 programs in here */
static struct {
    uint8_t version, prog, tempo, midi_ch;      /* midi_ch 0 = omni, else 1..16: track A's channel, B-D the next three */
    int8_t tune, oct;
    uint8_t pat, click;                         /* pat: the sequencer pattern (its own flash slot); click: CLICK_* */
    uint8_t tprog[NTRK];                        /* each track's program */
    uint8_t mix_lvl[NTRK];                      /* the mixer: level 0..127 (100 = unity) */
    uint8_t mix_cho[NTRK], mix_dly[NTRK], mix_rev[NTRK];   /* the sends into chorus, delay, reverb 0..127 */
    int8_t mix_pan[NTRK];                       /* -64..64 */
    uint8_t mix_mute, mix_solo, rec_q, sync_int;   /* mute, solo: bit t; rec_q: CH11_OK once the channel was moved to 11; sync_int: 1 = SYNC INTERNAL
                                                 * (a MIDI clock, start and stop are ignored) */
    uint8_t fx[NFXP], fx_ok;                    /* the effects (chorus, delay, reverb): the song's, not a sound's; ok: FX_OK */
    uint8_t rec_qt[NTRK], rec_qt_ok;            /* REC's quantise per track; ok: RQT_OK */
    uint8_t mix_drv[NTRK], dv_type, dv_amt, dv_tone, dv_mix, dv_ok;   /* the drive send per track, the drive's type,
                                                   amount, tone, return; ok: DV_OK */
    uint8_t m_vol, m_dj, m_drive, m_comp, m_ok; /* MASTER: volume (100 = unity), DJ filter (64 = off, below LP, above
                                                   HP), drive, compressor; ok: M_OK */
    uint8_t link, link_ok;                      /* (3.4) VIBE LINK: 0 off, 1 on, 2 control – obv_link.h; ok: LINK_OK */
    uint8_t sc_key, sc_scale, sc_chord, sc_tun, sc_ok;   /* (3.6) the SCALE page: KEY 0..11, SCALE, CHORD, TUNING – obv_scale.h; ok: SC_OK */
    uint8_t clk_out, wheel, lights, su_ok;      /* (3.7) the SETUP page: MIDI clock out, the mod wheel's (CC 1) destination,
                                                 * the panel's backlight 0..3; ok: SU_OK. (SYNC is sync_int: 0 AUTO, 1
                                                 * INTERNAL, 2 USB, 3 TRS) */
} set;
#define SET_SIZE_36 ((uint32_t)((uint8_t *)&set.clk_out - (uint8_t *)&set))   /* (3.6's settings: without the SETUP page) */
#define SU_OK 0x37u
#define NSYNC 4u
#define SET_SIZE_35 ((uint32_t)((uint8_t *)&set.sc_key - (uint8_t *)&set))   /* (3.5's settings: the same, without the SCALE page) */
#define MIDI_OUT_CH (set.midi_ch ? (set.midi_ch - 1u + seq_trk % NTRK) & 15u : 0u)   /* the keys go out on the track's MIDI channel (OMNI: 1) */
#define RQT_OK 0xA5u
#define CH11_OK 0x0Bu                           /* (0.10) rec_q = this: the MIDI CH 11 move was made (FNTSMG-37 3.6: A-D = ch 11-14) */
static const char *const LK_NAME[3] = {"LINK OFF", "LINK ON", "LINK CONTROL"};   /* (3.4) VIBE LINK, obv_link.h */
#define M_OK 0x3Cu
#define DV_OK 0x5Du
static const char *const DV_NAME[NDV] = {"OVERDRV", "DIST", "FUZZ", "CRUSH"};
#define FX_OK 0x5Au
static const uint8_t TPROG_DEF[NTRK] = {0, 6, 42, 57};   /* DARK ARP, FAT BASS, WARM PAD, SOLO LEAD */
typedef struct {                                /* SET_VERSION 3 (1.5.x): read once, to bring the globals over */
    uint8_t version, prog, tempo, midi_ch;
    int8_t tune, oct;
    uint8_t pat, click;
} set_v3_t;
typedef struct {                                /* SET_VERSION 2 (1.4.3 and before): read once, to bring the programs over */
    uint8_t version, prog, tempo, midi_ch;
    int8_t tune, oct;
    uint8_t pat, click;
    uint32_t used;
    patch_t user[32];
} set_v2_t;
static uint32_t set_dirty, set_t;
/* the user's programs: PS_N to a flash sector (psect_load / psect_save), all of them in RAM */
#define PS_N 50u
#define PS_TAG 0x36564F42u                      /* "BOV6" (rei01 0.6: ENV>POS before the name) */
#define PS_TAG_05 0x50564F42u                   /* "BOVP": the name one byte earlier */
static void patch_06(patch_t *p)                /* (rei01 0.6) a patch saved before ENV>POS: the name moves up one byte */
{
    uint32_t i;
    for (i = PATCH_NAME; i; i--) p->v[NPARAM + i - 1u] = p->v[NPARAM + i - 2u];   /* (no memmove on this platform) */
    p->v[P_ENV_POS] = 64;
}
typedef struct { uint32_t tag; uint8_t used[PS_N], pad[2]; patch_t p[PS_N]; } psect_t;
_Static_assert(sizeof(psect_t) <= SETTINGS_MAX, "a program sector outgrew its flash sector");
_Static_assert(NPSECT * PS_N >= NPROG, "too few program sectors");
static psect_t psect[NPSECT];
static uint32_t ps_dirty;                       /* bit i: program sector i to save */

static uint32_t page = PG_PERFORM, hold;       /* hold: bit t = track t's HOLD */
static uint32_t trk_prog[NTRK], trk_edited[NTRK];   /* each track's program, and whether its sound was changed since */
static uint32_t mix_row;                        /* the mixer page's knobs: 0 LEVEL, 1 PAN, 2 CHORUS, 3 DELAY, 4 REVERB, 5 DRIVE, 6 MASTER, (rei01 0.7) 7 MASTER 2 (OTT) */

/* the panel (rei01 0.3: no sequencer; the SMK plays the FM-1 over MIDI) */
static uint32_t seq_trk;                        /* the track the panel is on, A-D (ALGORITHM): its sound plays and is edited */
static uint32_t beat_seen, beat_t, toast_t;
static const char *toast;
static int is_mem_page(uint32_t pg) { return pg == PG_MEM; }
/* (3.5.1, a user on the hub: "the save button just opens a save/load/copy/paste/initialize menu, with a simple list of
 * memory slots ... no auto-save; re-load the current memory to revert") MEMORY: SAVE tapped opens it. (rei01 0.3) A
 * memory holds the four tracks' sounds, the mixer, the effects, DRIVE, MASTER and the kick, no steps. What plays is the
 * working copy of the memory loaded last (set.pat); only SAVE writes the flash. KNOB 1 / PRESETS the memory, KNOB 2 /
 * SELECT the action, SAVE does it; what throws unsaved changes away or overwrites another memory asks once more */
enum { MA_SAVE, MA_LOAD, MA_COPY, MA_PASTE, MA_INIT, NMA, MA_SOUND };   /* (rei01 2.0) SOUND (a program save) is gone */
static const char *const MA_NAME[NMA + 1] = {"SAVE", "LOAD", "COPY", "PASTE", "INIT", "SOUND"};
static uint32_t slot_sel, pend_slot;            /* pend_slot: a memory + 1 whose save waits for the quiet (an erase stalls the sound) */
static uint32_t mem_act, mem_arm, mem_arm_t, prog_sel, clip_ok;   /* mem_arm: the action + 1 that asks */
/* the panel as sloopDX's: a function button tapped (let go, nothing else touched) opens its pages; held, it is a
 * layer (the keys and knobs change job until it is let go; HOME tapped while it is held locks it open). (rei01 0.3)
 * SEQ and EDIT are page buttons only: SEQ = BOMBO / BOMBO 2, EDIT = the oscillator and filter pages */
enum { L_NONE, L_GLO, L_SAVE, L_FX };
static uint32_t layer, layer_lock, layer_used, layer_t, layer_btn;
#define KEY_VEL(k) 100
#define NM_HOME "HOME"
#define NM_SELBTN "SELECT"
#define NM_K1 "K1"
#define NM_K2 "K2"
#define NM_SAVE "SAVE"
static uint32_t tap_t[3];
static void say(const char *s) { toast = s; toast_t = fm1_ms; }
static void fmt_u(char *s, uint32_t v);
static uint32_t slen(const char *s);
static void scat(char *d, const char *s);

/* GLO held: the white keys 1-16 (KEY_STEP) */
static const int8_t KEY_STEP[27] = {0, -1, 1, -1, 2, -1, 3, 4, -1, 5, -1, 6, 7, -1, 8, -1, 9, -1, 10, 11, -1, 12, -1, 13, 14, -1, 15};
static uint8_t cc_map[128];                     /* MIDI CC -> parameter + 1, 0 = none */

static void prog_get(uint32_t n, patch_t *p)    /* program n: the user's, else the factory's (65-70: VIBE's, 71-99: INIT) */
{
    n %= NPROG;
    if (psect[n / PS_N].used[n % PS_N]) *p = psect[n / PS_N].p[n % PS_N];
    else patch_from_factory(p, n < NFACT ? &FACTORY[n] : n < NFACT + NVIBE ? &FACT_VIBE[n - NFACT] : &FACT_INIT);
}

static void prog_put(uint32_t n, const patch_t *p)   /* program n is the user's now; saved when quiet */
{
    n %= NPROG;
    psect[n / PS_N].p[n % PS_N] = *p;
    psect[n / PS_N].used[n % PS_N] = 1;
    ps_dirty |= 1u << (n / PS_N);
    set_t = fm1_ms;
}

/* four sounds, one per track: the panel is on the chosen track's (ALGORITHM, the pads' last row): the keys play it,
 * the pages edit it, PRESETS picks it, SAVE saves it. The effects are one chain: track A's sound sets them. */
static const char *const TRK_N[NTRK] = {"ACIDO", "SINTE", "BOMBO", "-"};   /* (rei01 2.0) A = el ácido, B = el sinte, C = el bombo (nivel, mute, solo) */
#define NPRE_SYN (NFACT + NVIBE)                 /* (rei01 2.0) PRESETS: solo los de fábrica */
static uint8_t last_note[3] = {255, 255, 255};   /* (rei01 2.0) EN VIVO: la última nota de cada sonido (255: ninguna) */
/* the effects are global (as a DAW's return tracks): a sound on track A brings no effects with it and takes none away,
 * so a program change, a dice or a load on A never cuts the reverb's tail. They live in track A's patch (the FX page
 * and the engine read them there) and are kept in set.fx */
static void fx_keep(patch_t *p) { uint32_t i; if (set.fx_ok == FX_OK) for (i = 0; i < NFXP; i++) p->v[P_CHO_RATE + i] = set.fx[i]; }
static void fx_sync(void)                       /* the effects as edited (FX page, MIDI CC) into the settings */
{
    uint32_t i, ch = set.fx_ok != FX_OK;
    for (i = 0; i < NFXP; i++) if (set.fx[i] != live_p[0].v[P_CHO_RATE + i]) { set.fx[i] = live_p[0].v[P_CHO_RATE + i]; ch = 1; }
    if (ch) { set.fx_ok = FX_OK; set_dirty = 1; set_t = fm1_ms; }
}
static int is_a_only(uint32_t p) { return p >= P_CHO_RATE && p <= P_REV_MIX; }   /* (the effects: one chain; each sound has its arp) */
static patch_t *ed_patch(uint32_t p) { return is_a_only(p) ? &live_p[0] : &live_p[1]; }   /* (rei01 2.0) the panel edits the SINTE (B): A is the acid */
static uint32_t ed_prog(void) { return trk_prog[1]; }
static uint32_t ed_edited(void) { return trk_edited[1]; }

static void trk_load(uint32_t t, uint32_t n)    /* track t: program n */
{
    patch_t p;
    t %= NTRK; n %= NPROG;
    prog_get(n, &p);
    if (!t) fx_keep(&p);                        /* (track A: the effects stay) */
    live_p[t] = p;
    trk_prog[t] = n;
    trk_edited[t] = 0;
    set.tprog[t] = (uint8_t)n;
    if (!t) set.prog = (uint8_t)n;
    set_dirty = 1; set_t = fm1_ms;
}

/* the panel's notes (keys, pads, MIDI) go to the sound the panel is on; a release goes where its note began */
/* part: the track the note plays on. Each source (a key, an outer key, a pad, MIDI) keeps the track its note began on
 * and lets go there: one note number can sound on two tracks at once (a key held through a K3 turn, the same note from
 * MIDI), and a track per note number sent the second one's release to the first one's track: a voice hung */
static void play_note(uint32_t on, uint32_t note, uint32_t vel, uint32_t part)
{
    note_event_p(part % NTRK, on, note & 127u, vel);
    if (on && part < 2u) last_note[part] = (uint8_t)(note & 127u);
}
#include "obv_scale.h"                         /* (3.6) KEY, SCALE, CHORD, TUNING */

/* ---- (3.7) the SETUP page (GLO: GLOBAL, OUTPUT, SCALE, SETUP): SYNC, CLOCK OUT, WHEEL, LIGHTS; its title: the version
 * and the battery. All asked for on GitHub (#27, #31, #34, #21 / #9, #16) */
static const char *const SYNC_TAG[NSYNC] = {" AUTO", " INT", " USB", " TRS"};
static const char *const SYNC_SAY[NSYNC] = {"SYNC AUTO: A MIDI CLOCK LEADS", "SYNC INTERNAL", "SYNC USB: ITS CLOCK LEADS", "SYNC TRS: ITS CLOCK LEADS"};
#define NWHEEL 5u                               /* the mod wheel (CC 1): the LFO's depth as before, or a parameter */
static const char *const WHEEL_NAME[NWHEEL] = {"LFO", "CUTOFF", "RESO", "ENV AMT", "LFO RATE"};
static const uint8_t WHEEL_P[NWHEEL] = {P_MOD_DEPTH, P_CUTOFF, P_RESO, P_FENV_AMT, P_LFO_RATE};
#define NLIGHTS 4u                              /* the backlight: every button and key glows, the lit ones stay brighter */
static const char *const LIGHTS_NAME[NLIGHTS] = {"OFF", "LOW", "MID", "HIGH"};
static volatile uint32_t clk_n;                 /* (defined below, with midi_rt's others) */
static void sync_set(uint32_t m)
{
    set.sync_int = (uint8_t)(m % NSYNC); set_dirty = 1; set_t = fm1_ms;
    ctl_ext_quarter = 0; ctl_ext_lock = 0; clk_n = 0;   /* (the tempo is measured again, by the one that leads now) */
}
static void setup_apply(void)
{
#if !defined(OBV_HOST) && !BOARD_SMK37
    {
        static const uint16_t NS[NLIGHTS] = {0u, 1000u, 2000u, 4000u};   /* (a lit LED ~95 us a frame; 4000 = the glow's) */
        uint32_t c;
        for (c = 0; c < FM1_NCOL; c++) fm1_led_bg[c] = 0x1Eu;   /* rows 1..4: every LED there is */
        fm1_led_bg_ns = NS[set.lights % NLIGHTS];
    }
#endif
}
static int32_t ui_bat = -1;                     /* the battery, 0..3; -1: not known (the SMK-37, USB only) */
/* (3.8) the battery for the header: read every 2 s, smoothed, and a level changes only once the reading is clearly
 * past its threshold (it sags under load: no flicker between two levels). 1 = the level changed */
static int bat_poll(void)
{
    static uint32_t t;
    static int32_t avg;
    int32_t a, l = ui_bat;
    static const int16_t TH[3] = {531, 561, 591};
    if (t && fm1_ms - t < 2000u) return 0;
    t = fm1_ms | 1u;
#ifdef OBV_HOST
    { const char *e = getenv("OBV_BAT"); a = -1; if (e) for (a = 0; *e >= '0' && *e <= '9'; e++) a = a * 10 + (*e - '0'); }   /* (test: the ADC's reading) */
#elif BOARD_SMK37
    a = -1;
#else
    a = fm1_adc_read(FM1_ADC_BATT);
#endif
    if (a < 0) return 0;
    avg = avg ? avg + (a - avg) / 4 : a;
    if (l < 0) l = avg >= TH[2] ? 3 : avg >= TH[1] ? 2 : avg >= TH[0] ? 1 : 0;
    while (l < 3 && avg >= TH[l] + 6) l++;
    while (l > 0 && avg < TH[l - 1] - 6) l--;
    if (l == ui_bat) return 0;
    ui_bat = l;
    return 1;
}
static const char *setup_title(void)            /* "V3.7 BAT 2/3" (the battery: sloopDX's thresholds on the divider) */
{
    static char b[24];
    b[0] = 0; scat(b, "V"); scat(b, APP_VER);
#if !defined(OBV_HOST) && !BOARD_SMK37
    {
        int32_t a = fm1_adc_read(FM1_ADC_BATT);
        if (a >= 0 && slen(b) < 10u) { scat(b, " BAT "); fmt_u(b + slen(b), a >= 591 ? 3u : a >= 561 ? 2u : a >= 531 ? 1u : 0u); scat(b, "/3"); }
    }
#endif
    return b;
}
static const char *cores_say(void)              /* (3.8) SETUP opened: what the second core did at power-on */
{
#if !defined(OBV_HOST) && FELUCCA_CPU1
    static char b[28];
    static const char HEX[] = "0123456789ABCDEF";
    uint32_t i, n;
    if (cpu1_state == CPU1_OK) {                /* and how long the second one worked on the last audio half */
        for (n = 0; n < FM1_C1_STACK_WORDS && _c1_ustack[n] == FM1_C1_MARK; n++) {}   /* its stack: bytes never touched */
        b[0] = 0; scat(b, "2ND "); fmt_u(b + slen(b), ui_c1_pk); ui_c1_pk = 0; scat(b, "US STK "); fmt_u(b + slen(b), 4u * n);
        return b;
    }
    b[0] = 0; scat(b, cpu1_state == CPU1_NOSTART ? "1 CORE: NO START " : "1 CORE: TEST ");
    n = slen(b);
    for (i = 0; i < 8u; i++) b[n + i] = HEX[cpu1_trace_seen >> (28u - 4u * i) & 15u];   /* (how far it came: fm1_cpu1.S) */
    b[n + 8u] = 0;
    return b;
#else
    return 0;
#endif
}

/* ---- the mixer: the settings (saved) into the engine; mute and solo as one mask of silent tracks */
static void mix_apply(void)
{
    uint32_t t, solo = set.mix_solo & ((1u << NTRK) - 1u);
    for (t = 0; t < NTRK; t++) {
        ctl_mix_lvl[t] = (uint8_t)(set.mix_lvl[t] > 127u ? 127u : set.mix_lvl[t]);
        ctl_mix_pan[t] = (int8_t)clampi(set.mix_pan[t], -64, 64);
        ctl_mix_cho[t] = (uint8_t)(set.mix_cho[t] > 127u ? 127u : set.mix_cho[t]);
        ctl_mix_dly[t] = (uint8_t)(set.mix_dly[t] > 127u ? 127u : set.mix_dly[t]);
        ctl_mix_rev[t] = (uint8_t)(set.mix_rev[t] > 127u ? 127u : set.mix_rev[t]);
        ctl_mix_drv[t] = (uint8_t)(set.mix_drv[t] > 127u ? 127u : set.mix_drv[t]);
    }
    ctl_mix_off = solo ? ~solo & ((1u << NTRK) - 1u) : set.mix_mute & ((1u << NTRK) - 1u);
    ctl_dv_type = set.dv_type; ctl_dv_amt = set.dv_amt; ctl_dv_tone = set.dv_tone; ctl_dv_mix = set.dv_mix;   /* (VIBE) */
    /* MASTER to the sound at once (#19, dmochen: VOLUME, DJ FILTER, DRIVE, COMP did nothing – they reached it only with
     * the next pattern's change) */
    ctl_m_vol = set.m_vol; ctl_m_dj = set.m_dj; ctl_m_drive = set.m_drive; ctl_m_comp = set.m_comp;
}

/* ---- (rei01 0.3) the 8 MEMORIES, no steps: each one keeps the four tracks' sounds with their edits and program
 * numbers, the mixer (level, pan, the four sends, mute, solo), the effects, DRIVE, MASTER and the kick, one flash slot
 * each (platform.c's slot_load / slot_save), all eight in RAM. A new format (REI1): OberVave's patterns are not read
 * (Rei 2026-12-13: the memories start empty) */
#define MEM_MAGIC 0x32494552u                   /* "REI2" (0.6) */
#define MEM_MAGIC_05 0x31494552u                /* "REI1": patches before ENV>POS */
#define NMEM NBLOB
typedef struct {
    uint8_t lvl[NTRK], cho[NTRK], dly[NTRK], rev[NTRK], drv[NTRK]; int8_t pan[NTRK];
    uint8_t mute, solo, fx[NFXP], dv_type, dv_amt, dv_tone, dv_mix, m_vol, m_dj, m_drive, m_comp;
} mixset_t;
typedef struct { uint32_t magic; uint8_t prog[NTRK], edited[NTRK]; patch_t p[NTRK]; mixset_t mx; kick_t kick; acid_t acid; } psnd_t;
#define PSND_03 ((uint32_t)__builtin_offsetof(psnd_t, acid))   /* (a memory of rei01 0.3: no acid) */
static kick_t kick_live;                        /* (rei01) the kick as it sounds now (the BOMBO pages edit it) */
static void kick_apply(void) { uint32_t i; for (i = 0; i < NKB; i++) ctl_kick[i] = kick_live.v[i] & 127u; ctl_duck = kick_live.duck & 127u; ctl_ott = kick_live.ott & 127u; }
static acid_t acid_live;                        /* (rei01 0.4) the acid voice as it sounds now (the ACIDO pages edit it) */
static void acid_apply(void) { uint32_t i; for (i = 0; i < NAB; i++) ctl_acid[i] = acid_live.v[i] & 127u; ctl_acid_on = acid_live.on; }
static psnd_t psnd[NMEM];                       /* psnd[n]: memory n as saved (magic 0: empty) */
static psnd_t clip_snd;                         /* MEMORY's COPY */
static uint32_t mem_used;                       /* bit n: memory n holds something */
static int bytes_same(const void *a, const void *b, uint32_t n) { const uint8_t *x = a, *y = b; while (n--) if (*x++ != *y++) return 0; return 1; }
static void mx_from_set(mixset_t *m)
{
    uint32_t t, i;
    for (t = 0; t < NTRK; t++) { m->lvl[t] = set.mix_lvl[t]; m->cho[t] = set.mix_cho[t]; m->dly[t] = set.mix_dly[t]; m->rev[t] = set.mix_rev[t]; m->drv[t] = set.mix_drv[t]; m->pan[t] = set.mix_pan[t]; }
    m->mute = set.mix_mute; m->solo = set.mix_solo;
    for (i = 0; i < NFXP; i++) m->fx[i] = set.fx[i];
    m->dv_type = set.dv_type; m->dv_amt = set.dv_amt; m->dv_tone = set.dv_tone; m->dv_mix = set.dv_mix;
    m->m_vol = set.m_vol; m->m_dj = set.m_dj; m->m_drive = set.m_drive; m->m_comp = set.m_comp;
}
static void mx_to_set(const mixset_t *m)        /* into the settings and the engine */
{
    uint32_t t, i;
    for (t = 0; t < NTRK; t++) { set.mix_lvl[t] = m->lvl[t]; set.mix_cho[t] = m->cho[t]; set.mix_dly[t] = m->dly[t]; set.mix_rev[t] = m->rev[t]; set.mix_drv[t] = m->drv[t]; set.mix_pan[t] = m->pan[t]; }
    set.mix_mute = m->mute; set.mix_solo = m->solo;
    for (i = 0; i < NFXP; i++) set.fx[i] = m->fx[i];
    set.fx_ok = FX_OK;
    set.dv_type = m->dv_type; set.dv_amt = m->dv_amt; set.dv_tone = m->dv_tone; set.dv_mix = m->dv_mix;
    set.m_vol = m->m_vol; set.m_dj = m->m_dj; set.m_drive = m->m_drive; set.m_comp = m->m_comp;
    mix_apply();
}
static void snd_capture(psnd_t *s)              /* what plays now (the panel's working copy) */
{
    uint32_t t;
    memset(s, 0, sizeof *s);                    /* (the padding too: two captures of the same compare equal) */
    s->magic = MEM_MAGIC;
    for (t = 0; t < NTRK; t++) { s->p[t] = live_p[t]; s->prog[t] = (uint8_t)trk_prog[t]; s->edited[t] = (uint8_t)trk_edited[t]; }
    mx_from_set(&s->mx);
    s->kick = kick_live;
    s->acid = acid_live;
}
static void snd_apply(const psnd_t *s)          /* a memory into what plays (playing too: the sounds change under the notes) */
{
    uint32_t t, i;
    if (s->magic != MEM_MAGIC) return;
    for (t = 0; t < NTRK; t++) { live_p[t] = s->p[t]; trk_prog[t] = s->prog[t] % NPROG; trk_edited[t] = s->edited[t]; set.tprog[t] = (uint8_t)trk_prog[t]; }
    for (i = 0; i < NFXP; i++) live_p[0].v[P_CHO_RATE + i] = s->mx.fx[i];
    set.prog = set.tprog[0];
    mx_to_set(&s->mx);
    if (s->kick.magic == KICK_MAGIC) { kick_live = s->kick; kick_apply(); }
    if (s->acid.magic == ACID_MAGIC) acid_live = s->acid; else acid_preset(&acid_live, 0);
    acid_live.on = 1;                           /* (rei01 2.0) A is always the acid */
    acid_apply();
    set_dirty = 1; set_t = fm1_ms;
}
static int work_dirty(void)                     /* the working copy differs from the memory loaded (or that one is empty) */
{
    static psnd_t now;
    if (!(mem_used >> (set.pat % NMEM) & 1u)) return 1;
    snd_capture(&now);
    return !bytes_same(&now, &psnd[set.pat % NMEM], sizeof now);
}
static void mem_read_all(void)                  /* at power-on: the eight memories (what is not REI1 counts as empty) */
{
    uint32_t n;
    mem_used = 0;
    for (n = 0; n < NMEM; n++) {
        if (slot_load(n, &psnd[n], sizeof psnd[n], &psnd[n], 0)) {   /* (0.3's size: without the acid) */
            memset(&psnd[n], 0, sizeof psnd[n]);
            if (slot_load(n, &psnd[n], PSND_03, &psnd[n], 0)) psnd[n].magic = 0;
        }
        if (psnd[n].magic == MEM_MAGIC_05) { uint32_t t; for (t = 0; t < NTRK; t++) patch_06(&psnd[n].p[t]); psnd[n].magic = MEM_MAGIC; }
        if (psnd[n].magic != MEM_MAGIC) { memset(&psnd[n], 0, sizeof psnd[n]); continue; }
        mem_used |= 1u << n;
    }
}
static void snd_init(psnd_t *s)                 /* INIT: the four first sounds (DARK ARP, FAT BASS, WARM PAD, SOLO LEAD), the
                                                 * mixer flat, the effects as now; A into the effects as always */
{
    uint32_t t;
    snd_capture(s);
    for (t = 0; t < NTRK; t++) {
        s->prog[t] = TPROG_DEF[t]; s->edited[t] = 0;
        prog_get(TPROG_DEF[t], &s->p[t]);
        s->mx.lvl[t] = 100; s->mx.pan[t] = 0; s->mx.drv[t] = 0;
        s->mx.cho[t] = s->mx.dly[t] = s->mx.rev[t] = t ? 0 : 127;
    }
    s->mx.mute = s->mx.solo = 0;
    kick_preset(&s->kick, 0);                   /* (rei01) TECHNO */
    acid_preset(&s->acid, 0); s->acid.on = 0;
}

static void cc_map_init(void)
{
    uint32_t i, next = 20;
    for (i = 0; i < NPARAM; i++)
        if (PDEF[i].cc) cc_map[PDEF[i].cc] = (uint8_t)(i + 1u);
    for (i = 0; i < NPARAM; i++) {
        if (PDEF[i].cc) continue;
        while (next < 120u && (cc_map[next] || next == 64u)) next++;
        if (next < 120u) cc_map[next++] = (uint8_t)(i + 1u);
    }
}

static void set_param_in(patch_t *d, uint32_t p, int32_t v)
{
    v = clampi(v, 0, PDEF[p].max);
    if (d->v[p] == v) return;
    d->v[p] = (uint8_t)v;
    trk_edited[(uint32_t)(d - live_p) % NTRK] = 1;
}
static void set_param(uint32_t p, int32_t v) { set_param_in(ed_patch(p), p, v); }

/* REC: a new sound within useful ranges */
static uint32_t rnd;
static uint32_t rn(uint32_t lo, uint32_t hi) { return lo + xorshift(&rnd) % (hi - lo + 1u); }
static void randomize(void)
{
    uint32_t i, r;
    patch_t *d = &live_p[1];
    for (i = 0; i < NPARAM; i++) d->v[i] = PDEF[i].def;
    d->v[P_O1_WAVE] = (uint8_t)rn(1, 3);
    d->v[P_O2_WAVE] = (uint8_t)rn(0, 3);
    d->v[P_O1_PW] = (uint8_t)rn(10, 110);
    d->v[P_O2_PW] = (uint8_t)rn(10, 110);
    d->v[P_O2_LVL] = (uint8_t)rn(60, 127);
    r = rn(0, 9);
    d->v[P_O2_SEMI] = (uint8_t)(r < 4 ? 24 : r < 6 ? 12 : r < 8 ? 36 : r == 8 ? 31 : 43);
    d->v[P_O2_FINE] = (uint8_t)rn(60, 76);
    d->v[P_NOISE] = (uint8_t)(rn(0, 5) ? 0 : rn(10, 70));
    d->v[P_SYNC] = (uint8_t)(rn(0, 4) == 0);
    d->v[P_XMOD] = (uint8_t)(rn(0, 4) ? 0 : rn(20, 100));
    d->v[P_ENV_O2] = (uint8_t)(d->v[P_SYNC] ? rn(70, 110) : 64);
    d->v[P_CUTOFF] = (uint8_t)rn(30, 110);
    d->v[P_RESO] = (uint8_t)rn(0, 90);
    d->v[P_FENV_AMT] = (uint8_t)rn(60, 120);
    d->v[P_FTYPE] = (uint8_t)(rn(0, 2) ? F_LP24 : rn(0, NFTYPE - 1));
    d->v[P_FMORPH] = (uint8_t)rn(0, 127);
    d->v[P_DRIVE] = (uint8_t)(rn(0, 2) ? 0 : rn(10, 70));
    d->v[P_FA] = (uint8_t)rn(0, 90); d->v[P_FD] = (uint8_t)rn(30, 100); d->v[P_FS] = (uint8_t)rn(0, 100); d->v[P_FR] = (uint8_t)rn(20, 100);
    d->v[P_AA] = (uint8_t)rn(0, 80); d->v[P_AD] = (uint8_t)rn(30, 100); d->v[P_AS] = (uint8_t)rn(0, 127); d->v[P_AR] = (uint8_t)rn(20, 100);
    d->v[P_LFO_SHAPE] = (uint8_t)rn(0, 5);
    d->v[P_LFO_RATE] = (uint8_t)rn(20, 100);
    d->v[P_LFO_PITCH] = (uint8_t)(rn(0, 2) ? 0 : rn(5, 40));
    d->v[P_LFO_PWM] = (uint8_t)(rn(0, 1) ? 0 : rn(20, 90));
    d->v[P_LFO_FLT] = (uint8_t)(rn(0, 2) ? 0 : rn(10, 70));
    d->v[P_LFO_DELAY] = (uint8_t)rn(0, 70);
    d->v[P_LFO_PHASE] = (uint8_t)rn(0, 2);
    r = rn(0, 9);
    d->v[P_MODE] = (uint8_t)(r < 6 ? M_POLY : r < 7 ? M_DUAL : r < 9 ? M_UNISON : M_MONO);
    d->v[P_UNI_N] = (uint8_t)rn(2, 6);
    d->v[P_UNI_DET] = (uint8_t)rn(10, 80);
    d->v[P_GLIDE] = (uint8_t)(d->v[P_MODE] >= M_UNISON && rn(0, 1) ? rn(5, 40) : 0);
    d->v[P_VINTAGE] = (uint8_t)rn(0, 100);
    d->v[P_SPREAD] = (uint8_t)rn(20, 127);
    d->v[P_CHO_MIX] = (uint8_t)(rn(0, 2) ? 0 : rn(30, 100));
    d->v[P_DLY_TIME] = (uint8_t)rn(0, NDDIV - 1);
    d->v[P_DLY_FB] = (uint8_t)rn(20, 80);
    d->v[P_DLY_MIX] = (uint8_t)(rn(0, 1) ? 0 : rn(20, 70));
    d->v[P_REV_SIZE] = (uint8_t)rn(40, 127);
    d->v[P_REV_MIX] = (uint8_t)(rn(0, 3) ? rn(15, 60) : 0);
    trk_edited[1] = 1;
    if (d == &live_p[0]) fx_keep(d);            /* (the dice leave the effects alone)*/
}

/* ---- the screen (obv_ui.h draws; this decides what and when) */
#include "obv_ui.h"

static void fmt_u(char *s, uint32_t v)          /* decimal, no leading zeros */
{
    char b[12];
    uint32_t i = 0, j = 0;
    do { b[i++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (i) s[j++] = b[--i];
    s[j] = 0;
}
static uint32_t slen(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }
static void scat(char *d, const char *s) { d += slen(d); while ((*d++ = *s++)) ; }

static void fmt_ms(char *s, uint32_t ms_x10)
{
    char t[4];
    if (ms_x10 < 1000u) { fmt_u(s, ms_x10 / 10u); scat(s, "."); fmt_u(t, ms_x10 % 10u); scat(s, t); scat(s, "ms"); }
    else if (ms_x10 < 10000u) { fmt_u(s, ms_x10 / 10u); scat(s, "ms"); }
    else { fmt_u(s, ms_x10 / 10000u); scat(s, "."); fmt_u(t, (ms_x10 / 1000u) % 10u); scat(s, t); scat(s, "s"); }
}

static void param_value(char *s, uint32_t p, uint32_t v)   /* <= 7 characters */
{
    char t[8];
    s[0] = 0;
    switch (PDEF[p].kind) {
    case K_BIP: if (v < 64u) { scat(s, "-"); fmt_u(t, 64u - v); } else { scat(s, v > 64u ? "+" : ""); fmt_u(t, v - 64u); } scat(s, t); break;
    case K_ONOFF: scat(s, v ? "ON" : "OFF"); break;
    case K_WAVE: scat(s, WAVE_NAME[v > 7u ? 7u : v]); break;
    case K_FTYPE: scat(s, FTYPE_NAME[v % NFTYPE]); break;
    case K_MODE: scat(s, MODE_NAME[v & 3u]); break;
    case K_LSHAPE: scat(s, LSHAPE_NAME[v % 6u]); break;
    case K_LPHASE: scat(s, LPHASE_NAME[v % 3u]); break;
    case K_TO: scat(s, TO_NAME[v % 3u]); break;
    case K_ARP: scat(s, ARP_NAME[v % NARPMODE]); break;
    case K_DIV: scat(s, DIV_NAME[v % NDIV]); break;
    case K_DDIV: scat(s, DDIV_NAME[v % NDDIV]); break;
    case K_MORPH:                               /* LP64 .. NOTCH .. HP63 */
        if (v == 64u) scat(s, "NOTCH");
        else { scat(s, v < 64u ? "LP " : "HP "); fmt_u(t, v < 64u ? 64u - v : v - 64u); scat(s, t); }
        break;
    case K_SEMI: if (v < 24u) { scat(s, "-"); fmt_u(t, 24u - v); } else { scat(s, v > 24u ? "+" : ""); fmt_u(t, v - 24u); } scat(s, t); break;
    case K_MS:
        if (p == P_GLIDE) { if (!v) scat(s, "OFF"); else { fmt_u(s, GLIDE_MS[v & 127u]); scat(s, "ms"); } }
        else fmt_ms(s, TIME_MS_X10[v & 127u]);
        break;
    case K_HZ: { uint32_t h = LFO_HZ_X100[v & 127u]; fmt_u(s, h / 100u); scat(s, "."); fmt_u(t, (h / 10u) % 10u); scat(s, t); scat(s, "Hz"); } break;
    case K_PCT: fmt_u(s, (v * 100u + 63u) / 127u); scat(s, "%"); break;
    case K_CUT: { uint32_t hz = CUT_HZ[(v + 8u) % 137u]; if (hz < 10000u) { fmt_u(s, hz); scat(s, "Hz"); } else { fmt_u(s, hz / 1000u); scat(s, "."); fmt_u(t, (hz / 100u) % 10u); scat(s, t); scat(s, "k"); } } break;
    case K_OCT: fmt_u(s, v); scat(s, " OCT"); break;
    default: fmt_u(s, v);
    }
}

static uint32_t cut_shown_t;                    /* the header shows the cutoff for a second after it moved */
static void draw_header(void)
{
    char tags[40];
    tags[0] = 0;
    ui_tags_red = ctl_cc7 < 10u || ctl_mix_lvl[0] < 10u || ctl_mix_lvl[1] < 10u || ((set.mix_mute | set.mix_solo) & 7u);   /* (rei01 0.6) muted by the SMK's faders, (2.0) a mute or a solo: say so */
    if (ui_tags_red) {
        uint32_t t;
        if (set.mix_solo & 7u) { scat(tags, "SOLO"); for (t = 0; t < 3u; t++) if (set.mix_solo >> t & 1u) { scat(tags, " "); scat(tags, TRK_N[t]); } }
        else if (set.mix_mute & 7u) { scat(tags, "MUTE"); for (t = 0; t < 3u; t++) if (set.mix_mute >> t & 1u) { scat(tags, " "); scat(tags, TRK_N[t]); } }
        else scat(tags, ctl_cc7 < 10u ? "VOL MIDI 0" : ctl_mix_lvl[0] < 10u ? "NIVEL ACIDO 0" : "NIVEL SINTE 0");
        ui_header(ed_prog(), ed_patch(0)->v + NPARAM, ed_edited(), tags, 1u);
        return;
    }
    if (cut_shown_t && fm1_ms + 1u - cut_shown_t < 1000u) {
        char v[12];
        param_value(v, P_CUTOFF, ed_patch(P_CUTOFF)->v[P_CUTOFF]);
        scat(tags, "CUTOFF ");
        scat(tags, v);
        ui_header(ed_prog(), ed_patch(0)->v + NPARAM, ed_edited(), tags, 1u);
        return;
    }
    {   /* short words; mode, filter, HOLD and PLAY always (at most 21 characters: MONO NOTCH HOLD PLAY); then,
         * as far as they fit, ARP, FX */
        static const char *const MODE_S[4] = {"POLY", "DUAL", "UNI", "MONO"};
        static const char *const FT_S[NFTYPE] = {"LP12", "HP12", "BP12", "NOTCH", "LP24", "SEM"};
        const uint8_t *pv = ed_patch(0)->v;     /* (the mode and filter of the sound the panel is on) */
        uint32_t arp = pv[P_ARP_MODE] != 0, fx = live.v[P_CHO_MIX] || live.v[P_DLY_MIX] || live.v[P_REV_MIX];
        uint32_t n = slen(MODE_S[pv[P_MODE] & 3u]) + 1u + slen(FT_S[pv[P_FTYPE] % NFTYPE])
                   + ((hold >> seq_trk & 1u) ? 5u : 0u) + (ctl_seq_run ? 5u : 0u);
        uint32_t room = ui_bat >= 0 ? 19u : 23u;   /* (the battery's cell is at the end of the line) */
        if (arp && n + 4u <= room) n += 4u; else arp = 0;
        if (fx && n + 3u <= room) n += 3u; else fx = 0;
        scat(tags, MODE_S[pv[P_MODE] & 3u]);
        scat(tags, " ");
        scat(tags, FT_S[pv[P_FTYPE] % NFTYPE]);
        if (arp) scat(tags, " ARP");
        if (fx) scat(tags, " FX");
        if (hold >> seq_trk & 1u) scat(tags, " HOLD");
        if (ctl_seq_run) scat(tags, " PLAY");   /* (rei01: the MIDI START of the SMK) */
    }
    ui_header(ed_prog(), ed_patch(0)->v + NPARAM, ed_edited(), tags, 1u);
}



/* the layers' knobs: FX the effects' mixes; GLO / SAVE have none */
static void layer_knob(knob_view_t *k, uint32_t i)
{
    static const int8_t FXP[4] = {P_CHO_MIX, P_DLY_MIX, P_REV_MIX, P_DLY_TIME};
    k->present = 0;
    if (layer == L_FX) {
        uint32_t p2 = (uint32_t)FXP[i];
        k->present = 1; k->label = PDEF[p2].name; k->v = live.v[p2]; k->max = PDEF[p2].max;   /* (the effects: A's) */
        param_value(k->value, p2, live.v[p2]);
    }
}

static uint32_t card_until;                     /* (rei01) the title card shows until then (0: none) */
static void draw_page(void)
{
    knob_view_t k[4];
    uint32_t i;
    const page_t *pg = &PAGE[page];
    {                                           /* (rei01) a new page: its name big for CARD_MS, then the page */
        static uint32_t card_pg = 0xFFFFFFFFu;
        if (!layer && page != card_pg) {
            uint32_t first = card_pg == 0xFFFFFFFFu;
            card_pg = page;
            if (!first && pg->title[0]) { ui_card(pg->title, 0); card_until = fm1_ms + CARD_MS; return; }
        }
    }
    for (i = 0; i < 4u; i++) {
        int32_t p = pg->p[i];
        k[i].present = 0;
        k[i].bip = 0;
        k[i].value[0] = 0;
        if (page == PG_MIXER && !layer) {      /* the mixer: A-D, the row LEVEL / PAN / SEND (F1 again: the next row) */
            static const char *const MM[4] = {"VOLUME", "FILTER", "DRIVE", "COMP"};
            uint32_t t = i;
            k[i].label = mix_row == 6u ? MM[t] : TRK_N[t];
            k[i].present = mix_row >= 6u || t < (mix_row ? 2u : 3u);   /* (rei01 2.0) LEVEL: ACIDO SINTE BOMBO; PAN and sends: the two synths */
            if (mix_row == 7u) {                /* (rei01 0.7) MASTER 2: OTT's DEPTH, the rest empty */
                k[i].present = t == 0u;
                if (t == 0u) { k[i].label = "OTT"; fmt_u(k[i].value, ((uint32_t)kick_live.ott * 100u + 63u) / 127u); scat(k[i].value, "%"); k[i].v = kick_live.ott; k[i].max = 127; }
            }
            else if (mix_row == 6u) {                /* (VIBE) MASTER */
                if (t == 0u) { fmt_u(k[i].value, set.m_vol); k[i].v = set.m_vol; k[i].max = 127; }
                else if (t == 1u) { int32_t d = (int32_t)set.m_dj - 64;
                    if (d > -2 && d < 2) scat(k[i].value, "OFF"); else { scat(k[i].value, d < 0 ? "LP " : "HP "); fmt_u(k[i].value + 3, (uint32_t)(d < 0 ? -d : d)); }
                    k[i].v = set.m_dj; k[i].max = 128; k[i].bip = 1; }
                else { uint32_t v = t == 2u ? set.m_drive : set.m_comp; fmt_u(k[i].value, (v * 100u + 63u) / 127u); scat(k[i].value, "%"); k[i].v = v; k[i].max = 127; }
            }
            else if (mix_row == 0u) { fmt_u(k[i].value, set.mix_lvl[t]); k[i].v = set.mix_lvl[t]; k[i].max = 127; }
            else if (mix_row == 1u) {
                int32_t pn = set.mix_pan[t];
                if (!pn) scat(k[i].value, "C"); else { scat(k[i].value, pn < 0 ? "L" : "R"); fmt_u(k[i].value + 1, (uint32_t)(pn < 0 ? -pn : pn)); }
                k[i].v = pn + 64; k[i].max = 128; k[i].bip = 1;
            } else { const uint8_t *sv = mix_row == 2u ? set.mix_cho : mix_row == 3u ? set.mix_dly : mix_row == 5u ? set.mix_drv : set.mix_rev;
                     fmt_u(k[i].value, ((uint32_t)sv[t] * 100u + 63u) / 127u); scat(k[i].value, "%"); k[i].v = sv[t]; k[i].max = 127; }
        } else if ((page == PG_KICK || page == PG_KICK2) && !layer) {   /* (rei01) el BOMBO */
            uint32_t kp = (page == PG_KICK2 ? 4u : 0u) + i;
            if (kp < NKB) {
                uint32_t v = kick_live.v[kp];
                k[i].label = KICK_LABEL[kp];
                k[i].present = 1; k[i].v = v; k[i].max = 127;
                if (kp == KB_TONO) {            /* semitonos, con un decimal */
                    int32_t d = ((int32_t)v - 64) * 24 * 10 / 256;
                    if (!d) scat(k[i].value, "0"); else { scat(k[i].value, d < 0 ? "-" : "+"); fmt_u(k[i].value + 1, (uint32_t)(d < 0 ? -d : d) / 10u); scat(k[i].value, "."); fmt_u(k[i].value + slen(k[i].value), (uint32_t)(d < 0 ? -d : d) % 10u); }
                    k[i].bip = 1;
                } else fmt_u(k[i].value, v);
            } else if (kp == NKB) {             /* (rei01 0.7) BOMBO 2's fourth: DUCK */
                k[i].label = "DUCK"; k[i].present = 1; k[i].v = kick_live.duck; k[i].max = 127; fmt_u(k[i].value, kick_live.duck);
            }
        } else if ((page == PG_ACID || page == PG_ACID2) && !layer) {   /* (rei01 0.4) the acid */
            uint32_t ap = (page == PG_ACID2 ? 4u : 0u) + i, v = acid_live.v[ap];
            k[i].label = ACID_LABEL[ap];
            k[i].present = 1; k[i].v = v; k[i].max = 127;
            if (ap == AB_WAVE) scat(k[i].value, v >= 64u ? "CUADRADA" : "SIERRA"); else fmt_u(k[i].value, v);
        } else if (page == PG_DRIVE && !layer) {   /* (VIBE) the drive send's effect */
            static const char *const DL[4] = {"TYPE", "DRIVE", "TONE", "MIX"};
            k[i].label = DL[i];
            k[i].present = 1;
            if (i == 0) { scat(k[i].value, DV_NAME[set.dv_type % NDV]); k[i].v = set.dv_type % NDV; k[i].max = NDV - 1; }
            else { uint32_t v = i == 1 ? set.dv_amt : i == 2 ? set.dv_tone : set.dv_mix; fmt_u(k[i].value, v); k[i].v = v; k[i].max = 127; }
        } else if (page == PG_GLOBAL && !layer ) {
            static const char *const GL[4] = {"TEMPO", "", "MIDI CH", "TUNE"};   /* (rei01 0.3: no CLICK) */
            k[i].label = GL[i];
            k[i].present = i != 1u;
            if (i == 0) { fmt_u(k[i].value, set.tempo); k[i].v = set.tempo - 40; k[i].max = 200; }
            else if (i == 2) { if (set.midi_ch) fmt_u(k[i].value, set.midi_ch); else scat(k[i].value, "OMNI"); k[i].v = set.midi_ch; k[i].max = 16; }
            else { scat(k[i].value, set.tune < 0 ? "-" : "+"); fmt_u(k[i].value + 1, (uint32_t)(set.tune < 0 ? -set.tune : set.tune)); scat(k[i].value, "c"); k[i].v = set.tune + 50; k[i].max = 100; k[i].bip = 1; }
        } else if (page == PG_SCALE && !layer ) {   /* (3.6) KEY, SCALE, CHORD, TUNING: obv_scale.h */
            k[i].label = SCP_LABEL[i];
            k[i].present = 1;
            if (i == 0) { scat(k[i].value, SC_NOTE[set.sc_key % 12u]); k[i].v = set.sc_key % 12u; k[i].max = 11; }
            else if (i == 1) { scat(k[i].value, SC_NAME[set.sc_scale % NSCALE]); k[i].v = set.sc_scale % NSCALE; k[i].max = NSCALE - 1; }
            else if (i == 2) { scat(k[i].value, CH_NAME[set.sc_chord % NCHORD]); k[i].v = set.sc_chord % NCHORD; k[i].max = NCHORD - 1; }
            else { scat(k[i].value, TU_NAME[set.sc_tun % NTUNING]); k[i].v = set.sc_tun % NTUNING; k[i].max = NTUNING - 1; }
        } else if (page == PG_SETUP && !layer ) {   /* (3.7) SYNC, CLOCK OUT, WHEEL, LIGHTS */
            static const char *const SL[4] = {"SYNC", "", "WHEEL", "LIGHTS"};   /* (rei01 0.3: no CLK OUT) */
            k[i].label = SL[i];
            k[i].present = i != 1u;
            if (i == 0) { scat(k[i].value, SYNC_TAG[set.sync_int % NSYNC] + 1); k[i].v = set.sync_int % NSYNC; k[i].max = NSYNC - 1; }
            else if (i == 2) { scat(k[i].value, WHEEL_NAME[set.wheel % NWHEEL]); k[i].v = set.wheel % NWHEEL; k[i].max = NWHEEL - 1; }
            else { scat(k[i].value, LIGHTS_NAME[set.lights % NLIGHTS]); k[i].v = set.lights % NLIGHTS; k[i].max = NLIGHTS - 1; }
        } else if (layer) {
            layer_knob(&k[i], i);
        } else if (p >= 0) {
            k[i].label = PDEF[p].name;
            k[i].v = ed_patch((uint32_t)p)->v[p];
            k[i].max = PDEF[p].max;
            k[i].bip = PDEF[p].kind == K_BIP || PDEF[p].kind == K_SEMI || PDEF[p].kind == K_MORPH;
            k[i].present = 1;
            param_value(k[i].value, (uint32_t)p, (uint32_t)ed_patch((uint32_t)p)->v[p]);
        }
    }
    {
        const char *t = pg->title;
        if (page == PG_MIXER && !layer) t = mix_row == 0u ? "EN VIVO" : mix_row == 1u ? "EN VIVO  PAN" : mix_row == 2u ? "SEND  CHORUS" : mix_row == 3u ? "SEND  DELAY" : mix_row == 4u ? "SEND  REVERB" : mix_row == 5u ? "SEND  DRIVE" : mix_row == 6u ? "MASTER" : "MASTER 2";
        else if (layer == L_GLO) t = "GLO: MUTE SOLO TAP";
        else if (layer == L_SAVE) t = "SAVE: DICE";
        else if (layer == L_FX) t = "FX MIX";
        {
            static char cpu[24];                /* the GLOBAL page: the render time of an audio half (budget 5805 us), SYNC */
            cpu[0] = 0; fmt_u(cpu, cpu_m.peak);   /* the slowest half of the last 2 s; "!N": N halves too late (crackles), 9 = 9+ */
            if (cpu_m.over) { scat(cpu, "!"); fmt_u(cpu + slen(cpu), cpu_m.over > 9u ? 9u : cpu_m.over); } else scat(cpu, "us");
            scat(cpu, set.sync_int % NSYNC == 1u ? " INT" : ctl_ext_quarter ? " CLK" : SYNC_TAG[set.sync_int % NSYNC]);
            static char sct[24];                /* (3.6) the SCALE page: the key and the scale */
            scale_title(sct);
            ui_page(t, k, page == PG_GLOBAL && !layer ? cpu : page == PG_OUTPUT && !layer ? LK_NAME[set.link % 3u] : page == PG_SCALE && !layer ? sct : page == PG_SETUP && !layer ? setup_title() : (page == PG_KICK || page == PG_KICK2) && !layer ? KICK_PRE_NAME[kick_live.preset % NKPRE] : (page == PG_ACID || page == PG_ACID2) && !layer ? (acid_live.on ? ACID_PRE_NAME[acid_live.preset % NAPRE] : "OFF: SELECT") : 0);
        }
    }
}

/* the hint lines under the strip while a layer is held: what the keys do (a toast after an action) */
static uint32_t hints_key = 0xFFFFFFFFu;
static void draw_hints(void)
{
    uint32_t key;
    int toasting = toast && fm1_ms - toast_t < 1500u;
    key = toasting ? 100u + ((toast_t / 7u) & 0xFFu) : 400u + layer;
    if (key == hints_key) return;
    hints_key = key;
    if (toasting) ui_hints(toast, "", C_AMBER);
    else if (layer == L_GLO) ui_hints("5-8: MUTE A-D  9-12: SOLO", "G5: TAP TEMPO  " NM_HOME ": LOCK", C_AMBER);
    else if (layer == L_SAVE) ui_hints(NM_SAVE " TAPPED: MEMORY", "+ " NM_SELBTN " PRESSED: NEW SOUND", C_AMBER);
    else ui_hints("KNOBS: CHORUS DELAY REVERB", "AND THE DELAY'S TIME", C_AMBER);
}

static void draw_tags(void) { draw_header(); }
static void draw_scope(void) { ui_scope(scope, SCOPE_N); }
static void draw_leds(void)                     /* (32 voices: eight lights, each the loudest of its card in all four groups) */
{
    static int32_t l8[NCARD];
    uint32_t v;
    for (v = 0; v < NCARD; v++) l8[v] = 0;
    for (v = 0; v < NV; v++) if (ui_vlevel[v] > l8[v % NCARD]) l8[v % NCARD] = ui_vlevel[v];
    ui_leds(l8, NCARD);
}

/* the mixer's mute and solo (GLO held: white keys 1-4 / 5-8; VIBE: the pads' third and second rows) */
static void mix_mute(uint32_t t)
{
    static char msg[16];
    t %= NTRK;
    set.mix_mute ^= (uint8_t)(1u << t);
    mix_apply(); set_dirty = 1; set_t = fm1_ms;
    msg[0] = 0; scat(msg, TRK_N[t]); scat(msg, set.mix_mute >> t & 1u ? " MUTE" : " ON");
    say(msg);
}
static void mix_solo(uint32_t t)
{
    static char msg[20];
    t %= NTRK;
    set.mix_solo ^= (uint8_t)(1u << t);
    mix_apply(); set_dirty = 1; set_t = fm1_ms;
    msg[0] = 0; scat(msg, set.mix_solo >> t & 1u ? "SOLO " : "SOLO OFF "); scat(msg, TRK_N[t]);
    say(msg);
}

/* GLO held, the tracks' layer (VIBE's pads): white keys 1-4 start / stop tracks A-D on the bar (REC lit: that track
 * records), 5-8 mute them, 9-12 solo them, the last (G5) taps the tempo */
static void glo_key(uint32_t k)                 /* GLO held: white keys 5-8 mute A-D, 9-12 solo them, the last (G5) taps the tempo */
{
    static char msg[16];
    int32_t s2 = KEY_STEP[k];
    if (s2 >= 4 && s2 < 7) mix_mute((uint32_t)(s2 - 4));   /* (rei01 2.0) 5-7: ACIDO SINTE BOMBO */
    else if (s2 >= 8 && s2 < 11) mix_solo((uint32_t)(s2 - 8));
    else if (s2 == 15) {                        /* tap tempo: the mean of the last taps */
        tap_t[2] = tap_t[1]; tap_t[1] = tap_t[0]; tap_t[0] = fm1_ms;
        if (tap_t[1] && tap_t[0] - tap_t[1] < 2000u) {
            uint32_t span = tap_t[2] && tap_t[1] - tap_t[2] < 2000u ? (tap_t[0] - tap_t[2]) / 2u : tap_t[0] - tap_t[1];
            if (span) { set.tempo = (uint8_t)clampi((int32_t)(60000u / span), 40, 240); ctl_tempo = set.tempo; set_dirty = 1; set_t = fm1_ms; }
            msg[0] = 0; scat(msg, "TEMPO "); fmt_u(msg + slen(msg), set.tempo);
            say(msg);
        } else say("TAP AGAIN");
    }
}

/* ---- (rei01 0.3) MEMORY, a page of its own (SAVE tapped): the 8 memories, what SAVE does there */
static void mem_save_to(uint32_t n)             /* the working copy into memory n (n's from now on); written when quiet */
{
    static char msg[32];
    n %= NMEM;
    if (pend_slot && pend_slot != n + 1u) { say("ONE MOMENT: A SAVE WAITS"); return; }
    snd_capture(&psnd[n]);
    mem_used |= 1u << n;
    pend_slot = n + 1u;
    set.pat = (uint8_t)n; slot_sel = n;
    set_dirty = 1; set_t = fm1_ms;
    msg[0] = 0; scat(msg, "SAVED IN "); fmt_u(msg + slen(msg), n + 1u);
    if (!engine_quiet()) scat(msg, ": WRITES IN THE QUIET");
    say(msg);
}
static int mem_ask(uint32_t need, const char *q)   /* the second press within 3 s goes; the first one asks */
{
    if (!need || (mem_arm == mem_act + 1u && fm1_ms - mem_arm_t < 3000u)) { mem_arm = 0; return 1; }
    mem_arm = mem_act + 1u; mem_arm_t = fm1_ms;
    say(q);
    return 0;
}
static void mem_do(void)
{
    static char msg[28];
    uint32_t n = slot_sel % NMEM, used = mem_used >> n & 1u;
    msg[0] = 0;
    switch (mem_act) {
    case MA_SAVE:
        scat(msg, "OVERWRITE "); fmt_u(msg + slen(msg), n + 1u); scat(msg, "? " NM_SAVE " AGAIN");
        if (mem_ask(n != set.pat && used, msg)) mem_save_to(n);
        break;
    case MA_LOAD:
        if (!used) { say("EMPTY: NOTHING TO LOAD"); break; }
        if (!mem_ask(work_dirty(), n == set.pat ? "BACK TO THE SAVED? " NM_SAVE " AGAIN" : "NOT SAVED! " NM_SAVE " AGAIN: LOAD")) break;
        snd_apply(&psnd[n]);
        set.pat = (uint8_t)n;
        scat(msg, "MEMORY "); fmt_u(msg + slen(msg), n + 1u); scat(msg, " LOADED");
        say(msg);
        break;
    case MA_COPY:
        if (n == set.pat) snd_capture(&clip_snd);   /* (this one: as it is now, changes and all) */
        else if (!used) { say("EMPTY: NOTHING TO COPY"); break; }
        else clip_snd = psnd[n];
        clip_ok = 1;
        scat(msg, "COPIED "); fmt_u(msg + slen(msg), n + 1u); scat(msg, ": PASTE IT");
        say(msg);
        break;
    case MA_PASTE:
        if (!clip_ok) { say("COPY ONE FIRST"); break; }
        if (!mem_ask(work_dirty(), "REPLACES THE CHANGES? " NM_SAVE " AGAIN")) break;
        snd_apply(&clip_snd);
        say("PASTED: SAVE KEEPS IT");
        break;
    case MA_INIT:
        if (!mem_ask(1, "ALL NEW? " NM_SAVE " AGAIN")) break;
        { static psnd_t s; snd_init(&s); snd_apply(&s); }
        say("NEW: SAVE KEEPS IT");
        break;
    default: {                                  /* SOUND: the track's sound into a program (the 99 of the PRESETS) */
        uint32_t p = prog_sel % NPROG, t = seq_trk % NTRK, u;
        patch_t sp = live_p[t];
        scat(msg, "REPLACE PROGRAM "); fmt_u(msg + slen(msg), p + 1u); scat(msg, "?");
        if (!mem_ask(p != trk_prog[t], msg)) break;
        prog_put(p, &sp);
        trk_prog[t] = p; trk_edited[t] = 0; set.tprog[t] = (uint8_t)p; if (!t) set.prog = (uint8_t)p;
        set_dirty = 1;
        for (u = 0; u < NTRK; u++)              /* (another track on the same program, unchanged: it hears it too) */
            if (u != t && trk_prog[u] == p && !trk_edited[u]) { live_p[u] = sp; if (!u) fx_keep(&live_p[0]); }
        msg[0] = 0; scat(msg, "SOUND IN PROGRAM "); fmt_u(msg + slen(msg), p + 1u);
        say(msg);
    }
    }
}
/* (3.7, #11) SOUND: the sound's name, a letter at a time (KNOB 3 the place 1-10, KNOB 4 its letter); it goes into the
 * program with the sound */
static const char NAME_CH[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-+.";
static uint32_t name_pos;
static void name_turn(uint32_t letter, int32_t sg)
{
    uint32_t t = seq_trk % NTRK, i, n = sizeof NAME_CH - 1u;
    uint8_t *c = &live_p[t].v[NPARAM + name_pos % PATCH_NAME];
    mem_arm = 0; toast = 0;                     /* (the name shows in the line a message would cover) */
    if (!letter) { name_pos = (uint32_t)clampi((int32_t)(name_pos % PATCH_NAME) + sg, 0, PATCH_NAME - 1); return; }
    for (i = 0; i < n && NAME_CH[i] != (char)*c; i++) ;
    if (i == n) i = 0;                          /* (a sign not in the list, or the name's end: from the blank) */
    *c = (uint8_t)NAME_CH[(i + n + (uint32_t)sg) % n];
    for (i = 0; i < name_pos % PATCH_NAME; i++) if (!live_p[t].v[NPARAM + i]) live_p[t].v[NPARAM + i] = ' ';   /* (no gap of 0s before it) */
    trk_edited[t] = 1;
}
static void mem_open(void)                      /* SAVE tapped: MEMORY, on the memory loaded, SAVE chosen */
{
    slot_sel = set.pat; mem_act = MA_SAVE; mem_arm = 0;
    prog_sel = ed_prog();
}
static void mem_turn(int32_t e, uint32_t what)  /* 0: the memory (SOUND: the program), 1: the action; a question is off */
{
    int32_t sg = e > 0 ? 1 : -1;
    mem_arm = 0;
    if (what) mem_act = (uint32_t)clampi((int32_t)mem_act + sg, 0, NMA - 1);
    else if (mem_act == MA_SOUND) prog_sel = (uint32_t)(((int32_t)(prog_sel % NPROG) + e + (int32_t)NPROG * 4) % (int32_t)NPROG);
    else slot_sel = (uint32_t)clampi((int32_t)slot_sel + sg, 0, NMEM - 1);
}
static void mem_knob_turn(uint32_t knob, int32_t e)   /* KNOB 1 the memory, 2 the action, (SOUND) 3 the name's place, 4 its letter */
{
    int32_t sg = e > 0 ? 1 : -1;
    if (knob == 0) mem_turn(e, 0);
    else if (knob == 1u) mem_turn(e, 1);
    else if (mem_act == MA_SOUND) name_turn(knob == 3u, sg);
}

/* MEMORY on the screen: the top line, the eight memories as tiles, the message and the actions, the four knobs */
static void draw_mem_top(void)
{
    static char mid[16], right[20];
    mid[0] = right[0] = 0;
    scat(mid, "MEM "); fmt_u(mid + slen(mid), set.pat + 1u);
    if (work_dirty()) scat(mid, "*");
    fmt_u(right, ctl_ext_quarter ? 60u * FS / ctl_ext_quarter : set.tempo);
    scat(right, ctl_seq_run ? " PLAY" : " STOP");
    ui_trk = seq_trk;
    ui_seq_top(seq_trk, "MEMORY", mid, right, ctl_seq_run ? C_AMBER : C_DIMT, ~ctl_mix_off & ((1u << NTRK) - 1u));
}
static void draw_mem_slots(void)
{
    static char txt[NMEM][16], l1[48], l3[40];
    const char *p[NMEM];
    uint32_t i, dirty = work_dirty(), asking = mem_arm && fm1_ms - mem_arm_t < 3000u;
    uint16_t c = C_AMBER;
    if (mem_act == MA_SOUND) {                  /* the programs, eight at a time: where the track's sound goes */
        uint32_t base = prog_sel % NPROG / 8u * 8u, t = seq_trk % NTRK, now = 8u;
        for (i = 0; i < 8u; i++) {
            patch_t q;
            txt[i][0] = 0;
            if (base + i < NPROG) { prog_get(base + i, &q); memcpy(txt[i], q.v + NPARAM, PATCH_NAME); txt[i][PATCH_NAME] = 0; }
            p[i] = txt[i];
            if (base + i == trk_prog[t]) now = i;
        }
        ui_seq_slots(p, base + 8u <= NPROG ? 0xFFu : (1u << (NPROG - base)) - 1u, prog_sel % NPROG - base, now, trk_edited[t], base);
    } else {
        for (i = 0; i < NMEM; i++) {            /* a used memory: track A's sound's name (what it is, at a glance) */
            txt[i][0] = 0;
            if (mem_used >> i & 1u) { memcpy(txt[i], psnd[i].p[0].v + NPARAM, PATCH_NAME); txt[i][PATCH_NAME] = 0; }
            else scat(txt[i], i == set.pat ? "NEW" : "EMPTY");
            p[i] = txt[i];
        }
        ui_slots_hex = 1;
        ui_seq_slots(p, mem_used, slot_sel, set.pat, dirty, 0);
        ui_slots_hex = 0;
    }
    l1[0] = l3[0] = 0;
    if (toast && fm1_ms - toast_t < 3000u) scat(l1, toast);
    else if (mem_act == MA_SOUND) {
        char l[2] = {"ABCD"[seq_trk % NTRK], 0};
        uint32_t k, n0;
        scat(l1, l); scat(l1, ": "); n0 = slen(l1);
        for (k = 0; k < PATCH_NAME; k++) { uint32_t ch = live_p[seq_trk % NTRK].v[NPARAM + k]; l1[n0 + k] = ch > ' ' ? (char)ch : k == name_pos % PATCH_NAME ? '_' : ' '; }
        l1[n0 + PATCH_NAME] = 0;
        scat(l1, " INTO PROGRAM "); fmt_u(l1 + slen(l1), prog_sel % NPROG + 1u);
        c = C_CREAM;
    } else {
        scat(l1, "LOADED: "); fmt_u(l1 + slen(l1), set.pat + 1u); scat(l1, dirty ? "  * NOT SAVED" : "  SAVED");
        if (pend_slot) scat(l1, "  WRITING");
        if (clip_ok) scat(l1, "  CLIP");
        c = dirty ? C_RED : C_CREAM;
    }
    scat(l3, mem_act == MA_SOUND ? NM_K1 " PROG  " NM_K2 " ACTION  " NM_SAVE ": DO" : NM_K1 " MEMORY  " NM_K2 " ACTION  " NM_SAVE ": DO");
    ui_mem_lines(l1, c, MA_NAME, NMA, mem_act, asking, l3);
}
static void draw_mem_knobs(void)
{
    static const char *const L[4] = {"MEMORY", "ACTION", "", ""};
    knob_view_t k[4];
    uint32_t i;
    for (i = 0; i < 4u; i++) {
        char *v = k[i].value;
        v[0] = 0; k[i].bip = 0; k[i].v = 0; k[i].max = 0;
        k[i].label = L[i]; k[i].present = L[i][0] != 0;
        if (layer) { layer_knob(&k[i], i); continue; }
        if (i == 0) {
            if (mem_act == MA_SOUND) { k[i].label = "PROGRAM"; fmt_u(v, prog_sel % NPROG + 1u); k[i].v = (int32_t)(prog_sel % NPROG); k[i].max = NPROG - 1; }
            else { fmt_u(v, slot_sel % NMEM + 1u); k[i].v = (int32_t)(slot_sel % NMEM); k[i].max = NMEM - 1; }
        } else if (i == 1) { scat(v, MA_NAME[mem_act % NMA]); k[i].v = (int32_t)mem_act; k[i].max = NMA - 1; }
        else if (mem_act == MA_SOUND) {         /* (3.7) the name: the place, its letter */
            uint32_t ch = live_p[seq_trk % NTRK].v[NPARAM + name_pos % PATCH_NAME];
            k[i].present = 1; k[i].label = i == 2u ? "CHAR" : "LETTER";
            if (i == 2u) { fmt_u(v, name_pos % PATCH_NAME + 1u); k[i].v = (int32_t)(name_pos % PATCH_NAME); k[i].max = PATCH_NAME - 1; }
            else { v[0] = ch > ' ' ? (char)ch : '_'; v[1] = 0; }
        }
    }
    ui_trk = seq_trk;
    ui_seq_knobs(k);
}

/* ---- the main loop */
#define KEY0 53u                               /* key 0 = F3 */
/* the keys and MIDI in: read by the main loop, and while the screen is drawn (app_idle, notes only), so the notes
 * of a chord or among a stream of CCs are not held up by a redraw (a knob page is ~30 ms on the SPI alone) */
static uint32_t dirty_hdr = 1, dirty_page = 1, dirty_tags = 1, dirty_steps = 1;   /* (dirty_steps: MEMORY's tiles, the MIXER's strip) */
static uint32_t keys_prev, idle_ok;
static volatile uint32_t clk_n, clk_t0, clk_last, ext_clk;   /* (midi_rt, in TIMER5)*/
static uint8_t held_key[27], key_step[27], held_part[27];   /* held_part: the track the key's note began on */

/* a note from the keys or MIDI on the chosen track (or one of its chord's, obv_scale.h) */
static void note_in1(uint32_t on, uint32_t note, uint32_t vel, uint32_t part)
{
    play_note(on, note & 127u, vel, part);
}

static uint32_t cycle_page(uint32_t first, uint32_t count)   /* a button steps through its pages */
{
    if (page >= first && page < first + count) return first + (page - first + 1u) % count;
    return first;
}

static void keys_in(uint32_t notes_only)
{
    uint32_t keys = fm1_in.notes, down = keys & ~keys_prev, up = keys_prev & ~keys, base = (uint32_t)(KEY0 + 12 * set.oct), k;
    for (k = 0; k < 27u; k++) {             /* the keys: notes, or (GLO held) mute / solo / tap tempo */
        if (down >> k & 1u) {
            uint32_t ks = layer == L_GLO ? 3u : 0u;
            if (notes_only && ks) continue;     /* not a note: the main loop's (its bit stays new) */
            keys_prev |= 1u << k;
            held_key[k] = (uint8_t)(base + k);
            key_step[k] = (uint8_t)ks;
            if (ks) { glo_key(k); layer_used = 1; dirty_page = dirty_hdr = 1; continue; }
            midi_send(0x90u | MIDI_OUT_CH, held_key[k], KEY_VEL(k));
            held_part[k] = (uint8_t)(seq_trk % NTRK);
            note_in(1, held_key[k], KEY_VEL(k), held_part[k]);
        }
        if (up >> k & 1u) {
            if (notes_only && key_step[k]) continue;
            keys_prev &= ~(1u << k);
            if (key_step[k]) continue;
            midi_send(0x80u | MIDI_OUT_CH, held_key[k], 0);
            note_in(0, held_key[k], 0, held_part[k]);
        }
    }
}

/* MIDI clock and transport, taken where they arrive (the USB / TRS poll in TIMER5, never inside a render): the
 * quarters are measured in rendered frames, so a reading put off by the main loop (a page drawn, ~30-100 ms) moved
 * the beats and the master's phase with it: a page change lost the sync (issue: "browsing through pages") */
static void midi_rt(uint32_t st)
{
    uint32_t trs = st >> 8, m = set.sync_int % NSYNC;   /* (+0x100: from the TRS jack, midi_uart.c) */
    st &= 0xFFu;
    if (m == 1u || (m == 2u && trs) || (m == 3u && !trs)) return;   /* SYNC INTERNAL; USB / TRS: only that one leads */
    if (st == 0xF8u) {                      /* clock: 24 per quarter. The tempo from 4 quarters (96 clocks) in rendered
                                             * frames, rounded to 48 as our own (quarter_len); taken only when it moves
                                             * by more than 0.3 %: the clock's jitter must not wobble the steps */
        if (ctl_ext_lock && ext_clk++ % 24u == 0u) ctl_ext_beats++;   /* (a master's quarter: the phase lock, obv_transport.h) */
        if (!clk_n || fm1_ms - clk_last > 250u) { clk_n = 0; clk_t0 = eng_t; }
        clk_last = fm1_ms;
        if (++clk_n == 25u && !ctl_ext_quarter) {   /* (no tempo yet: one quarter's guess, so a master that starts
                                             * its clock with PLAY leads from the second beat, not the fifth) */
            uint32_t q = (eng_t - clk_t0 + 24u) / 48u * 48u;
            if (q > FS / 5u && q < FS * 8u / 5u) ctl_ext_quarter = q;
        }
        if (clk_n == 97u) {
            uint32_t q = ((eng_t - clk_t0) / 4u + 24u) / 48u * 48u, d;
            if (q > FS / 5u && q < FS * 8u / 5u) {
                d = q > ctl_ext_quarter ? q - ctl_ext_quarter : ctl_ext_quarter - q;
                if (!ctl_ext_quarter || d * 1000u > 3u * q) ctl_ext_quarter = q;
            }
            clk_n = 1; clk_t0 = eng_t;
        }
    } else if (st == 0xFAu || st == 0xFBu) {   /* start / continue: the arp from the top (the transport: obv_transport.h) */
        ctl_arp_restart = 1; clk_n = 0;
        ctl_ext_lock = 1; ext_clk = 0;      /* (the next clock is the master's downbeat) */
        ctl_seq_restart = 1; ctl_seq_run = 1;
    } else if (st == 0xFCu) { ctl_seq_run = 0; ctl_ext_lock = 0; }
}

static uint8_t midi_back[4];                    /* a message left for the main loop (app_idle met a program change) */
static uint8_t midi_part[16][128];              /* a MIDI note's track by channel and note, from its note on (OMNI: the same
                                                 * note on two channels can sound on two tracks) */
static void midi_in(uint32_t notes_only)
{
    uint8_t st, d1, d2;
    for (;;) {
        uint32_t ch, kind;
        if (midi_back[3]) { st = midi_back[0]; d1 = midi_back[1]; d2 = midi_back[2]; midi_back[3] = 0; }
        else if (!midi_get(&st, &d1, &d2)) break;
        if (notes_only && (st & 0xF0u) == 0xC0u) {   /* a program change loads a sound: not in the middle of a draw */
            midi_back[0] = st; midi_back[1] = d1; midi_back[2] = d2; midi_back[3] = 1;
            break;
        }
        ch = (st & 15u) + 1u; kind = st & 0xF0u;
        if (set.sync_int % NSYNC == 1u && (st == 0xF8u || st == 0xFAu || st == 0xFBu || st == 0xFCu)) continue;   /* (SYNC INTERNAL) */
        if (st == 0xF8u) continue;          /* (counted as it came in: midi_rt) */
        if (st == 0xFAu || st == 0xFBu || st == 0xFCu) { dirty_tags = dirty_steps = 1; continue; }   /* (taken in midi_rt) */
        if (st >= 0xF0u) continue;
        if (ch == KICK_CH) {                    /* (rei01) el BOMBO: la nota da la altura, CC 7 su volumen, 120/123 todo */
            if (kind == 0x90u && d2) { kick_hit(d1, d2); last_note[2] = d1; }
            else if (kind == 0xB0u && d1 == 7u) ctl_kick_vol = d2;
            else if (kind == 0xC0u) { kick_preset(&kick_live, d1); kick_apply(); dirty_page = 1; }   /* el bombo de fábrica 1-8 */
            else if (kind == 0xB0u && (d1 == 120u || d1 == 123u)) { ctl_panic = 1; ctl_cut |= d1 == 120u; }
            continue;
        }
        if (set.midi_ch && ch == set.midi_ch + 1u) {   /* (rei01 2.0) the next channel: the SINTE (B); C and D are gone */
            uint32_t t = ch - set.midi_ch;
            if (kind == 0x90u && d2) { note_event_p(t, 1, d1, d2); last_note[1] = d1; }
            else if (kind == 0x80u || kind == 0x90u) note_event_p(t, 0, d1, 0);
            else if (kind == 0xC0u && d1 < NPRE_SYN) { trk_load(t, d1); dirty_hdr = dirty_page = dirty_tags = dirty_steps = 1; }
            else if (kind == 0xB0u && d1 == 11u) { ctl_mix_lvl[t] = d2; dirty_hdr = 1; }   /* (rei01 0.5) the SMK's FADER BANK C: the track's level, live */
            else if (kind == 0xB0u && cc_map[d1]) {
                uint32_t p = d1 == 1u ? WHEEL_P[set.wheel % NWHEEL] : cc_map[d1] - 1u;
                if (!is_a_only(p)) set_param_in(&live_p[t], p, PDEF[p].max == 127 ? (int32_t)d2 : ((int32_t)d2 * PDEF[p].max + 63) / 127);
                dirty_page = dirty_hdr = 1;
            }
            continue;
        }
        if (set.midi_ch && ch != set.midi_ch) continue;
        if (kind == 0x90u && d2) {
            midi_part[ch - 1u][d1 & 127u] = (uint8_t)(set.midi_ch ? 0u : seq_trk % 2u);
            last_note[midi_part[ch - 1u][d1 & 127u]] = d1;
            note_in(1, d1, d2, midi_part[ch - 1u][d1 & 127u]);
        }
        else if (kind == 0x80u || kind == 0x90u) {
            note_in(0, d1, 0, midi_part[ch - 1u][d1 & 127u]);
        }
        else if (kind == 0xE0u) ctl_bend = (int32_t)(d1 | d2 << 7) - 8192;
        else if (kind == 0xC0u && d1 < NPRE_SYN) { trk_load(1u, d1); dirty_hdr = dirty_page = dirty_tags = dirty_steps = 1; }
        else if (kind == 0xB0u) {
            if (d1 == 7u) { ctl_cc7 = d2; dirty_hdr = 1; }
            else if (d1 == 11u) { ctl_mix_lvl[0] = d2; dirty_hdr = 1; }   /* (rei01 0.5) shortcut: not saved, a memory or the mixer page sets it back */
            else if (d1 == 64u) ctl_sustain = d2 >= 64u;
            else if (d1 == 15u) { ctl_m_dj = d2; dirty_hdr = 1; }   /* (rei01 1.1) the SMK's pitch wheel: the MASTER DJ filter, live (64 = off), not saved */
            else if (d1 == 120u || d1 == 123u) { ctl_panic = 1; ctl_cut |= d1 == 120u; chord_clear(); }   /* (rei01 0.2) 120 = seco */
            else if (acid_live.on && (d1 == 74u || d1 == 71u || d1 == 73u || d1 == 72u)) {   /* (rei01 0.4) the SMK's faders 1-4: the acid's */
                uint32_t ap = d1 == 74u ? AB_CUT : d1 == 71u ? AB_RESO : d1 == 73u ? AB_ENV : AB_DEC;
                acid_live.v[ap] = d2; acid_apply(); dirty_page = 1;
            }
            else if (cc_map[d1]) {
                uint32_t p = d1 == 1u ? WHEEL_P[set.wheel % NWHEEL] : cc_map[d1] - 1u;   /* (3.7: the wheel's destination) */
                set_param(p, PDEF[p].max == 127 ? (int32_t)d2 : ((int32_t)d2 * PDEF[p].max + 63) / 127);
                if (p == P_CUTOFF) cut_shown_t = fm1_ms + 1u;
                dirty_page = dirty_hdr = 1;
                if (p == P_MODE || p == P_FTYPE || p == P_ARP_MODE) dirty_tags = 1;
            }
        }
    }
}

static void app_idle(void)                      /* lcd.c while a strip goes out, ui_page between the knobs: the notes */
{
    static uint32_t busy;
    if (!idle_ok || busy) return;
    busy = 1;
    keys_in(1);
    midi_in(1);
    busy = 0;
}

/* ---- the track the panel is on (ALGORITHM) */
static uint32_t req_page;                       /* a page asked for + 1: taken by the main loop */
static void trk_select(uint32_t t)
{
    static char msg[16];
    t %= NTRK;
    seq_trk = t;
    msg[0] = 0; scat(msg, TRK_N[t]);
    say(msg);
    dirty_page = dirty_steps = dirty_tags = dirty_hdr = 1;
}
#include "obv_link.h"                          /* (3.4) VIBE LINK: the FM-1 as the VIBE's controller */
#include "obv_backup.h"                        /* (3.5) the backup page: programs, patterns, settings to a file and back */
static void app_main(void)
{
    uint32_t k, i, t_led = 0, t_scope = 0, t_page = 0, t_hdr = 0, leds_q = 1;
    uint32_t leds_prev = 0xFFFFFFFFu, glow = 0, glow_prev = 0xFFFFFFFFu, t_steps = 0;
    rnd = 0xC0FFEE42u;
    engine_init();
    cc_map_init();
    {
        uint32_t n;
        for (n = 0; n < NPSECT; n++) {
            if (!psect_load(n, &psect[n], sizeof psect[n]) && psect[n].tag == PS_TAG_05) {
                uint32_t i;
                for (i = 0; i < PS_N; i++) if (psect[n].used[i]) patch_06(&psect[n].p[i]);
                psect[n].tag = PS_TAG;
            }
            if (psect[n].tag != PS_TAG) {
                memset(&psect[n], 0, sizeof psect[n]);
                psect[n].tag = PS_TAG;
            }
        }
        set.version = 0;
        if ((settings_load(&set, sizeof set) && settings_load(&set, SET_SIZE_36) && settings_load(&set, SET_SIZE_35)) || set.version != SET_VERSION) {   /* (3.5's: grown since) */
            static set_v2_t old __attribute__((section(".pool")));
            set_v3_t o3;
            memset(&set, 0, sizeof set);
            set.version = SET_VERSION;
            set.tempo = 120;
            set.midi_ch = 11;                   /* (0.9) FNTSMG-37 3.5: A-D = ch 11-14 (the SMK's own tracks keep 1-8); the kick is on 10 */
            old.version = 0; o3.version = 0;
            if (!settings_load(&o3, sizeof o3) && o3.version == 3u) {   /* 1.5.x: its globals; its patterns come over by themselves */
                set.prog = o3.prog; set.tempo = o3.tempo; set.midi_ch = o3.midi_ch;
                set.tune = o3.tune; set.oct = o3.oct; set.pat = o3.pat; set.click = o3.click;
                set_dirty = 1;
            } else if (!settings_load(&old, sizeof old) && old.version == 2u) {   /* 1.4.x: its globals and 32 programs move */
                set.prog = old.prog; set.tempo = old.tempo; set.midi_ch = old.midi_ch;
                set.tune = old.tune; set.oct = old.oct; set.pat = old.pat; set.click = old.click;
                for (n = 0; n < 32u; n++)
                    if (old.used >> n & 1u) prog_put(n, &old.user[n]);
                set_dirty = 1;                  /* (the programs are written first, then these) */
            }
        }
    }
    if (!set.mix_lvl[0] && !set.mix_lvl[1] && !set.mix_lvl[2] && !set.mix_lvl[3]) {   /* (new: the tracks' sounds and the mixer) */
        uint32_t t;
        for (t = 0; t < NTRK; t++) { set.tprog[t] = TPROG_DEF[t]; set.mix_lvl[t] = 100; set.mix_cho[t] = set.mix_dly[t] = set.mix_rev[t] = 0; set.mix_pan[t] = 0; }
        /* track A into the effects as OberVave always was (its program's chorus, delay, reverb); B-D are sent on purpose */
        set.mix_cho[0] = set.mix_dly[0] = set.mix_rev[0] = 127;
        set.fx_ok = 0;                          /* (fx_sync below takes them from track A's program) */
        set.tprog[0] = set.prog;
        set.mix_mute = set.mix_solo = 0;
    }
    if (set.dv_ok != DV_OK) { uint32_t t; for (t = 0; t < NTRK; t++) set.mix_drv[t] = 0; set.dv_type = DV_OVERDRIVE; set.dv_amt = 60; set.dv_tone = 90; set.dv_mix = 127; set.dv_ok = DV_OK; }
    if (set.m_ok != M_OK) { set.m_vol = 100; set.m_dj = 64; set.m_drive = 0; set.m_comp = 0; set.m_ok = M_OK; }
    if (set.link_ok != LINK_OK) { set.link = 0; set.link_ok = LINK_OK; }   /* (3.4) */
    set.sc_key = set.sc_scale = set.sc_chord = set.sc_tun = 0; set.sc_ok = SC_OK;   /* (rei01 2.0: no SCALE page: single notes, equal) */
    if (set.rec_q != CH11_OK) { set.midi_ch = 11; set.rec_q = CH11_OK; set_dirty = 1; set_t = fm1_ms; }   /* (0.10) once: MIDI CH 11 (rec_q was unused) */
    if (set.su_ok != SU_OK) { set.clk_out = set.wheel = set.lights = 0; set.su_ok = SU_OK; }   /* (3.7: as before) */
    setup_apply();
    tun_apply();
    if (set.prog >= NPROG) set.prog = 0;
    if (set.tempo < 40u || set.tempo > 240u) set.tempo = 120;
    if (set.oct < -2 || set.oct > 2) set.oct = 0;
    if (set.midi_ch > 16u) set.midi_ch = 0;
    ctl_tempo = set.tempo;
    ctl_tune8 = set.tune * 256 / 100;
    {
        uint32_t t;
        for (t = 0; t < NTRK; t++) trk_load(t, set.tprog[t] < NPROG ? set.tprog[t] : 0u);
        fx_sync();                              /* (the first start: track A's sound's effects become the song's) */
        set_dirty = 0;
    }
    mix_apply();
    if (set.pat >= NMEM) set.pat = 0;
    kick_preset(&kick_live, 0); kick_apply();   /* (rei01) the factory kick, until a memory brings its own */
    acid_preset(&acid_live, 0); acid_apply();   /* (rei01 0.4) off until switched on */
#ifndef OBV_HOST
#endif
    mem_read_all();                             /* (rei01 0.3) the eight memories; the one loaded last plays */
    if (mem_used >> set.pat & 1u) { snd_apply(&psnd[set.pat]); set_dirty = 0; }
    slot_sel = set.pat;
    ctl_panic = 0;

    ui_splash();
    scope_state = 1;

    for (;;) {
        uint32_t rel, b, lit = 0, base = (uint32_t)(KEY0 + 12 * set.oct), np = page;
        int32_t e;
        if (mirror_poll()) {                    /* FM-1 Mirror opened (or rows were lost): everything drawn again */
            lcd_fill(0, 0, 240, 240, C_PANEL);
            dirty_hdr = dirty_page = dirty_steps = dirty_tags = 1; hints_key = leds_q = 0xFFFFFFFFu; scope_state = 1; t_scope = 0;
        }
        if (backup_poll()) { platform_poll(); continue; }   /* (3.5) a restore from the backup page: nothing else runs */
        platform_poll();
        { static uint32_t pg_was; if (page != pg_was) { pg_was = page; if (page == PG_SETUP && cores_say()) say(cores_say()); } }
        if (set.link == 2u) { link_control(); continue; }   /* (3.4) VIBE LINK CONTROL: the panel is the VIBE's */

        keys_in(0);

        /* buttons, as sloopDX: GLO, SAVE, FX tapped = their pages, held = a layer, HOME while held = locked open (any
         * layer button then only lets it go). (rei01 0.3) SEQ = BOMBO / BOMBO 2, EDIT = its pages, PLAY = HOLD */
        b = fm1_input_edges(&rel);
        if (set.link) link_buttons(b, rel);     /* (3.4) VIBE LINK ON: the buttons go out as well */
        if (b & ~(1u << BTN_SAVE)) mem_arm = 0;   /* (MEMORY's question: any other button says no) */
        if (b & (1u << BTN_SEL) && page == PG_OUTPUT && !layer) { link_set(set.link + 1u); dirty_page = 1; }   /* (3.4) OUTPUT: SELECT pressed = VIBE LINK off > on > control */
        if (b & (1u << BTN_SEL) && page == PG_GLOBAL && !layer) {   /* GLOBAL: SELECT pressed = SYNC AUTO / INTERNAL */
            sync_set((set.sync_int % NSYNC + 1u) % NSYNC);
            say(SYNC_SAY[set.sync_int % NSYNC]);
            dirty_page = 1;
        }
        {
            static const uint8_t LB[3] = {BTN_GLO, BTN_SAVE, BTN_FX};
            static const uint8_t LL[3] = {L_GLO, L_SAVE, L_FX};
            static uint32_t dead;               /* a press that only unlocked: its release does nothing */
            for (k = 0; k < 3u; k++) {
                if (b & (1u << LB[k])) {
                    if (layer_lock) { layer = L_NONE; layer_lock = 0; dead |= 1u << LB[k]; }
                    else { layer = LL[k]; layer_used = 0; layer_t = fm1_ms; layer_btn = LB[k]; }
                    dirty_page = dirty_steps = dirty_tags = 1; hints_key = 0xFFFFFFFFu; leds_q = 0xFFFFFFFFu;
                }
                if (rel & (1u << LB[k])) {
                    if (dead & (1u << LB[k])) { dead &= ~(1u << LB[k]); continue; }
                    if (layer != LL[k] || layer_lock) continue;
                    if (!layer_used && fm1_ms - layer_t < 600u) {   /* a tap: the button's pages */
                        if (LL[k] == L_FX) np = cycle_page(PG_CHORUS, 4);
                        else if (LL[k] == L_GLO) np = page == PG_GLOBAL ? PG_OUTPUT : page == PG_OUTPUT ? PG_SETUP : PG_GLOBAL;   /* (rei01 2.0: no SCALE) */
                        else if (is_mem_page(page)) mem_do();   /* MEMORY: SAVE does it */
                        else { np = PG_MEM; mem_open(); say("MEMORY"); }   /* SAVE tapped: MEMORY */
                    }
                    layer = L_NONE;
                    dirty_page = dirty_steps = dirty_tags = 1; hints_key = 0xFFFFFFFFu; leds_q = 0xFFFFFFFFu;
                }
            }
        }
        if (b & (3u << BTN_OCT_DOWN)) {
            if ((fm1_in.buttons & (3u << BTN_OCT_DOWN)) == (3u << BTN_OCT_DOWN)) {   /* both: octave 0 */
                set.oct = 0; set_dirty = 1; set_t = fm1_ms; say("OCTAVE 0");
            } else {
                if (b & (1u << BTN_OCT_DOWN) && set.oct > -2) { set.oct--; set_dirty = 1; set_t = fm1_ms; }
                if (b & (1u << BTN_OCT_UP) && set.oct < 2) { set.oct++; set_dirty = 1; set_t = fm1_ms; }
            }
            dirty_page = 1;
        }
        if (b & (1u << BTN_HOME)) {             /* HOME: PERFORM; while a layer is held: lock it open; locked: let it go */
            if (layer && !layer_lock) { layer_lock = 1; layer_used = 1; say("LOCKED: ITS BUTTON ENDS IT"); }
            else if (layer_lock) { layer = L_NONE; layer_lock = 0; dirty_page = dirty_steps = dirty_tags = 1; leds_q = 0xFFFFFFFFu; }
            else if (page == PG_PERFORM) { np = PG_MIXER; mix_row = 0; }   /* again: the MIXER (VIBE's F1) */
            else if (page == PG_MIXER) {        /* there: its next row */
                static const char *const MR[8] = {"LEVEL", "PAN", "SEND CHORUS", "SEND DELAY", "SEND REVERB", "SEND DRIVE", "MASTER", "MASTER 2"};
                mix_row = (mix_row + 1u) % 8u; say(MR[mix_row]); dirty_page = dirty_steps = 1;
            }
            else np = PG_PERFORM;
        }
        {
            uint32_t pgb = (1u << BTN_ENV) | (1u << BTN_LFO) | (1u << BTN_ARP) | (1u << BTN_SEQ) | (1u << BTN_EDIT);
            if (b & pgb && layer_lock) {        /* (another button lets a lock go) */
                layer = L_NONE; layer_lock = 0; b &= ~pgb;
                dirty_page = dirty_steps = dirty_tags = 1; leds_q = 0xFFFFFFFFu;
            }
        }
        if (b & (1u << BTN_SEQ)) np = cycle_page(PG_KICK, 4);   /* (rei01: BOMBO, BOMBO 2, ACIDO, ACIDO 2) */
        if (b & (1u << BTN_EDIT)) np = cycle_page(PG_SYN, 2);   /* (rei01 2.0) the SINTE: presets + 8 knobs */
        if (b & (1u << BTN_ARP)) { np = PG_MIXER; mix_row = 0; }   /* (rei01 2.0) EN VIVO (no arp) */
        if (b & (1u << BTN_PLAY)) {             /* (rei01 0.3, Rei's 14A) PLAY = HOLD of the panel's sound, on every page */
            hold ^= 1u << (seq_trk % NTRK); ctl_hold = hold;
            say(hold >> (seq_trk % NTRK) & 1u ? "HOLD ON" : "HOLD OFF");
            dirty_tags = dirty_hdr = 1;
        }
        if (b & (1u << BTN_SEL) && layer == L_SAVE) {   /* SAVE held + SELECT pressed: a new sound (dice) */
            randomize();
            layer_used = 1;
            dirty_hdr = dirty_tags = dirty_page = 1;
        }
        if (mem_arm && fm1_ms - mem_arm_t > 3000u) { mem_arm = 0; dirty_page = dirty_steps = 1; }
        fx_sync();
        if (req_page) { np = req_page - 1u; req_page = 0; if (np == page) dirty_page = dirty_steps = dirty_tags = 1; }
        if (np != page) {
            if (layer_lock) { layer = L_NONE; layer_lock = 0; }
            if (is_mem_page(np) != is_mem_page(page)) {   /* into / out of MEMORY (the whole screen): all new */
                lcd_fill(0, 0, 240, 240, C_PANEL);
                dirty_hdr = dirty_tags = 1; scope_state = 1; t_scope = 0;
            } else if ((np == PG_MIXER) != (page == PG_MIXER)) {   /* into / out of the mixer: its strip or the scope's */
                lcd_fill(0, 146, 240, 94, C_PANEL);
                scope_state = 1; t_scope = 0; leds_q = 0xFFFFFFFFu;
            }
            page = np; dirty_page = dirty_steps = 1; hints_key = 0xFFFFFFFFu; leds_q = 0xFFFFFFFFu;
        }

        /* encoders */
        if ((e = link_enc_take(ENC_PRESETS)) != 0 && is_mem_page(page) && !layer) {   /* MEMORY: PRESETS = the memory */
            mem_turn(e, 0);
            dirty_page = dirty_steps = 1;
        } else if (e && (page == PG_KICK || page == PG_KICK2) && !layer) {   /* (rei01) BOMBO: PRESETS = the factory kick */
            kick_preset(&kick_live, (uint32_t)((int32_t)kick_live.preset + e + (int32_t)NKPRE * 4) % NKPRE); kick_apply();
            dirty_page = 1;
        } else if (e && (page == PG_ACID || page == PG_ACID2) && !layer) {   /* (rei01 0.4) ACIDO: PRESETS = a factory acid, and on */
            acid_preset(&acid_live, (uint32_t)((int32_t)acid_live.preset + e + (int32_t)NAPRE * 4) % NAPRE); acid_live.on = 1; acid_apply();
            dirty_page = 1;
        } else if (e) {                         /* the chosen track's sound */
            trk_load(1u, (uint32_t)((int32_t)trk_prog[1] % (int32_t)NPRE_SYN + e + (int32_t)NPRE_SYN * 4) % NPRE_SYN);
            dirty_hdr = dirty_page = dirty_tags = dirty_steps = 1;
        }
        if ((e = link_enc_take(ENC_ALGORITHM)) != 0) {   /* ALGORITHM: the track A-D (as sloopDX) */
            trk_select((uint32_t)clampi((int32_t)seq_trk + (e > 0 ? 1 : -1), 0, 1));   /* (rei01 2.0) A ACIDO, B SINTE */
        }
        if ((e = link_enc_take(ENC_SELECT)) != 0) {   /* SELECT (VIBE's DATA): MEMORY its action, else the tempo */
            static char msg[16];
            if (is_mem_page(page) && !layer) {
                mem_turn(e, 1);
                dirty_page = dirty_steps = 1;
            } else {
                set.tempo = (uint8_t)clampi(set.tempo + e, 40, 240); ctl_tempo = set.tempo;
                set_dirty = 1; set_t = fm1_ms;
                msg[0] = 0; scat(msg, "TEMPO "); fmt_u(msg + slen(msg), set.tempo);
                say(msg);
                dirty_page |= page == PG_GLOBAL;
            }
        }
        for (k = 0; k < 4u; k++) {
            int32_t p = PAGE[page].p[k];
            if ((e = link_enc_take(ENC_KNOB1 + k)) == 0) continue;
            if (e > 1 || e < -1) e *= 3;        /* a fast turn goes further */
            if (layer == L_FX) {                /* (a held layer has the knobs, on every page) */
                static const int8_t FXP[4] = {P_CHO_MIX, P_DLY_MIX, P_REV_MIX, P_DLY_TIME};
                layer_used = 1;
                set_param((uint32_t)FXP[k], (int32_t)live.v[FXP[k]] + (FXP[k] == P_DLY_TIME ? (e > 0 ? 1 : -1) : e * 2));
                dirty_tags = 1;
            } else if (layer == L_GLO || layer == L_SAVE) {
                ;
            } else if (is_mem_page(page)) {
                mem_knob_turn(k, e);
                dirty_steps = 1;
            } else if (page == PG_MIXER) {      /* the mixer: track k's LEVEL / PAN / SEND */
                if (mix_row < 6u && k >= (mix_row ? 2u : 3u)) continue;   /* (rei01 2.0) no D; the kick: only its level */
                if (mix_row == 7u) {            /* (rei01 0.7) MASTER 2: OTT (kept with the kick, in the memory) */
                    if (k == 0) { kick_live.ott = (uint8_t)clampi((int32_t)kick_live.ott + e * 2, 0, 127); kick_apply(); }
                }
                else if (mix_row == 6u) {            /* (VIBE) MASTER */
                    if (k == 0) set.m_vol = (uint8_t)clampi((int32_t)set.m_vol + e, 0, 127);
                    else if (k == 1) set.m_dj = (uint8_t)clampi((int32_t)set.m_dj + e, 0, 128);
                    else if (k == 2) set.m_drive = (uint8_t)clampi((int32_t)set.m_drive + e * 2, 0, 127);
                    else set.m_comp = (uint8_t)clampi((int32_t)set.m_comp + e * 2, 0, 127);
                }
                else if (mix_row == 0u) set.mix_lvl[k] = (uint8_t)clampi((int32_t)set.mix_lvl[k] + e, 0, 127);
                else if (mix_row == 1u) set.mix_pan[k] = (int8_t)clampi((int32_t)set.mix_pan[k] + e, -64, 64);
                else { uint8_t *sv = mix_row == 2u ? set.mix_cho : mix_row == 3u ? set.mix_dly : mix_row == 5u ? set.mix_drv : set.mix_rev; sv[k] = (uint8_t)clampi((int32_t)sv[k] + e * 2, 0, 127); }
                mix_apply(); set_dirty = 1; set_t = fm1_ms;
                dirty_steps = 1;
            } else if (page == PG_KICK || page == PG_KICK2) {   /* (rei01) the kick */
                uint32_t kp = (page == PG_KICK2 ? 4u : 0u) + k;
                if (kp < NKB) { kick_live.v[kp] = (uint8_t)clampi((int32_t)kick_live.v[kp] + e * 2, 0, 127); kick_apply(); }
                else if (kp == NKB) { kick_live.duck = (uint8_t)clampi((int32_t)kick_live.duck + e * 2, 0, 127); kick_apply(); }
            } else if (page == PG_ACID || page == PG_ACID2) {   /* (rei01 0.4) the acid */
                uint32_t ap = (page == PG_ACID2 ? 4u : 0u) + k;
                acid_live.v[ap] = (uint8_t)clampi((int32_t)acid_live.v[ap] + e * 2, 0, 127); acid_apply();
            } else if (page == PG_DRIVE) {      /* (VIBE) TYPE, DRIVE, TONE, MIX */
                if (k == 0) set.dv_type = (uint8_t)clampi((int32_t)(set.dv_type % NDV) + (e > 0 ? 1 : -1), 0, NDV - 1);
                else { uint8_t *v = k == 1 ? &set.dv_amt : k == 2 ? &set.dv_tone : &set.dv_mix; *v = (uint8_t)clampi((int32_t)*v + e * 2, 0, 127); }
                mix_apply(); set_dirty = 1; set_t = fm1_ms;
            } else if (page == PG_GLOBAL) {     /* TEMPO, -, MIDI CH, TUNE (rei01 0.3: no CLICK) */
                if (k == 0) { set.tempo = (uint8_t)clampi(set.tempo + e, 40, 240); ctl_tempo = set.tempo; }
                else if (k == 2) set.midi_ch = (uint8_t)clampi(set.midi_ch + e, 0, 16);
                else if (k == 3) { set.tune = (int8_t)clampi(set.tune + e, -50, 50); ctl_tune8 = set.tune * 256 / 100; }
                set_dirty = 1; set_t = fm1_ms;
            } else if (page == PG_SCALE) {      /* (3.6) */
                scale_turn(k, e);
                set_dirty = 1; set_t = fm1_ms;
            } else if (page == PG_SETUP) {      /* (3.7) SYNC, -, WHEEL, LIGHTS (rei01 0.3: no CLK OUT) */
                int32_t d = e > 0 ? 1 : -1;
                if (k == 0) sync_set((uint32_t)clampi((int32_t)(set.sync_int % NSYNC) + d, 0, NSYNC - 1));
                else if (k == 2) set.wheel = (uint8_t)clampi((int32_t)(set.wheel % NWHEEL) + d, 0, NWHEEL - 1);
                else if (k == 3) set.lights = (uint8_t)clampi((int32_t)(set.lights % NLIGHTS) + d, 0, NLIGHTS - 1);
                setup_apply();
                set_dirty = 1; set_t = fm1_ms;
            } else if (p >= 0) {
                int32_t step = PDEF[p].max >= 100 ? 2 : 1;
                set_param((uint32_t)p, (int32_t)ed_patch((uint32_t)p)->v[p] + e * step);
                if (p == P_CUTOFF) cut_shown_t = fm1_ms + 1u;
                if (p == P_MODE || p == P_FTYPE || p == P_ARP_MODE || p >= P_CHO_RATE) dirty_tags = 1;
                dirty_hdr = 1;
            }
            dirty_page = 1;
        }

        midi_in(0);
        if (ctl_ext_quarter && fm1_ms - clk_last > 1000u) { ctl_ext_quarter = 0; ctl_ext_lock = 0; clk_n = 0; }   /* (the clock stopped: our own tempo) */

        /* LEDs: the keys that sound; GLO held: 5-8 muted, 9-12 solo, G5 the beat */
        glow = 0;
        if (layer == L_GLO) {
            static const uint8_t WK[16] = {0, 2, 4, 6, 7, 9, 11, 12, 14, 16, 18, 19, 21, 23, 24, 26};
            for (k = 0; k < NTRK; k++) {
                if (set.mix_mute >> k & 1u) lit |= 1u << WK[4u + k]; else glow |= 1u << WK[4u + k];
                if (set.mix_solo >> k & 1u) lit |= 1u << WK[8u + k]; else glow |= 1u << WK[8u + k];
            }
            if (fm1_ms - beat_t < 90u) lit |= 1u << WK[15]; else glow |= 1u << WK[15];
        } else {
            for (k = 0; k < NV; k++)
                if (ui_vlevel[k] > 300 && ui_vnote[k] >= base && ui_vnote[k] < base + 27u)
                    lit |= 1u << (ui_vnote[k] - base);
        }
        if (ui_seq_beat != beat_seen) { beat_seen = ui_seq_beat; beat_t = fm1_ms; }
        {
            uint32_t hold_on = hold >> (seq_trk % NTRK) & 1u;   /* PLAY lit: the panel's sound's HOLD */
            lit |= (hold_on << 27) | ((uint32_t)(ed_patch(P_ARP_MODE)->v[P_ARP_MODE] != 0) << 28) | ((uint32_t)(set.oct < 0) << 29) | ((uint32_t)(set.oct > 0) << 30);
        }
        if (lit != leds_prev || glow != glow_prev) {
            leds_prev = lit;
            glow_prev = glow;
            for (k = 0; k < 27u; k++) { fm1_led_key(KEY_LED(k), lit >> k & 1u); fm1_led_key_glow(KEY_LED(k), glow >> k & 1u); }
            fm1_led_key(BTN_PLAY, lit >> 27 & 1u);
            fm1_led_key(BTN_ARP, lit >> 28 & 1u);
            fm1_led_key(BTN_OCT_DOWN, lit >> 29 & 1u);
            fm1_led_key(BTN_OCT_UP, lit >> 30 & 1u);
            fm1_led_key(BTN_REC, 0);
        }
        fm1_led_key(BTN_SEQ, page >= PG_KICK && page <= PG_ACID2);
        fm1_led_key(BTN_HOME, page == PG_PERFORM);
        fm1_led_key(BTN_EDIT, page >= PG_OSC1 && page <= PG_FILTER2);
        fm1_led_key(BTN_ENV, page == PG_FENV || page == PG_AENV);
        fm1_led_key(BTN_LFO, page >= PG_LFO && page <= PG_LFO2);
        fm1_led_key(BTN_FX, page >= PG_CHORUS && page <= PG_DRIVE);
        fm1_led_key(BTN_GLO, page >= PG_OUTPUT && page <= PG_SETUP);
        fm1_led_key(BTN_SAVE, is_mem_page(page) || pend_slot);

        {
        /* the screen: only what changed */
        idle_ok = 1;
        if (is_mem_page(page)) {                /* MEMORY: the whole screen, its own strips */
            static uint32_t top_key, t_mem, info_key;
            uint32_t tk = (ctl_ext_quarter ? 60u * FS / ctl_ext_quarter : set.tempo) | ctl_seq_run << 10 | (uint32_t)set.pat << 11
                        | (uint32_t)work_dirty() << 14 | layer << 16 | seq_trk << 23 | ctl_mix_off << 26;
            uint32_t ik = toast && fm1_ms - toast_t < 3000u ? toast_t + 1u : 0u;
            if (dirty_hdr || dirty_tags) { dirty_hdr = dirty_tags = 0; top_key = 0xFFFFFFFFu; }
            if (ik != info_key) { info_key = ik; dirty_steps = 1; }
            if (fm1_ms - t_mem >= 30u) {
                uint32_t ds = dirty_steps, dp = dirty_page;   /* (app_idle may set them again while this draws) */
                t_mem = fm1_ms;
                dirty_steps = dirty_page = 0;
                if (tk != top_key) { top_key = tk; draw_mem_top(); }
                if (ds) draw_mem_slots();
                if (dp || ds) draw_mem_knobs();
            }
        } else {
        if (bat_poll()) dirty_hdr = 1;
        if (dirty_hdr && fm1_ms - t_hdr >= 30u) { dirty_hdr = 0; t_hdr = fm1_ms; draw_header(); }
        if (card_until && (int32_t)(fm1_ms - card_until) >= 0) { card_until = 0; dirty_page = 1; }   /* (rei01) the card's time is up */
        if (dirty_page && fm1_ms - t_page >= 30u) { dirty_page = 0; t_page = fm1_ms; draw_page(); }
        if (dirty_tags) { dirty_tags = 0; draw_tags(); }
        if (page == PG_MIXER) {                 /* the mixer: its strip instead of the scope and the voice lights */
            static uint32_t mix_key = 0xFFFFFFFFu;
            uint32_t t, mk = set.mix_mute | set.mix_solo << 4 | seq_trk << 8;
            static uint8_t meter[NTRK]; static uint32_t t_meter;
            if (fm1_ms - t_meter >= 30u) {      /* (VIBE) the meters: a peak rises at once, falls ~2 px per 30 ms */
                t_meter = fm1_ms;
                for (t = 0; t < NTRK; t++) {
                    uint32_t pk = ui_trk_peak[t], m = 0;
                    ui_trk_peak[t] = 0;
                    while (m < 44u && pk > (uint32_t)(6400u * (m + 1u) / 44u * (m + 1u) / 44u)) m++;   /* (a square law: quiet notes show; 6400 = the output at 0 dBFS) */
                    meter[t] = (uint8_t)(m > meter[t] ? m : meter[t] > 2u ? meter[t] - 2u : 0u);
                }
            }
            for (t = 0; t < NTRK; t++) mk = mk * 7u + set.mix_lvl[t] * 5u + meter[t] * 131u + (t < 3u ? last_note[t] * 3u : 0u);
            if ((dirty_steps || mk != mix_key) && fm1_ms - t_steps >= 30u) {
                dirty_steps = 0; t_steps = fm1_ms; mix_key = mk;
                {   /* (rei01 2.0) EN VIVO: the last note of each */
                    static char nn[3][6];
                    const char *np3[3];
                    for (t = 0; t < 3u; t++) {
                        nn[t][0] = 0;
                        if (last_note[t] < 128u) { scat(nn[t], SC_NOTE[last_note[t] % 12u]); fmt_u(nn[t] + slen(nn[t]), last_note[t] / 12u); }   /* (60 = C5, as the SMK) */
                        else scat(nn[t], "-");
                        np3[t] = nn[t];
                    }
                    ui_mix_strip(set.mix_lvl, set.mix_mute, set.mix_solo, np3, TRK_N, seq_trk, meter);
                }
            }
        } else {
        if (fm1_ms - t_led >= 40u) {
            uint32_t q = 0;
            t_led = fm1_ms;
            for (k = 0; k < NV; k++) q = q * 9u + ((uint32_t)ui_vlevel[k] >> 12);   /* 8 steps a LED: redraw on a change */
            if (layer) draw_hints();            /* a held layer: its hints instead of the voice LEDs */
            else if (q != leds_q) { leds_q = q; draw_leds(); }
            if (page == PG_GLOBAL && fm1_ms - t_page >= 250u) dirty_page = 1;
        }
        if (scope_state == 3u && fm1_ms - t_scope >= 50u) {
            uint32_t v, best = 0, bl = 0;
            t_scope = fm1_ms;
            draw_scope();
            for (v = 0; v < NV; v++)            /* the stride from the loudest voice's period: ~2 cycles across */
                if ((uint32_t)ui_vlevel[v] > bl) { bl = (uint32_t)ui_vlevel[v]; best = ui_vnote[v]; }
            if (bl) {
                uint32_t inc = pitch_inc((int32_t)best << 8), period = inc ? 0xFFFFFFFFu / inc : 1000u;
                scope_stride = clampi((int32_t)(period * 2u / SCOPE_N), 1, 64);
            }
            scope_state = 1;
        } else if (scope_state == 1u && fm1_ms - t_scope >= 400u) {   /* silence: a flat line */
            t_scope = fm1_ms;
            for (i = 0; i < SCOPE_N; i++) scope[i] = 0;
            draw_scope();
        }
        }
        }
        }
        idle_ok = 0;
        if ((set_dirty || ps_dirty) && !ctl_seq_run && engine_quiet() && fm1_ms - set_t > 2000u) {   /* when silent: an erase stalls the sound */
            uint32_t i;
            for (i = 0; i < NPSECT; i++)        /* the programs before the settings (a 1.4 update: they leave the settings) */
                if (ps_dirty >> i & 1u) psect_save(i, &psect[i], sizeof psect[i]);
            ps_dirty = 0;
            if (set_dirty) settings_save(&set, sizeof set);
            set_dirty = 0;
        }
        if (pend_slot && engine_quiet()) {      /* a SAVE, written now: quiet (an erase stalls the sound ~50 ms) */
            static char msg[20];
            uint32_t n = pend_slot - 1u;
            int bad = slot_save(n, &psnd[n], sizeof psnd[n], &psnd[n], 0);
            pend_slot = 0;
            if (bad) { msg[0] = 0; scat(msg, "SAVE FAILED "); fmt_u(msg + slen(msg), n + 1u); say(msg); }
            dirty_page = dirty_steps = dirty_hdr = 1;
        }
    }
}

#ifdef OBV_HOST
static void host_voices(void)                   /* (tests/host.c "voices"): what still sounds, and what holds it */
{
    uint32_t v, p, g = 0;
    for (v = 0; v < NV; v++) g += vc[v].gate != 0;
    printf("%6u ms  VOICES gated=%u", fm1_ms, g);
    for (v = 0; v < NV; v++)
        if (vc[v].gate) printf(" %u:%u", vc[v].part, vc[v].note);
    printf(" held=");
    for (p = 0; p < NPART; p++) printf("%u%s", nheld[p], p + 1u < NPART ? "," : "");
    printf(" sus=%u hold=%u run=%u\n", ctl_sustain, ctl_hold, ctl_seq_run);
}
static void host_steps(void) { printf("%6u ms  STEPS (rei01: no sequencer)\n", fm1_ms); }   /* (tests/host.c "steps") */
#endif
