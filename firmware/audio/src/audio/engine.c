/* Copyright (C) 2026 Andrii Shylenko
 *
 * This software is released under the MIT License.
 * See the LICENSE file in the project root for full license information.
 */

/* Audio engine: codec ADC -> DSP chain -> codec DAC, with the USB path as
 * capture (processed signal) and monitor (host playback mixed into the DAC).
 *
 * Drift: the host playback is resampled to the codec clock (audio/drift.h
 * drift_rs, a PI loop on the ring fill). Only when that fails (ring dry or
 * far overfull) a frame repeats or frames drop; both are counted in
 * engine_stats_t.
 *
 * The DSP chain is currently a gain node plus an optional test generator;
 * the real chain (EQ, amp sim, ...) lands in later milestones. */
#include <string.h>
#include "cold.h"
#include "audio/engine.h"
#include "debug/cdc_log.h"
#include "audio/audio_config.h"


#ifndef ENGINE_HOST_TEST
#include "audio/sai.h"
#include "audio/usb_audio.h"
#include "audio/drift.h"
#include "audio/bt_audio.h"
#include "audio/codec.h"
#include "dsp/dsp.h"
#include "dsp/gain.h"
#include "dsp/math.h"
#include "dsp/testgen.h"
#include "dsp/drums.h"
#include "dsp/tuner.h"
#include "dsp/amp.h"
#include "dsp/cab.h"
#include "dsp/gate.h"
#include "dsp/comp.h"
#include "dsp/mod.h"
#include "dsp/reverb.h"
#include "dsp/delay.h"
#include "dsp/eq.h"
#include "dsp/looper.h"
#include "loopstore/loopstore.h"
#include "loopstore/lsio.h"
#include "debug/flash_rmw.h"
#include "debug/selfupdate.h"
#include "dsp/outq.h"
#include "preset/preset.h"
#include "irstore/irstore.h"
#include "fsl_sai.h"
#include "tusb.h"
#endif

/* One engine block = one DSP block: s_block holds DSP_BLOCK frames per
 * channel. (It was 64 against a 32-frame dsp_block_t: after the start-up
 * backlog the engine wrote past s_block.) */
#include "dsp/dsp.h"
#define ENGINE_FRAMES DSP_BLOCK
#define RING_FRAMES 512
#define MAX_RING_FILL (RING_FRAMES - ENGINE_FRAMES)
#define FAULT_MUTE_MS 100u

volatile float g_meter_peak[2];

#ifndef ENGINE_HOST_TEST

static gain_ctx_t s_gain;
static testgen_ctx_t s_testgen;
static dsp_block_t s_block;
static engine_stats_t s_stats;
static float s_gain_db;
static bool s_mute;          /* user mute (console / later: UI) */
static bool s_fault_mute;    /* SAI FIFO fault: short mute, then release */
static uint32_t s_fault_ms;
static bool s_meters;
static tuner_t s_tuner;
static tuner_result_t s_tuner_result;
static drums_t s_drums;
static bool s_tuner_on;
static bool s_tuner_mute = true;        /* S+0x2e, stock default 1 */
static dsp_knob_t s_in_gain;            /* S+0x1a, smoothed like the stock */
/* the stock chain (docs/PARITY.md M2): amp (+ tone stack) -> cab, mono */
static amp_t s_amp;
static cab_t s_cab __attribute__((section(".ocram")));
/* RAM (memory map: docs/FIRMWARE_BRINGUP.md): CPU-only state moved out of
 * DTCM to make room for the delay line: the cab's head spectra and s_ir to
 * OCRAM (cached), the reverb to the ITCM above the code, the long-IR tail to
 * the low DTCM. Sizes: ENGINE_IR_TAPS (engine.h) and DELAY_MS_MAX
 * (dsp/delay.h); the link fails if they do not fit. */
#define ENGINE_LONG_IR (ENGINE_IR_TAPS > CAB_TAPS)
_Static_assert(ENGINE_IR_TAPS >= CAB_TAPS && ENGINE_IR_TAPS <= CAB_MAX_TAPS, "ENGINE_IR_TAPS");
_Static_assert(AUDIO_FS <= DELAY_FS_MAX, "the delay line is sized for DELAY_FS_MAX");
_Static_assert(SAI_BLOCK_FRAMES == ENGINE_FRAMES, "sai_pull_block moves one engine block");
#if ENGINE_LONG_IR
/* long IRs (M5): 96 kB, in the low DTCM (linker.ld .dtcm_lo) */
static conv2_tail_t s_cab_tail __attribute__((section(".dtcm_lo")));
#define CAB_INIT(c) cab_init_long((c), &s_cab_tail)
#else
#define CAB_INIT(c) cab_init(c)
#endif
static gate_t s_gate;
static comp_t s_comp;
static mod_t s_mod;
#if !defined(NAM_RUNTIME) || defined(NAM_UTILITIES)
static reverb_t s_rev __attribute__((section(".itcm_bss")));
#endif
/* Our bass delay (docs/PARITY.md M4). Its line (DELAY_LEN int16, 88 kB for
 * 1 s): the DTCM between .bss and the stack (linker.ld .dtcm_hi). */
static delay_t s_dly;
static int16_t s_dly_line[DELAY_LEN] __attribute__((section(".dtcm_hi")));
static bool s_dly_en;
/* Our bass EQ (docs/PARITY.md M4), after the cab. In the preset with our
 * marker (preset.h P_EQ_DATA); without it (every stock preset) off. Set from the
 * console (`eq`, into the edit buffer). Off (or flat) = bypassed, bit-exact.
 * OCRAM (cached): in .bss its 508 B push the 2 kB-aligned USB buffer
 * (_dcd_data) up by 2 kB and DTCM overflows. The EQ touches ~70 words of it
 * per block. */
static eq_t s_eq __attribute__((section(".ocram")));
/* The looper (dsp/looper.h): the loop is in the flash
 * (loopstore/loopstore.h). The audio side's state and the two frame rings
 * (2.1 kB) in the low DTCM's spare, the flash side's state and chunk maps
 * (2.2 kB, main loop only) in OCRAM. */
static looper_t s_loop __attribute__((section(".dtcm_lo")));
static loopio_t s_lio __attribute__((section(".dtcm_lo")));
static loopstore_t s_ls __attribute__((section(".ocram")));
static uint16_t s_lmap[2][LS_MAX_CHUNKS] __attribute__((section(".ocram")));
static bool s_amp_en, s_cab_en, s_gate_en, s_comp_en, s_mod_en, s_rev_en;
static int s_amp_model = -1, s_cab_type = -1;
static float s_master = 1.0f, s_master_target = 1.0f;
/* user IR staging, read only when a slot loads: OCRAM. Also `cab long`, and
 * the long IR upload's buffer (engine_ir_borrow; no cab change meanwhile). */
static float s_ir[ENGINE_IR_TAPS] __attribute__((section(".ocram")));
static bool s_ir_busy;
static bool s_testgen_in;               /* testgen feeds the chain input */
static int s_usb_route;                 /* ENGINE_USB_OUT / _IN / _MIX */
static uint32_t s_cyc_max, s_cyc_sum, s_cyc_n;   /* DWT cycles per block */
/* `prof`: DWT cycles per chain stage, summed over blocks (engine_profile) */
enum { P_IN, P_TUNER, P_GATE, P_COMP, P_AMP, P_CAB, P_EQ, P_MOD, P_DELAY, P_REVERB, P_LOOP,
       P_MIX, P_DRUMS, P_USB_IN, P_OUT, P_COUNT };
static uint32_t s_prof[P_COUNT], s_prof_n, s_prof_t;
#define PROF(stage) do { uint32_t now_ = DWT->CYCCNT; s_prof[stage] += now_ - s_prof_t; \
                         s_prof_t = now_; } while (0)
static uint32_t s_drop_tx_blocks;
static uint32_t s_meter_last_ms;
static bool s_ready;          /* engine_init done: engine_pump may run */
#ifdef NAM_MEMORY_PROBE
#include "dsp/nam_a2.h"
/* Reserve the complete fixed-player working set (weights + history + state).
 * Volatile endpoint writes retain this allocation in the linked image.
 * No NAM processing is connected to the pedal's audio path in this first step. */
static volatile nam_a2_t s_nam_reserve __attribute__((section(".dtcm_lo")));
_Static_assert(AUDIO_FS == NAM_A2_RATE && !ENGINE_LONG_IR,
               "NAM probe needs 48 kHz and the long-IR tail's RAM");
_Static_assert(sizeof(nam_a2_t) <= 85u * 1024u, "NAM working set exceeds budget");
#endif
static drift_rs_t s_rs;       /* host playback resampler (audio/drift.h) */
static outq_t s_outq;         /* DAC float -> int16: rounding, optional dither (dsp/outq.h) */
static float s_in_peak;       /* chain input |L + R| peak, for the idle timer (ui/power.c) */
static float s_level[3];      /* engine_levels(): input, NAM input, output */
#ifdef NAM_RUNTIME
#include "dsp/nam_a2.h"
#include "dsp/nam_tone.h"
#include "dsp/fx.h"
#include "dsp/fx_pitch.h"
#include "namstore/namstore.h"
static nam_a2_t s_nam __attribute__((section(".dtcm_lo")));
/* The preset's amp words shape the NAM stage. Keep this separate from the
 * user's five-band EQ after the cabinet; neither overwrites the other. */
static nam_tone_t s_nam_tone __attribute__((section(".ocram")));
static unsigned s_nam_slot;
static bool s_nam_loading;
static float s_nam_fade;

COLD unsigned engine_nam_selected(void) { return s_nam_slot; }
COLD int engine_nam_select(unsigned slot)
{
    if (slot == 0) { s_nam_slot = 0; return 0; }
    if (s_nam_loading || namstore_active()) return -1;
    int bank = namstore_current(slot);
    const uint8_t *p = bank < 0 ? NULL : namstore_record(slot, (unsigned)bank);
    if (namstore_valid(p) != 1) return -1; /* keep current model on bad selection */
    s_nam_loading = true;
    if (nam_a2_init(&s_nam, (const float *)(p+NAMSTORE_HEADER), NAM_A2_WEIGHTS,
                    NAM_A2_RATE, AUDIO_FS) != 0) {
        s_nam_slot = 0; s_nam_loading = false; return -1;
    }
    /* Keep USB/SAI serviced while settling biases. Audio is muted during
     * load/warmup; the new model fades in after completing its history. */
    for (unsigned n=0; n<NAM_A2_RECEPTIVE_FIELD; n+=DSP_BLOCK) {
        float zero[DSP_BLOCK] = {0};
        if (nam_a2_process(&s_nam, zero, DSP_BLOCK)) {
            s_nam_slot = 0; s_nam_loading = false; return -1;
        }
        flash_pump(); /* audio/USB service plus watchdog refresh */
    }
    nam_tone_reset(&s_nam_tone);
    s_nam_slot = slot; s_nam_fade = 0;
    s_nam_loading = false;
    return 0;
}

/* The FX arena (DTCM above the delay line, freed for it): the second NAM's
 * state or, later, a heavy FX mode's buffers. One owner at a time, so the
 * two can never run together - the exclusivity is the memory itself. */
enum { ARENA_FREE, ARENA_NAM2, ARENA_FX };
static union { nam_a2_t nam; } s_arena __attribute__((section(".dtcm_hi")));
static uint8_t s_arena_owner;
static unsigned s_nam2_slot;
static float s_nam2_fade, s_nam2_gain = 1.0f, s_nam2_level = 1.0f;
static float s_nam2_gain_to = 1.0f, s_nam2_level_to = 1.0f;

COLD unsigned engine_nam2_selected(void) { return s_nam2_slot; }

/* The FX block (light modes: their own memory below dtcm_lo's limit). */
static fx_pitch_t s_fx_pitch __attribute__((section(".dtcm_lo")));
static unsigned s_fx_mode;
static bool s_fx_on, s_fx_post;

COLD fx_pitch_t *engine_fx_pitch(void) { return &s_fx_pitch; }

static COLD void fx_apply(const preset_t *p)
{
    unsigned mode = pget(p, P_FX_MARK) == FX_MARK ? pget(p, P_FX_MODE) : FX_MODE_OFF;
    unsigned flags = pget(p, P_FX_FLAGS);
    const fx_mode_desc_t *d = fx_mode_desc(mode);
    if (!d || d->heavy) mode = FX_MODE_OFF;        /* no heavy mode yet */
    if (mode != s_fx_mode) {
        s_fx_on = false;
        if (mode == FX_MODE_PITCH) fx_pitch_init(&s_fx_pitch, (float)AUDIO_FS);
        s_fx_mode = mode;
    }
    if (mode == FX_MODE_PITCH) {
        uint16_t w[8];
        for (unsigned i = 0; i < 8; i++) w[i] = pget(p, P_FX_PARAM + 2u * i);
        fx_pitch_set(&s_fx_pitch, (float)AUDIO_FS, w);
    }
    s_fx_post = (flags & FX_FLAG_POST) != 0;
    s_fx_on = mode != FX_MODE_OFF && (flags & FX_FLAG_ON);
}

/* The second NAM, before the first (a pedal into the amp). -2: a heavy FX
 * mode holds the arena; -1: busy or not a model. */
COLD int engine_nam2_select(unsigned slot)
{
    if (slot == 0) {
        s_nam2_slot = 0;
        if (s_arena_owner == ARENA_NAM2) s_arena_owner = ARENA_FREE;
        return 0;
    }
    if (s_arena_owner == ARENA_FX) return -2;
    if (s_nam_loading || namstore_active()) return -1;
    int bank = namstore_current(slot);
    const uint8_t *p = bank < 0 ? NULL : namstore_record(slot, (unsigned)bank);
    if (namstore_valid(p) != 1) return -1;
    s_nam_loading = true;          /* mutes the output while the model settles */
    s_nam2_slot = 0;
    s_arena_owner = ARENA_NAM2;
    int r = nam_a2_init(&s_arena.nam, (const float *)(p+NAMSTORE_HEADER), NAM_A2_WEIGHTS,
                        NAM_A2_RATE, AUDIO_FS);
    for (unsigned n = 0; r == 0 && n < NAM_A2_RECEPTIVE_FIELD; n += DSP_BLOCK) {
        float zero[DSP_BLOCK] = {0};
        r = nam_a2_process(&s_arena.nam, zero, DSP_BLOCK);
        flash_pump();
    }
    if (r != 0) {
        s_arena_owner = ARENA_FREE;
        s_nam_loading = false;
        return -1;
    }
    s_nam2_slot = slot;
    s_nam2_fade = 0;
    s_nam_loading = false;
    return 0;
}

static COLD float nam2_db18(unsigned v)
{
    return dsp_exp2f(((float)(v > 100u ? 100u : v) - 50.0f) * 0.0597947f);   /* +-18 dB */
}

/* `nambench` (audio/nam_bench.c, flash): borrow the NAM state. The audio
 * path bypasses NAM until engine_nam_select() reloads the model. */
COLD nam_a2_t *engine_nam_borrow(unsigned *slot)
{
    *slot = s_nam_slot;
    if (!s_nam_slot || s_nam_loading) return 0;
    s_nam_slot = 0;
    return &s_nam;
}
#endif

COLD void engine_init(void)
{
#ifdef NAM_MEMORY_PROBE
    s_nam_reserve.history[0] = 0;
    s_nam_reserve.history[NAM_A2_HISTORY - 1] = 0;
#endif
    usb_audio_init();
    sai_audio_init();
    gain_init(&s_gain, 1.0f);
    outq_init(&s_outq, 0x2545F491u);
    drift_rs_init(&s_rs, (float)AUDIO_FS);
    testgen_init(&s_testgen, (float)AUDIO_FS);
    memset(&s_stats, 0, sizeof(s_stats));
    g_meter_peak[0] = g_meter_peak[1] = 0.0f;
    s_gain_db = 0.0f;
    s_mute = false;
    s_fault_mute = false;
    s_meters = false;
    tuner_init(&s_tuner, 440);
    /* stock input gain smoother (callback 0x17ffe): y = t*0.001 + y*0.999 */
    dsp_knob_init(&s_in_gain, 0.001f, 0.999f);
    dsp_knob_set(&s_in_gain, 0.9999702f);
    amp_init(&s_amp, (float)AUDIO_FS);
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;   /* cycle counter for `stats` */
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    CAB_INIT(&s_cab);
    bt_audio_init();
    gate_init(&s_gate, (float)AUDIO_FS);
    comp_init(&s_comp, (float)AUDIO_FS);
    mod_init(&s_mod, (float)AUDIO_FS);
#if !defined(NAM_RUNTIME) || defined(NAM_UTILITIES)
    reverb_init(&s_rev, (float)AUDIO_FS);
#endif
    delay_init(&s_dly, (float)AUDIO_FS, s_dly_line);
    eq_init(&s_eq, (float)AUDIO_FS);
#ifdef NAM_RUNTIME
    nam_tone_init(&s_nam_tone, (float)AUDIO_FS);
#endif
#if !defined(NAM_RUNTIME) || defined(NAM_UTILITIES)
    /* the looper's area: the JEDEC ID sizes it (8 MB: F:0x510000..0x800000);
     * nothing in it is read before the looper writes it */
    (void)flash_probe();
    lsio_init(flash_suspend_ok());
    (void)ls_init(&s_ls, &s_lio, s_lmap[0], s_lmap[1], FLASH_LOOP_BASE, flash_loop_end());
    looper_init(&s_loop, &s_lio, &s_ls);
#else
    memset(&s_loop, 0, sizeof s_loop);   /* no looper: engine_loop_info stays sane */
    memset(&s_ls, 0, sizeof s_ls);
#endif
    static drums_data_t rhythms;
    if (g_stock) drums_data_from_stock(&rhythms, g_stock);
    drums_init(&s_drums, (const void *)DRUMS_BANK_ADDR, g_stock ? &rhythms : NULL);  /* NULL: silent */
    (void)drums_set_output_rate(&s_drums, AUDIO_FS);
    s_ready = true;
}

void engine_pump(void)
{
    if (!s_ready) return;
    s_drums.no_flash = 1;
    usb_audio_task();
    engine_task();
    s_drums.no_flash = 0;
}

void engine_set_tuner(bool on) {
#if !defined(NAM_RUNTIME) || defined(NAM_UTILITIES)
    s_tuner_on = on;
#else
    (void)on;
#endif
}

static volatile bool s_reapply;
/* A non-finite chain output asks for a DSP reset. The audio path only sets
 * this and stays silent; the main loop runs the reset (engine_needs_reapply),
 * never while the flash is busy, so the module inits can run from flash and
 * leave ITCM to the audio code. */
static volatile bool s_reset_pending;

/* Re-initialise every DSP module; the preset is re-applied from the main
 * loop (engine_needs_reapply). */
COLD void engine_dsp_reset(void)
{
    amp_init(&s_amp, (float)AUDIO_FS);
    CAB_INIT(&s_cab);
    gate_init(&s_gate, (float)AUDIO_FS);
    comp_init(&s_comp, (float)AUDIO_FS);
    mod_init(&s_mod, (float)AUDIO_FS);
#if !defined(NAM_RUNTIME) || defined(NAM_UTILITIES)
    reverb_init(&s_rev, (float)AUDIO_FS);
#endif
#ifdef NAM_RUNTIME
    nam_a2_reset(&s_nam);
    nam_tone_reset(&s_nam_tone);
#endif
    delay_init(&s_dly, (float)AUDIO_FS, s_dly_line);
    eq_reset(&s_eq);            /* the settings come back with the preset */
    s_amp_model = s_cab_type = -1;
    s_reapply = true;
}

bool engine_needs_reapply(void)
{
    if (s_reset_pending) {
        engine_dsp_reset();          /* sets s_reapply */
        s_reset_pending = false;
    }
    bool r = s_reapply;
    s_reapply = false;
    return r;
}

/* User IR slots (cab 11..19): the stock IR store, F:0x88000 used flags,
 * F:0x89000 + slot * 0x2800 data (float32). Returns 0 if the slot is empty.
 * The stock plays an empty slot as silence; that left users with a pedal
 * that "stopped working" (seen 2026-09-27: our first version even read the
 * erased flash as NaN taps and stayed silent for good). An empty slot now
 * bypasses the cab instead. The stock gain rule runs on the 44.1 kHz taps;
 * a 48 kHz build then resamples them in place. */
static int load_user_ir(unsigned slot)
{
    const volatile uint8_t *used = (const volatile uint8_t *)(0x60000000u + 0x88000u);
    if (used[slot] != 1) return 0;
    const float *ir = (const float *)(0x60000000u + 0x89000u + slot * 0x2800u);
    memcpy(s_ir, ir, CAB_TAPS * sizeof s_ir[0]);
    for (unsigned i = 0; i < CAB_TAPS; i++)
        if (!(s_ir[i] > -1e6f && s_ir[i] < 1e6f)) s_ir[i] = 0.0f;   /* NaN/inf -> 0 */
    float gain = cab_user_ir_gain(s_ir);
#if defined(NAM_RUNTIME) && defined(NAM_UTILITIES)
    cab_ir_441_to_48(s_ir, CAB_TAPS);
#endif
    cab_set_ir(&s_cab, s_ir, gain);
    return 1;
}

static bool s_cab_bypass;   /* user IR slot selected but empty */

#ifndef NAM_RUNTIME
/* Long IR slots (cab 20..83, irstore.h): the data CRC is checked before the
 * IR loads; an empty or bad slot bypasses the cab, as an empty user slot.
 * The gain is the stored one (the stock rule, computed at upload). A build
 * with less IR RAM (ENGINE_IR_TAPS) plays the first taps. NAM builds do not
 * compile the store: their cab path stops at the stock/user slots. */
static int load_long_ir(unsigned slot)
{
    irstore_entry_t e;
    int taps = irstore_load(slot, s_ir, ENGINE_IR_TAPS, &e);
    return taps > 0 && cab_set_ir_len(&s_cab, s_ir, (unsigned)taps, e.gain) == 0;
}
#endif

COLD float *engine_ir_borrow(void)
{
    /* the upload needs a whole slot (and the table) in it: long IRs on only */
    if (s_ir_busy || ENGINE_IR_TAPS < IRSTORE_TAPS) return NULL;
    s_ir_busy = true;
    return s_ir;
}

COLD void engine_ir_release(void)
{
    s_ir_busy = false;
    s_cab_type = -1;   /* reload the preset's cab: its slot may be new */
    s_reapply = true;
}

/* `cab long <taps>` (console, for `prof` on the pedal): the first taps of
 * a synthetic IR (noise, -60 dB at 4096) in the cab until the next cab
 * change; 0 goes back to the preset's cab. More than ENGINE_IR_TAPS: -2
 * (long IRs off). */
COLD int engine_cab_long(unsigned taps)
{
    if (taps == 0) {
        s_cab_type = -1;
        s_reapply = true;
        return 0;
    }
    if (taps > ENGINE_IR_TAPS) return -2;
    if (s_ir_busy) return -4;
    uint32_t seed = 1;
    float env = 1.0f;
    for (unsigned i = 0; i < ENGINE_IR_TAPS; i++, env *= 0.99832f) {
        seed = seed * 1664525u + 1013904223u;
        s_ir[i] = (float)(int32_t)seed * (1.0f / 2147483648.0f) * env;
    }
    s_cab_bypass = false;
    return cab_set_ir_len(&s_cab, s_ir, taps, cab_user_ir_gain(s_ir));
}

COLD void engine_apply_preset(const preset_t *p, unsigned master)
{
#ifdef NAM_RUNTIME
    unsigned desired = preset_nam_slot(p);
    if (desired != s_nam_slot && engine_nam_select(desired) != 0) s_nam_slot = 0;
    unsigned desired2 = preset_nam2_slot(p);
    if (desired2 != s_nam2_slot && engine_nam2_select(desired2) != 0) s_nam2_slot = 0;
    if (desired2) {
        s_nam2_gain_to = nam2_db18(pget(p, P_NAM2_GAIN));
        s_nam2_level_to = nam2_db18(pget(p, P_NAM2_LEVEL));
    }
    fx_apply(p);
#endif
    s_amp_en = pget(p, P_AMP_EN) != 0;
    s_cab_en = pget(p, P_CAB_EN) != 0;
    int model = pget(p, P_AMP_MODEL);
    if (model != s_amp_model && amp_set_model(&s_amp, model) == 0) s_amp_model = model;
    amp_set_params(&s_amp, pget(p, P_AMP_GAIN), pget(p, P_AMP_BASS), pget(p, P_AMP_MID),
                   pget(p, P_AMP_MIDFREQ), pget(p, P_AMP_TREBLE), pget(p, P_AMP_VOLUME));
#ifdef NAM_RUNTIME
    nam_tone_set(&s_nam_tone, (float)AUDIO_FS,
                 pget(p, P_AMP_GAIN), pget(p, P_AMP_BASS), pget(p, P_AMP_MID),
                 pget(p, P_AMP_MIDFREQ), pget(p, P_AMP_TREBLE), pget(p, P_AMP_VOLUME));
#endif
    int cab = pget(p, P_CAB_TYPE);
    if (cab != s_cab_type && !s_ir_busy) {   /* busy: engine_ir_release reapplies */
        s_cab_bypass = false;
        if (cab >= 1 && cab <= 10) {
#if defined(NAM_RUNTIME) && defined(NAM_UTILITIES)
            /* the stock cabs are 44.1 kHz designs: resample for 48 kHz */
            if (g_stock) {
                memcpy(s_ir, g_stock->cab_taps[cab - 1], CAB_TAPS * sizeof s_ir[0]);
                cab_ir_441_to_48(s_ir, CAB_TAPS);
                cab_set_ir(&s_cab, s_ir, g_stock->cab_gain[cab - 1]);
            } else (void)cab_set_model(&s_cab, cab);
#else
            (void)cab_set_model(&s_cab, cab);
#endif
        }
        else if (cab >= 11 && cab <= 19) s_cab_bypass = !load_user_ir((unsigned)(cab - 11));
#ifndef NAM_RUNTIME
        else if (irstore_slot_of((unsigned)cab) >= 0)
            s_cab_bypass = !load_long_ir((unsigned)irstore_slot_of((unsigned)cab));
#endif
        s_cab_type = cab;
    }
    s_gate_en = pget(p, P_GATE_EN) != 0;
    gate_set_params(&s_gate, pget(p, P_GATE_THRESH));
    s_comp_en = pget(p, P_COMP_EN) != 0;
    comp_set_params(&s_comp, pget(p, P_COMP_TYPE), pget(p, P_COMP_ATTACK), pget(p, P_COMP_THRESH),
                    pget(p, P_COMP_RATIO), pget(p, P_COMP_LEVEL));
    s_mod_en = pget(p, P_MOD_EN) != 0;
    mod_set_params(&s_mod, pget(p, P_MOD_TYPE), pget(p, P_MOD_P1), pget(p, P_MOD_P2),
                   pget(p, P_MOD_P3), pget(p, P_MOD_P4));
    s_rev_en = pget(p, P_REV_EN) != 0;
#if !defined(NAM_RUNTIME) || defined(NAM_UTILITIES)
    reverb_set_params(&s_rev, pget(p, P_REV_TYPE), pget(p, P_REV_LEVEL),
                      pget(p, P_REV_DECAY), pget(p, P_REV_AE), pget(p, P_REV_A8));
#endif
    /* Stock presets have the delay "on" but the stock never plays it: only
     * presets with our marker play (preset.h preset_delay_on). Switching it
     * on starts from a silent line, not from old audio. */
    bool dly = preset_delay_on(p);
    if (dly && !s_dly_en) delay_clear(&s_dly);
    delay_set_params(&s_dly, pget(p, P_DLY_TIME), pget(p, P_DLY_FB), pget(p, P_DLY_MIX),
                     pget(p, P_DLY_LOWCUT), pget(p, P_DLY_TONE));
    s_dly_en = dly;
    eq_load(&s_eq, preset_eq(p));   /* glides; unchanged stages keep going */
    s_master_target = (float)(master > 100u ? 100u : master) * 0.01f;
}
COLD void engine_apply_settings(const settings_t *s)
{
    /* 0 dB: the float the stock smoother settles on from below (it stalls
     * short of 1.0), for bit parity at the default setting */
    float g = gain_input_stock(s->b[S_IN_GAIN]);
    dsp_knob_set(&s_in_gain, g == 1.0f ? 0.9999702f : g);
    /* stock 0x913c: A4 = 435 + S+0x2c (default 5 = 440 Hz); out of range
     * (e.g. an erased block) -> the default */
    unsigned cal = s->b[S_TUNER_CAL];
    tuner_set_a4(&s_tuner, 435 + (int)(cal <= 15u ? cal : 5u));
    s_tuner_mute = s->b[S_TUNER_MUTE] != 0;
}

#if defined(NAM_RUNTIME) && !defined(NAM_UTILITIES)
COLD int engine_loop(int action) { (void)action; return -2; }
COLD int engine_loop_save(unsigned n) { (void)n; return -1; }
COLD int engine_loop_load(unsigned n) { (void)n; return -1; }
COLD void engine_loop_poll(void) {}
COLD void engine_loop_level(unsigned pct) { (void)pct; }
COLD void engine_loop_arm(void) {}
COLD void engine_loop_task(void) {}
int engine_loop_busy(void) { return 0; }
int engine_loop_writing(void) { return 0; }
#else
COLD int engine_loop(int action) { return looper_cmd(&s_loop, action); }
COLD int engine_loop_save(unsigned n) { return looper_save(&s_loop, n); }
COLD int engine_loop_load(unsigned n) { return looper_load(&s_loop, n); }
COLD void engine_loop_poll(void) { looper_poll(&s_loop); }
COLD void engine_loop_level(unsigned pct) { looper_set_level(&s_loop, pct); }
COLD void engine_loop_arm(void) { ls_arm(&s_ls); }
COLD void engine_loop_task(void) { ls_task(&s_ls); }
int engine_loop_busy(void) { return ls_busy(&s_ls); }
int engine_loop_writing(void) { return looper_writing(&s_loop); }
#endif
COLD void engine_loop_info(looper_info_t *out) { looper_info(&s_loop, out); }
COLD void engine_loop_stats(engine_loop_stats_t *out)
{
    ls_info(&s_ls, &out->store);
    out->io = &s_lio;
    out->cut = s_loop.cut;
}

void engine_levels(float out[3])
{
    for (unsigned i = 0; i < 3; i++) {
        out[i] = s_level[i];
        s_level[i] = 0.0f;
    }
}

float engine_input_peak(void)
{
    float p = s_in_peak;
    s_in_peak = 0.0f;
    return p;
}

bool engine_tuner_poll(tuner_result_t *out)
{
#if defined(NAM_RUNTIME) && !defined(NAM_UTILITIES)
    /* This profile has no tuner. Keep its cold DSP out of every callback path,
     * independently of compiler inlining/dead-code decisions. */
    (void)out;
    return false;
#else
    if (!tuner_poll(&s_tuner, &s_tuner_result)) return false;
    if (out) *out = s_tuner_result;
    return true;
#endif
}
void engine_tuner_latest(tuner_result_t *out) { *out = s_tuner_result; }
void tuner_service(void) { flash_pump(); }
drums_t *engine_drums(void) { return &s_drums; }
struct eq_s *engine_eq(void) { return &s_eq; }

COLD void engine_get_stats(engine_stats_t *out)
{
    *out = s_stats;
}

void engine_set_gain_db(float db)
{
    s_gain_db = db;
    gain_set(&s_gain, dsp_db_to_gain(db));
}

float engine_get_gain_db(void)
{
    return s_gain_db;
}

void engine_testgen_input(bool on) { s_testgen_in = on; }
void engine_set_dither(bool on)
{
    s_outq.dither = on;
    usb_audio_set_dither(on);
}
bool engine_get_dither(void) { return s_outq.dither != 0; }
void engine_set_usb_route(int route) { s_usb_route = route; }
int engine_get_usb_route(void) { return s_usb_route; }

COLD void engine_cycles(uint32_t *avg, uint32_t *max, uint32_t *budget)
{
    *avg = s_cyc_n ? s_cyc_sum / s_cyc_n : 0;
    *max = s_cyc_max;
    *budget = (uint32_t)((uint64_t)SystemCoreClock * ENGINE_FRAMES / AUDIO_FS);
    s_cyc_sum = s_cyc_n = s_cyc_max = 0;
}

COLD void engine_profile(void)
{
    static const char *const names[P_COUNT] = {
        "in", "tuner", "gate", "comp", "amp", "cab", "eq", "mod", "delay", "reverb", "loop",
        "mix", "drums", "usb-in", "out",
    };
    uint32_t n = s_prof_n ? s_prof_n : 1u;
    for (int i = 0; i < P_COUNT; i++) {
        log_printf("prof %s %lu cycles/block\r\n", names[i], (unsigned long)(s_prof[i] / n));
        s_prof[i] = 0;
    }
    log_printf("prof over %lu blocks (budget %lu)\r\n", (unsigned long)s_prof_n,
               (unsigned long)((uint64_t)SystemCoreClock * ENGINE_FRAMES / AUDIO_FS));
    s_prof_n = 0;
}

void engine_set_testgen(int mode, float amp, float freq)
{
    testgen_set(&s_testgen, (testgen_mode_t)mode, amp, freq);
}

void engine_set_mute(bool mute)
{
    s_mute = mute;
    codec_mute(s_mute || s_fault_mute);
}

bool engine_get_mute(void)
{
    return s_mute || s_fault_mute;
}

void engine_set_meters(bool on)
{
    s_meters = on;
}

void engine_drop_tx(uint32_t blocks)
{
    s_drop_tx_blocks = blocks;
}

static void check_sai_faults(void)
{
    uint32_t rx = SAI_RxGetStatusFlag(SAI1);
    uint32_t tx = SAI_TxGetStatusFlag(SAI1);
    if ((rx & kSAI_FIFOErrorFlag) != 0u || (tx & kSAI_FIFOErrorFlag) != 0u) {
        s_stats.dma_errors++;
        SAI_RxClearStatusFlags(SAI1, kSAI_FIFOErrorFlag);
        SAI_TxClearStatusFlags(SAI1, kSAI_FIFOErrorFlag);
        s_fault_ms = tusb_time_millis_api();
        if (!s_fault_mute) {
            s_fault_mute = true;
            codec_mute(true);
        }
    } else if (s_fault_mute && tusb_time_millis_api() - s_fault_ms >= FAULT_MUTE_MS) {
        /* A fault used to mute for good; start-up underruns left the pedal
         * silent. Release after FAULT_MUTE_MS without a new fault. */
        s_fault_mute = false;
        codec_mute(s_mute);
    }
}

static void update_meters(const dsp_block_t *b, size_t n)
{
    float peak0 = 0.0f, peak1 = 0.0f;
    for (size_t i = 0; i < n; i++) {
        float a = b->data[0][i], c = b->data[1][i];
        if (a < 0) a = -a;
        if (c < 0) c = -c;
        if (a > peak0) peak0 = a;
        if (c > peak1) peak1 = c;
    }
    uint32_t now = tusb_time_millis_api();
    if (now - s_meter_last_ms >= 1000u) {
        s_meter_last_ms = now;
        g_meter_peak[0] = peak0;
        g_meter_peak[1] = peak1;
    }
}

/* Everything is paced by the codec ADC (SAI RX): each block of n input
 * frames yields exactly n output frames = processed input + host playback.
 * (The first version also pushed a 64-frame monitor block on every main-loop
 * pass, paced by the CPU: the DAC ring sat full, the processed signal was
 * dropped, and the insert counter ran away. Seen on the pedal 2026-09-27.) */
void engine_task(void)
{
    int16_t in[ENGINE_FRAMES * 2];
    int16_t play[ENGINE_FRAMES * 2];
    int16_t out[ENGINE_FRAMES * 2];

    check_sai_faults();

    /* Whole blocks only (audio/sai_ring.h): the chain always runs n =
     * DSP_BLOCK. No block yet: the main loop comes back. */
    if (!sai_pull_block(in)) return;
    const size_t n = ENGINE_FRAMES;
    for (size_t i = 0; i < n; i++) {
        s_block.data[0][i] = (float)in[i * 2 + 0] * (1.0f / 32768.0f);
        s_block.data[1][i] = (float)in[i * 2 + 1] * (1.0f / 32768.0f);
    }
    /* The stock feeds the chain and the tuner with L + R of the instrument
     * ADC; into the chain times the input gain (S+0x1a). At the default
     * 0 dB that is x 0.9999702 (a unity gain whose smoother stalls there -
     * needed for bit parity, tests/test_stock_dsp_parity.py). */
    uint32_t t0 = DWT->CYCCNT;
    s_prof_t = t0;
    /* Host playback, resampled to the codec clock (audio/drift.h), only
     * while the host streams. Pulled here, in the same block as the capture
     * push: `usb in|mix` adds no block latency (docs/AUDIO_PATH.md). */
    if (usb_audio_playing()) {
        (void)usb_audio_pull_rs(&s_rs, play, n, MAX_RING_FILL, &s_stats.fifo_inserts,
                                &s_stats.fifo_drops);
    } else {
        memset(play, 0, n * 2 * sizeof play[0]);
        drift_rs_init(&s_rs, (float)AUDIO_FS);   /* the next stream starts fresh */
    }
    if (s_usb_route != ENGINE_USB_OUT) {   /* reamping: playback into the chain */
        drift_play_to_input(s_block.data[0], s_block.data[1], play, n,
                            s_usb_route == ENGINE_USB_IN);
        memset(play, 0, n * 2 * sizeof play[0]);   /* not also dry into the DAC */
    }
    float x[ENGINE_FRAMES];
    if (s_testgen_in && s_testgen.mode != TESTGEN_OFF) {   /* test signal into the chain */
        memset(&s_block, 0, sizeof s_block);
        testgen_process(&s_testgen, &s_block, n);
        for (size_t i = 0; i < n; i++) s_block.data[1][i] = 0.0f;   /* mono source on L */
    }
    float pk = 0.0f;
    for (size_t i = 0; i < n; i++) {
        x[i] = s_block.data[0][i] + s_block.data[1][i];
        float a = x[i] < 0.0f ? -x[i] : x[i];
        if (a > pk) pk = a;
    }
    if (pk > s_in_peak) s_in_peak = pk;
    if (pk > s_level[0]) s_level[0] = pk;
    PROF(P_IN);
#if !defined(NAM_RUNTIME) || defined(NAM_UTILITIES)
    tuner_feed(&s_tuner, x, n);
#endif
    PROF(P_TUNER);
    for (size_t i = 0; i < n; i++) x[i] *= dsp_knob_next(&s_in_gain);
    /* stock chain (ITCM 0x7b60): gate -> comp -> amp -> cab -> mod -> reverb;
     * our EQ goes between cab and mod, our delay between mod and reverb
     * (off: the stock chain exactly) */
    if (s_gate_en) gate_process(&s_gate, x, (unsigned)n);
    PROF(P_GATE);
    if (s_comp_en) comp_process(&s_comp, x, (unsigned)n);
    PROF(P_COMP);
#ifdef NAM_RUNTIME
    /* the FX block before the NAMs (counted in the comp stage) */
    if (s_fx_on && !s_fx_post) fx_pitch_process(&s_fx_pitch, x, (unsigned)n);
    if (s_nam2_slot && !s_nam_loading) {
        /* the second NAM (pre): gain and level glide over the block */
        float g = s_nam2_gain, l = s_nam2_level;
        float dg = (s_nam2_gain_to - g) / (float)n, dl = (s_nam2_level_to - l) / (float)n;
        for (size_t i = 0; i < n; i++) x[i] *= (g += dg);
        if (nam_a2_process(&s_arena.nam, x, (unsigned)n)) {
            s_nam2_slot = 0;
            memset(x, 0, sizeof x);
            s_stats.dsp_resets++;
        }
        for (size_t i = 0; i < n; i++) {
            if (s_nam2_fade < 1.0f) s_nam2_fade += 1.0f/256.0f;
            x[i] *= (l += dl) * s_nam2_fade;
        }
        s_nam2_gain = g;
        s_nam2_level = l;
    }
    if (s_nam_loading) memset(x, 0, sizeof x);
    else if (s_nam_slot && s_amp_en) {
        nam_tone_pre(&s_nam_tone, x, (unsigned)n);
        float npk = s_level[1];
        for (size_t i = 0; i < n; i++) {
            float a = x[i] < 0.0f ? -x[i] : x[i];
            if (a > npk) npk = a;
        }
        s_level[1] = npk;
        if (nam_a2_process(&s_nam, x, (unsigned)n)) {
            s_nam_slot = 0;
            memset(x, 0, sizeof x);
            s_stats.dsp_resets++;
        }
        nam_tone_post(&s_nam_tone, x, (unsigned)n);
        for (unsigned i=0; i<n; i++) {
            if (s_nam_fade < 1.0f) s_nam_fade += 1.0f/256.0f;
            x[i] *= s_nam_fade;
        }
    }
#else
    if (s_amp_en) amp_process(&s_amp, x, (unsigned)n);
#endif
    PROF(P_AMP);
#if !defined(NAM_RUNTIME) || defined(NAM_UTILITIES)
    if (s_cab_en && !s_cab_bypass) cab_process(&s_cab, x, (unsigned)n);
#endif
    PROF(P_CAB);
    eq_process(&s_eq, x, (unsigned)n);   /* returns at once when off or flat */
#ifdef NAM_RUNTIME
    /* the FX block after the cabinet and EQ (counted in the EQ stage) */
    if (s_fx_on && s_fx_post) fx_pitch_process(&s_fx_pitch, x, (unsigned)n);
#endif
    PROF(P_EQ);
#if !defined(NAM_RUNTIME) || defined(NAM_UTILITIES)
    if (s_mod_en) mod_process(&s_mod, x, (unsigned)n);
#endif
    PROF(P_MOD);
    if (s_dly_en) delay_process(&s_dly, x, (unsigned)n);
    PROF(P_DELAY);
    float xl[ENGINE_FRAMES], xr[ENGINE_FRAMES];
#if !defined(NAM_RUNTIME) || defined(NAM_UTILITIES)
    if (s_rev_en) reverb_process(&s_rev, x, xl, xr, (unsigned)n);   /* mono in, L/R out */
    else
#endif
    { memcpy(xl, x, n * sizeof x[0]); memcpy(xr, x, n * sizeof x[0]); }
#ifdef NAM_RUNTIME
    if (s_nam_loading) { memset(xl, 0, sizeof xl); memset(xr, 0, sizeof xr); }
#endif
    PROF(P_REVERB);
    /* Never get stuck silent: one NaN/inf in a filter state keeps a chain
     * outputting NaN (which reaches the DAC as 0). The main loop resets the
     * DSP state and re-applies the preset; silence until then. */
    if (s_reset_pending) { memset(xl, 0, sizeof xl); memset(xr, 0, sizeof xr); }
    for (size_t i = 0; i < n; i++) {
        if (!(xl[i] > -1e6f && xl[i] < 1e6f) || !(xr[i] > -1e6f && xr[i] < 1e6f)) {
            s_reset_pending = true;
            memset(xl, 0, sizeof xl);
            memset(xr, 0, sizeof xr);
            s_stats.dsp_resets++;
            break;
        }
    }
    /* the looper: records the chain (mono), plays into both sides */
#if !defined(NAM_RUNTIME) || defined(NAM_UTILITIES)
    looper_process(&s_loop, xl, xr, (unsigned)n);
#endif
    PROF(P_LOOP);
    float btl[ENGINE_FRAMES] = {0}, btr[ENGINE_FRAMES] = {0};
    size_t nbt = 0;
#if !defined(NAM_RUNTIME) || defined(NAM_UTILITIES)
    /* Bluetooth audio in. SAI3 runs in every profile at 44.1 kHz (the module
     * plays its stream at our I2S clock without resampling: clocked at 48 kHz
     * it played 1.088x fast); bt_audio_pull resamples to AUDIO_FS. The base
     * restricted runtime just never pulls the ring. */
    nbt = bt_audio_pull(btl, btr, n);
#endif
    for (size_t i = nbt; i < n; i++) btl[i] = btr[i] = 0.0f;
    for (size_t i = 0; i < n; i++) {
        s_master += 0.001f * (s_master_target - s_master);   /* stock: smoothed master */
        float g = s_tuner_on && s_tuner_mute ? 0.0f : s_master;   /* stock: S+0x2e mutes the tuner */
        /* stock mix: out = chain*master + BT*master*1.3 (capture: + BT) */
        s_block.data[0][i] = xl[i] * g + btl[i] * g * 1.3f;
        s_block.data[1][i] = xr[i] * g + btr[i] * g * 1.3f;
    }
    gain_process(&s_gain, &s_block, n);                         /* console `gain` */
    if (s_testgen.mode != TESTGEN_OFF && !s_testgen_in) {
        testgen_process(&s_testgen, &s_block, n);
    }
    if (s_meters) {
        update_meters(&s_block, n);
    }
    PROF(P_MIX);

    /* Drums before the capture tap: the stock leaves them out of the USB
     * recording; a user playing along wants them in (better than stock). */
#if !defined(NAM_RUNTIME) || defined(NAM_UTILITIES)
    if (!s_tuner_on) drums_process_stereo(&s_drums, s_block.data[0], s_block.data[1], n);
#endif
    PROF(P_DRUMS);

    /* USB capture: chain + Bluetooth audio + drums. */
    {
        float fb[ENGINE_FRAMES * 2];
        for (size_t i = 0; i < n; i++) {
            fb[i * 2 + 0] = s_block.data[0][i];
            fb[i * 2 + 1] = s_block.data[1][i];
        }
        usb_audio_push(fb, n);
    }
    PROF(P_USB_IN);

    float opk = s_level[2];
    for (size_t i = 0; i < n; i++) {
        float l = s_block.data[0][i] + (float)play[i * 2 + 0] * (1.0f / 32768.0f);
        float r = s_block.data[1][i] + (float)play[i * 2 + 1] * (1.0f / 32768.0f);
        float al = l < 0.0f ? -l : l, ar = r < 0.0f ? -r : r;
        if (al > opk) opk = al;
        if (ar > opk) opk = ar;
        /* stock output clip */
        if (l > 0.95f) l = 0.95f; else if (l < -0.95f) l = -0.95f;
        if (r > 0.95f) r = 0.95f; else if (r < -0.95f) r = -0.95f;
        out[i * 2 + 0] = outq_sample(&s_outq, l);   /* rounded (v0.9.1: truncated) */
        out[i * 2 + 1] = outq_sample(&s_outq, r);
    }
    s_level[2] = opk;
    PROF(P_OUT);
    s_prof_n++;
    uint32_t dt = DWT->CYCCNT - t0;
    s_cyc_sum += dt;
    s_cyc_n++;
    if (dt > s_cyc_max) s_cyc_max = dt;
    if (s_drop_tx_blocks != 0) {
        s_drop_tx_blocks--; /* `x` underrun check: skip the refill */
    } else if (!sai_push_block(out, SAI_TX_TARGET_FILL)) {
        s_stats.latency_skips++;
    }
}

#endif /* ENGINE_HOST_TEST */
