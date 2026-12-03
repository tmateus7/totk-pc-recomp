// Adapted from MacNativeGames games/totk/runtime/audio_mixer.c @ b75be8c (MIT, Copyright (c) 2026 MacNativeGames
// contributors): the mixing stage (voice decode and resampling, splitters, mixes, effects, sinks) and the IAudioDevice
// service. The CoreAudio output is replaced by SDL3 audio. Effect algorithms follow
// Ryujinx.Audio (MIT, Copyright (c) Ryujinx Team and Contributors).
//
// Per 5 ms frame the render thread (audren.c, renderer lock held) decodes every started voice (PCM8/16/24/32, float,
// DSP-ADPCM) along the sample path the voice clock consumes, resamples it linearly, runs the voice biquads, scales it
// into its destination mix, folds the submixes, runs the mix effects and writes the device sink's mix (stereo, or 5.1
// with TOTK_AUDIO_CHANNELS, output_channels) into a single-producer single-consumer ring. The SDL audio thread drains
// that ring without taking any lock: an empty ring
// plays silence and never blocks the render thread or the guest. TOTK_AUDIO=none (or TOTK_AUDIO_OFF) mixes without a
// device; TOTK_AUDIO_PREFILL_MS (0..500, default 20, 60 on Linux) is the queued audio the output waits for after start or underrun.
// The device's clock paces the render thread, as the audio hardware paces the Switch's DSP (audio_mixer_pace_ns): a
// frame is rendered when the ring holds less than the output target, max(prefill, two device periods), so the queue and
// the delay from the game to the speakers stay there and the host and device clocks cannot drift apart. LASRecomp and
// SavageWindRecomp pace their renderers by the SDL stream the same way. Without a device, while the renderer is
// stopped and while the device takes nothing (a stall), the render thread keeps real time on its own timer; what piled
// up meanwhile is skipped on the SDL thread once the device resumes (more than QUEUE_SLACK_MS above the target plus the
// device's request), as MacNativeGames' audio_mixer.c trims its ring after a device stall.
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "cfg.h"
#include "audio_effects.h"
#include "audio_reverb.h"
#include "audio_cat.h"
#include "audren.h"
#include "host.h"
#include "input.h"
#include "ipc.h"
#include "sysinfo.h"
#include "totk_trigger.h"
#ifdef _WIN32
#include "renhdrum_recomp_bridge.h"
#endif

#define MAX_FRAME 1024
#define RING_FRAMES 16384            // output frames, about 340 ms at 48 kHz
#define OUT_MAX 6                    // output channels at most: 5.1
#define QUEUE_SLACK_MS 40            // queued audio above the target plus the device's request that ring_pull skips
#define STALL_MS 50                  // the device took nothing this long (at least 4 periods): the timer paces
#define SPLITTER_UNUSED 0xffffffffu
#define dm_guest_write_prepare(p, n) ((void)(p), (void)(n))   // guest memory is plain host memory on Windows

typedef struct { float vol[24]; int32_t dest; uint8_t used; AudrenBiquadFloat biquads[2]; float state[2][2]; } SplitDest;
typedef struct { int32_t ndest; int32_t *ids; } SplitInfo;
typedef struct {
    Reverb3d *reverb; Reverb3dParam param; int pending;
    float *delay, detector[6], compression[6], peak[6], minimum[6]; int position[6], delay_max, channels;
    AudioEffectDsp *dsp; unsigned type; uint8_t wire[160];
    float biquad_z[6][2], numerator[3], denominator[2]; uint8_t biquad_channels;
} EffectState;
typedef struct Mixer {
    float *buf; int nbuf, frame;
    int *offset;                                   // first mix buffer of each mix id
    SplitInfo *split; int nsplit; SplitDest *dest; int ndest;
    SDL_AudioStream *stream; int device_ok, rate;  // stream: output_open's, then the output worker's alone
    SDL_AudioDeviceID open_id, failed_id;          // the device the stream plays on; the last one that failed to open
    PlatThread *worker; PlatEvent wake;            // output_worker, NULL until a device is chosen; wake: a cfg change
    _Atomic int worker_quit; unsigned watch_ver;   // watch_ver: the render thread's last cfg_version (output_watch)
    int channels;                                  // output channels, 2 or 6 (output_channels)
    float ring[RING_FRAMES * OUT_MAX];
    _Atomic uint64_t wr, rd, underruns, overruns, missing_frames, callback_frames, callback_nonzero, skipped_frames;
    _Atomic int playing; int ready;                // ready: the callback's own state
    int target, period;                            // output target and device period, frames (output_open)
    uint64_t stall_ns;
    _Atomic uint64_t pulled_ns;                    // kern_now_ns of the device's last request, 0 before the first
    _Atomic uint64_t flush_until; _Atomic unsigned stop_epoch; unsigned callback_epoch;
    EffectState *effect; int *effect_order; unsigned effect_reported;
    uint64_t *sink_address; uint32_t *sink_size, *sink_offset, *sink_old, *sink_written;
    unsigned reported;                             // one-time reports
    float voice_scratch[6][MAX_FRAME], filter_scratch[MAX_FRAME], output_scratch[MAX_FRAME * OUT_MAX];
    double level_sum, level_peak; uint64_t level_count, level_frames; int first_sound_logged;
    int prefill;                                   // render blocks
} Mixer;

static _Atomic float device_volume = 1.0f;

// TOTK_VOLUME: the player's volume in percent (0..100) on top of the game's own; a live setting (the
// menu), parsed again when cfg_version changes. Render thread only.
static float host_volume(void) {
    static float v = 1.0f;
    static unsigned seen = ~0u;
    unsigned ver = cfg_version();
    if (ver == seen) return v;
    seen = ver;
    double pct = cfg_double("TOTK_VOLUME");
    v = (float)((pct < 0 ? 0 : pct > 100 ? 100 : pct) / 100);
    return v;
}

// TOTK_VOLUME_MUSIC / _SFX / _VOICE: per-category volumes in percent on top of TOTK_VOLUME, live like it. Render thread
// only.
static float category_volume(int cat) {
    static const char *const names[4] = {NULL, "TOTK_VOLUME_MUSIC", "TOTK_VOLUME_SFX", "TOTK_VOLUME_VOICE"};
    static float v[4] = {1, 1, 1, 1};
    static unsigned seen = ~0u;
    unsigned ver = cfg_version();
    if (ver != seen) {
        seen = ver;
        for (int k = 1; k < 4; k++) {
            double pct = cfg_double(names[k]);
            v[k] = (float)((pct < 0 ? 0 : pct > 100 ? 100 : pct) / 100);
        }
    }
    return v[cat >= AUDIO_CAT_MUSIC && cat <= AUDIO_CAT_VOICE ? cat : AUDIO_CAT_SFX];
}

// What the voice plays (audio_cat.c): an ADPCM voice by its coefficient table, any voice by the newest loaded or decoded
// range holding its current wave buffer, else effects. Kept per voice until it moves to another buffer or table, so a
// table lookup runs once per wave buffer, not once per frame. The counts feed category_report.
static uint64_t cat_counts[4], cat_by_coef, cat_by_range, cat_ns;
static int voice_category(ServerVoice *v) {
    uint64_t addr = v->buffers[v->index].address, extra = v->in.extra_address;
    if (v->cat && v->cat_address == addr && v->cat_extra == extra) return v->cat;
    uint64_t t0 = kern_now_ns();
    int cat = AUDIO_CAT_UNKNOWN;
    if (v->in.sample_format == FMT_ADPCM) cat = audio_cat_lookup_coef(extra, v->in.extra_size);
    if (cat != AUDIO_CAT_UNKNOWN) cat_by_coef++;
    else if ((cat = audio_cat_lookup(addr)) != AUDIO_CAT_UNKNOWN) cat_by_range++;
    else cat = AUDIO_CAT_SFX;
    cat_counts[cat]++;
    v->cat = (uint8_t)cat;
    v->cat_address = addr;
    v->cat_extra = extra;
    cat_ns += kern_now_ns() - t0;
    return cat;
}

// While a category volume is set, once a minute: how the wave buffers played were classified and what it cost.
static void category_report(void) {
    static uint64_t next;
    uint64_t now = kern_now_ns();
    if (!next) next = now + 60000000000ull;
    if (now < next) return;
    next = now + 60000000000ull;
    uint64_t n = cat_counts[AUDIO_CAT_MUSIC] + cat_counts[AUDIO_CAT_SFX] + cat_counts[AUDIO_CAT_VOICE];
    rt_log("audio: categories over the last minute: %llu wave buffers, music %llu, sfx %llu, voice %llu; by coefficients "
           "%llu, by address %llu, unmatched (played as sfx) %llu; %.1f us classifying",
           (unsigned long long)n, (unsigned long long)cat_counts[AUDIO_CAT_MUSIC],
           (unsigned long long)cat_counts[AUDIO_CAT_SFX], (unsigned long long)cat_counts[AUDIO_CAT_VOICE],
           (unsigned long long)cat_by_coef, (unsigned long long)cat_by_range,
           (unsigned long long)(n - cat_by_coef - cat_by_range), cat_ns / 1000.0);
    audio_cat_log_tables();
    memset(cat_counts, 0, sizeof cat_counts);
    cat_by_coef = cat_by_range = cat_ns = 0;
}

#ifdef _WIN32
#define RH_SND_LOG_CAP 4096
typedef struct {
    uint32_t crc;
    uint64_t count;
    uint8_t cls;
} RhSndLogEntry;

static PlatMutex rh_log_lock = PLAT_MUTEX_INIT;
static RhSndLogEntry rh_log_entries[RH_SND_LOG_CAP];
static int rh_log_entry_n;
static uint64_t rh_log_pushed_frames;
static uint64_t rh_log_class_counts[16];
static int rh_log_env = -1;
static int rh_log_atexit_set;
static int rh_log_reported_any;
static int rh_log_snd_lines;
static _Atomic uint64_t g_blood_moon_ns;

uint64_t audio_mixer_blood_moon_ns(void) { return atomic_load_explicit(&g_blood_moon_ns, memory_order_acquire); }

static const char *rh_class_name(int cls) {
    switch (cls) {
    case RENHDRUM_SND_DEVICE: return "DEVICE";
    case RENHDRUM_SND_WEAPON: return "WEAPON";
    case RENHDRUM_SND_HIT: return "HIT";
    case RENHDRUM_SND_PICKUP: return "PICKUP";
    case RENHDRUM_SND_UI: return "UI";
    case RENHDRUM_SND_ALERT: return "ALERT";
    case RENHDRUM_SND_ENV: return "ENV";
    case RENHDRUM_SND_INSTRUMENT: return "INSTRUMENT";
    case RENHDRUM_SND_RACE: return "RACE";
    case RENHDRUM_SND_DRIFT: return "DRIFT";
    default: return "NONE";
    }
}

static int rh_snd_log_enabled(void) {
    if (rh_log_env < 0) {
        const char *e = getenv("TOTK_RH_SND_LOG");
        rh_log_env = (e && !strcmp(e, "2")) ? 2 : (e && !strcmp(e, "1")) ? 1 : 0;
    }
    return rh_log_env;
}

static int rh_snd_entry_cmp(const void *a, const void *b) {
    const RhSndLogEntry *ea = a, *eb = b;
    if (eb->count > ea->count) return 1;
    if (eb->count < ea->count) return -1;
    if (ea->crc < eb->crc) return -1;
    if (ea->crc > eb->crc) return 1;
    return 0;
}

static void rh_snd_write_file(void) {
    if (!rh_snd_log_enabled()) return;
    static RhSndLogEntry snap[RH_SND_LOG_CAP];
    int n = 0;
    plat_mutex_lock(&rh_log_lock);
    n = rh_log_entry_n;
    if (n > 0) memcpy(snap, rh_log_entries, (size_t)n * sizeof snap[0]);
    plat_mutex_unlock(&rh_log_lock);

    qsort(snap, (size_t)n, sizeof snap[0], rh_snd_entry_cmp);

    char dir[PLAT_PATH_MAX * 3];
    char path[PLAT_PATH_MAX * 3 + 32];
    if (sysinfo_log_folder(dir, sizeof dir))
        snprintf(path, sizeof path, "%s/rh-sounds.txt", dir);
    else
        snprintf(path, sizeof path, "rh-sounds.txt");

    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < n; i++) {
        char name[256];
        if (rh_sound_name_of(snap[i].crc, name, sizeof name) <= 0 || !name[0])
            snprintf(name, sizeof name, "crc_%08x", snap[i].crc);
        fprintf(f, "%llu  %s  %s\n", (unsigned long long)snap[i].count, name, rh_class_name(snap[i].cls));
    }
    fclose(f);
}

static void rh_snd_log_report_locked(void) {
    rt_log("rh audio: pushed %llu frames, voices by class NONE=%llu DEVICE=%llu WEAPON=%llu HIT=%llu PICKUP=%llu "
           "UI=%llu ALERT=%llu ENV=%llu INSTRUMENT=%llu RACE=%llu DRIFT=%llu",
           (unsigned long long)rh_log_pushed_frames,
           (unsigned long long)rh_log_class_counts[RENHDRUM_SND_NONE],
           (unsigned long long)rh_log_class_counts[RENHDRUM_SND_DEVICE],
           (unsigned long long)rh_log_class_counts[RENHDRUM_SND_WEAPON],
           (unsigned long long)rh_log_class_counts[RENHDRUM_SND_HIT],
           (unsigned long long)rh_log_class_counts[RENHDRUM_SND_PICKUP],
           (unsigned long long)rh_log_class_counts[RENHDRUM_SND_UI],
           (unsigned long long)rh_log_class_counts[RENHDRUM_SND_ALERT],
           (unsigned long long)rh_log_class_counts[RENHDRUM_SND_ENV],
           (unsigned long long)rh_log_class_counts[RENHDRUM_SND_INSTRUMENT],
           (unsigned long long)rh_log_class_counts[RENHDRUM_SND_RACE],
           (unsigned long long)rh_log_class_counts[RENHDRUM_SND_DRIFT]);
    rh_log_pushed_frames = 0;
    memset(rh_log_class_counts, 0, sizeof rh_log_class_counts);
    rh_log_reported_any = 1;
}

static void rh_snd_on_exit(void) {
    if (!rh_snd_log_enabled()) return;
    static _Atomic int flushed;
    if (atomic_exchange_explicit(&flushed, 1, memory_order_acq_rel)) return;
    plat_mutex_lock(&rh_log_lock);
    if (!rh_log_reported_any || rh_log_pushed_frames > 0) rh_snd_log_report_locked();
    plat_mutex_unlock(&rh_log_lock);
    rh_snd_write_file();
}

void audio_mixer_rh_flush(void) {
    rh_snd_on_exit();
}

static void rh_snd_record_play(uint32_t crc, const char *name, int cls, float near, int pad) {
    int mode = rh_snd_log_enabled();
    if (!mode) return;
    int emit_snd = 0;
    plat_mutex_lock(&rh_log_lock);
    if (!rh_log_atexit_set) {
        rh_log_atexit_set = 1;
        atexit(rh_snd_on_exit);
    }
    if (cls >= 0 && cls < 16) rh_log_class_counts[cls]++;
    if (crc != 0) {
        int found = 0;
        for (int i = 0; i < rh_log_entry_n; i++) {
            if (rh_log_entries[i].crc == crc) {
                rh_log_entries[i].count++;
                rh_log_entries[i].cls = (uint8_t)cls;
                found = 1;
                break;
            }
        }
        if (!found && rh_log_entry_n < RH_SND_LOG_CAP) {
            rh_log_entries[rh_log_entry_n++] = (RhSndLogEntry){.crc = crc, .count = 1, .cls = (uint8_t)cls};
        }
        if (mode >= 2 && rh_log_snd_lines < 20000) {
            rh_log_snd_lines++;
            emit_snd = 1;
        }
    }
    plat_mutex_unlock(&rh_log_lock);
    if (emit_snd) {
        char fallback[32];
        const char *display_name = (name && name[0]) ? name : (snprintf(fallback, sizeof fallback, "crc_%08x", crc), fallback);
        uint64_t now = kern_now_ns();
        uint64_t base = rt_guest_start_ns;
        uint64_t ms = (base && now >= base) ? (now - base) / 1000000ull : 0;
        rt_log("rh snd: %llu %s near=%.2f pad=%d", (unsigned long long)ms, display_name, near, pad);
    }
}

static void rh_audio_report_tick(void) {
    if (!rh_snd_log_enabled()) return;
    static uint64_t next;
    uint64_t now = kern_now_ns();
    if (!next) {
        plat_mutex_lock(&rh_log_lock);
        if (!rh_log_atexit_set) {
            rh_log_atexit_set = 1;
            atexit(rh_snd_on_exit);
        }
        plat_mutex_unlock(&rh_log_lock);
        next = now + 60000000000ull;
        return;
    }
    if (now < next) return;
    next = now + 60000000000ull;
    plat_mutex_lock(&rh_log_lock);
    rh_snd_log_report_locked();
    plat_mutex_unlock(&rh_log_lock);
    rh_snd_write_file();
}

static float vcm_clampf(float x, float lo, float hi) {
    return x < lo ? lo : x > hi ? hi : x;
}

typedef struct {
    /* Live explosion PCM 2-band (35-130 Hz low, 130-450 Hz mid) stereo tracker */
    float exp_hp40_x[2], exp_hp40_y[2];
    float exp_lp120_1[2];
    float exp_hp120_x[2], exp_hp120_y[2];
    float exp_lp450_1[2];
    float exp_prev_low[2], exp_prev_mid[2];
    float exp_env_l[2], exp_env_h[2];
    float exp_hz_l, exp_hz_h;
    int exp_live;

    int exp_blast_active;
    float exp_blast_t, exp_blast_dur;
    float exp_blast_amp, exp_blast_l, exp_blast_r;
    uint64_t exp_blast_last_ns;

    int imp_active, imp_kind;
    float imp_t, imp_dur;
    float imp_al0, imp_fl0, imp_fl1, imp_tau_l;
    float imp_ah0, imp_fh0, imp_fh1, imp_tau_h;
    float imp_l, imp_r;
    uint64_t imp_last_ns[16];
    uint64_t foliage_guard_ns;

    int swing_pending;
    float swing_delay_t;
    float swing_near, swing_l, swing_r;
    uint64_t swing_last_ns;
    uint64_t hit_last_ns;
    int swing_hit_merged;

    /* Stage 2C: footsteps, landings, sound-driven shield surf & organic rain */
    int loco_active, loco_kind;
    float loco_t, loco_dur;
    float loco_al0, loco_fl0, loco_fl1, loco_tau_l;
    float loco_ah0, loco_fh0, loco_fh1, loco_tau_h;
    float loco_l, loco_r;
    uint64_t step_last_ns, land_last_ns, water_last_ns;
    int step_alt, step_last_side, last_ground_mat, water_last_deep;
    int water_alt, water_last_side;
    int prev_verb_land, land_fb_pending;
    uint64_t land_fb_due_ns;
    float water_pcm_env;

    float surf_env, surf_edge_env;
    int surf_mat, surf_live;

    float rain_env;
    uint32_t rain_rng;
    float rain_drop_a[2], rain_drop_f[2];
    int rain_live;

    /* Stage 2D: Ultrahand, Horse Riding, Paraglider, Freefall/Dive, Climbing */
    uint64_t uh_last_ns, horse_last_ns, horse_spur_ns, glide_pop_ns, climb_last_ns, real_air_ns;
    int horse_alt, climb_alt;
    float uh_hum_env, glide_wind_env, glide_phase;
    float fall_env, dive_env, fall_phase;
    int uh_hum_live, glide_wind_live, fall_live;

    int vcm_pushed;
} CombatVcmSynth;

static CombatVcmSynth g_combat_vcm = {.exp_hz_l = 65.0f, .exp_hz_h = 220.0f, .last_ground_mat = AUDIO_MAT_MED,
                                      .rain_rng = 0x51a7b3c9u};

static _Atomic uint64_t g_surf_snd_ns;
static _Atomic int g_surf_snd_mat;
static _Atomic int g_surf_snd_edge;
static _Atomic int g_surf_snd_lvl_milli;

int audio_mixer_surf_telemetry(uint64_t now_ns, int *out_mat, int *out_edge, float *out_level) {
    uint64_t at = atomic_load_explicit(&g_surf_snd_ns, memory_order_acquire);
    if (!at || now_ns < at || now_ns - at > 150000000ull) {
        if (out_mat) *out_mat = AUDIO_MAT_DEFAULT;
        if (out_edge) *out_edge = 0;
        if (out_level) *out_level = 0.0f;
        return 0;
    }
    if (out_mat) *out_mat = atomic_load_explicit(&g_surf_snd_mat, memory_order_acquire);
    if (out_edge) *out_edge = atomic_load_explicit(&g_surf_snd_edge, memory_order_acquire);
    if (out_level) *out_level = (float)atomic_load_explicit(&g_surf_snd_lvl_milli, memory_order_acquire) / 1000.0f;
    return 1;
}

static const char *vcm_kind_name(int kind) {
    switch (kind) {
    case AUDIO_VCM_EXPLOSION: return "EXPLOSION";
    case AUDIO_VCM_SWING: return "SWING";
    case AUDIO_VCM_HIT: return "HIT";
    case AUDIO_VCM_GUARD: return "GUARD";
    case AUDIO_VCM_BREAK: return "BREAK";
    case AUDIO_VCM_HIT_LIGHT: return "HIT_LIGHT";
    case AUDIO_VCM_SURF_FAST: return "SURF_FAST";
    case AUDIO_VCM_SURF_EDGE: return "SURF_EDGE";
    case AUDIO_VCM_STEP_FAST: return "STEP_FAST";
    case AUDIO_VCM_STEP_SLOW: return "STEP_SLOW";
    case AUDIO_VCM_LAND: return "LAND";
    case AUDIO_VCM_RAIN: return "RAIN";
    case AUDIO_VCM_WATER: return "WATER";
    case AUDIO_VCM_STEP_NAKED: return "STEP_NAKED";
    case AUDIO_VCM_WATER_DEEP: return "WATER_DEEP";
    case AUDIO_VCM_UH_GRAB: return "UH_GRAB";
    case AUDIO_VCM_UH_HUM: return "UH_HUM";
    case AUDIO_VCM_UH_GLUE: return "UH_GLUE";
    case AUDIO_VCM_HORSE_STEP: return "HORSE_STEP";
    case AUDIO_VCM_HORSE_SPUR: return "HORSE_SPUR";
    case AUDIO_VCM_GLIDE_POP: return "GLIDE_POP";
    case AUDIO_VCM_GLIDE_WIND: return "GLIDE_WIND";
    case AUDIO_VCM_CLIMB_GRAB: return "CLIMB_GRAB";
    case AUDIO_VCM_DIVE_WIND: return "DIVE_WIND";
    default: return "NONE";
    }
}

static const char *vcm_mat_name(int mat) {
    switch (mat) {
    case AUDIO_MAT_SOFT: return "soft";
    case AUDIO_MAT_MED: return "med";
    case AUDIO_MAT_HARD: return "hard";
    case AUDIO_MAT_WATER: return "water";
    default: return "def";
    }
}

static void combat_vcm_clear_exp_filters(CombatVcmSynth *s) {
    memset(s->exp_hp40_x, 0, sizeof s->exp_hp40_x);
    memset(s->exp_hp40_y, 0, sizeof s->exp_hp40_y);
    memset(s->exp_lp120_1, 0, sizeof s->exp_lp120_1);
    memset(s->exp_hp120_x, 0, sizeof s->exp_hp120_x);
    memset(s->exp_hp120_y, 0, sizeof s->exp_hp120_y);
    memset(s->exp_lp450_1, 0, sizeof s->exp_lp450_1);
    memset(s->exp_prev_low, 0, sizeof s->exp_prev_low);
    memset(s->exp_prev_mid, 0, sizeof s->exp_prev_mid);
    memset(s->exp_env_l, 0, sizeof s->exp_env_l);
    memset(s->exp_env_h, 0, sizeof s->exp_env_h);
    s->exp_hz_l = 65.0f;
    s->exp_hz_h = 220.0f;
    s->exp_live = 0;
}

static void combat_vcm_reset(void) {
    combat_vcm_clear_exp_filters(&g_combat_vcm);
    g_combat_vcm.exp_blast_active = 0;
    g_combat_vcm.imp_active = 0;
    g_combat_vcm.imp_kind = AUDIO_VCM_NONE;
    g_combat_vcm.swing_pending = 0;
    g_combat_vcm.swing_hit_merged = 0;
    g_combat_vcm.loco_active = 0;
    g_combat_vcm.loco_kind = AUDIO_VCM_NONE;
    g_combat_vcm.water_pcm_env = 0.0f;
    g_combat_vcm.water_last_deep = 0;
    g_combat_vcm.water_last_side = 0;
    g_combat_vcm.prev_verb_land = 0;
    g_combat_vcm.land_fb_pending = 0;
    g_combat_vcm.surf_env = 0.0f;
    g_combat_vcm.surf_edge_env = 0.0f;
    g_combat_vcm.surf_live = 0;
    g_combat_vcm.rain_env = 0.0f;
    g_combat_vcm.rain_drop_a[0] = g_combat_vcm.rain_drop_a[1] = 0.0f;
    g_combat_vcm.rain_live = 0;
    g_combat_vcm.uh_hum_env = 0.0f;
    g_combat_vcm.glide_wind_env = 0.0f;
    g_combat_vcm.fall_env = 0.0f;
    g_combat_vcm.dive_env = 0.0f;
    g_combat_vcm.uh_hum_live = 0;
    g_combat_vcm.glide_wind_live = 0;
    g_combat_vcm.fall_live = 0;
    g_combat_vcm.real_air_ns = 0;
    atomic_store_explicit(&g_surf_snd_ns, 0, memory_order_release);
    if (g_combat_vcm.vcm_pushed) {
        rh_audio_vcm_clear();
        g_combat_vcm.vcm_pushed = 0;
    }
}

static void combat_vcm_log_onset(int kind, uint32_t crc, float near, float rms, float l_bal, float r_bal,
                                 uint64_t dt_ms) {
    /* TEMP_RH_VCM_DBG: remove before final build/commit */
    static uint64_t dbg_last_ns;
    static int dbg_count;
    uint64_t now = kern_now_ns();
    if (dbg_count < 160 &&
        (kind == AUDIO_VCM_EXPLOSION || now < dbg_last_ns || now - dbg_last_ns >= 25000000ull)) {
        char nm[256] = "";
        if (crc != 0) rh_sound_name_of(crc, nm, sizeof nm);
        dbg_last_ns = now;
        dbg_count++;
        rt_log("[rh vcm dbg] onset name='%s' crc=%08x vcm=%s near=%.2f rms=%.3f pan=(%.2f,%.2f) dt=%llums",
               nm[0] ? nm : "?", crc, vcm_kind_name(kind), near, rms, l_bal, r_bal,
               (unsigned long long)dt_ms);
    }
}

static void combat_vcm_set_env(CombatVcmSynth *s, int kind, float dur,
                               float al0, float fl0, float fl1, float tau_l,
                               float ah0, float fh0, float fh1, float tau_h,
                               float l_bal, float r_bal) {
    s->imp_active = 1;
    s->imp_kind = kind;
    s->imp_t = 0.0f;
    s->imp_dur = dur;
    s->imp_al0 = al0;
    s->imp_fl0 = fl0; s->imp_fl1 = fl1; s->imp_tau_l = tau_l;
    s->imp_ah0 = ah0;
    s->imp_fh0 = fh0; s->imp_fh1 = fh1; s->imp_tau_h = tau_h;
    s->imp_l = l_bal;
    s->imp_r = r_bal;
}

static void combat_vcm_start_swing(CombatVcmSynth *s, float near, float l_bal, float r_bal) {
    float scale = vcm_clampf(0.55f + 0.45f * near, 0.55f, 1.0f);
    combat_vcm_set_env(s, AUDIO_VCM_SWING, 0.055f,
                       0.12f * scale, 132.0f, 98.0f, 0.032f,
                       0.20f * scale, 248.0f, 175.0f, 0.028f,
                       l_bal, r_bal);
}

static void combat_vcm_arm_explosion(float near, float pan_l, float pan_r,
                                     uint64_t now_ns, uint32_t crc, float rms, uint64_t played) {
    CombatVcmSynth *s = &g_combat_vcm;
    float amp = vcm_clampf((near - 0.12f) / 0.48f, 0.48f, 1.0f);
    float bl = vcm_clampf(pan_l, 0.55f, 1.0f);
    float br = vcm_clampf(pan_r, 0.55f, 1.0f);
    if (s->exp_blast_active && s->exp_blast_last_ns != 0 && now_ns >= s->exp_blast_last_ns &&
        now_ns - s->exp_blast_last_ns < 80000000ull) {
        if (amp > s->exp_blast_amp) s->exp_blast_amp = amp;
        if (bl > s->exp_blast_l) s->exp_blast_l = bl;
        if (br > s->exp_blast_r) s->exp_blast_r = br;
        return;
    }
    s->exp_blast_active = 1;
    s->exp_blast_t = 0.0f;
    s->exp_blast_dur = 0.200f;
    s->exp_blast_amp = amp;
    s->exp_blast_l = bl;
    s->exp_blast_r = br;
    s->exp_blast_last_ns = now_ns;
    combat_vcm_log_onset(AUDIO_VCM_EXPLOSION, crc, near, rms, bl, br, (played * 1000ull) / 48000ull);
}

static void combat_vcm_log_stage2c(const char *tag, int kind, int mat, float level, float l_bal, float r_bal) {
    /* TEMP_RH_VCM_DBG: remove before final build/commit */
    int slot = (kind == AUDIO_VCM_RAIN) ? 3 : (kind == AUDIO_VCM_LAND) ? 2 :
               (kind == AUDIO_VCM_SURF_FAST || kind == AUDIO_VCM_SURF_EDGE) ? 1 :
               (kind == AUDIO_VCM_WATER || kind == AUDIO_VCM_WATER_DEEP || mat == AUDIO_MAT_WATER) ? 4 : 0;
    uint64_t gap = (slot == 4) ? 60000000ull : (slot == 1 || slot == 3) ? 350000000ull : 120000000ull;
    static uint64_t dbg_2c_ns[5];
    static int dbg_2c_n[5];
    uint64_t now = kern_now_ns();
    if (dbg_2c_n[slot] < 40 && (now < dbg_2c_ns[slot] || now - dbg_2c_ns[slot] >= gap)) {
        dbg_2c_ns[slot] = now;
        dbg_2c_n[slot]++;
        rt_log("[rh vcm dbg] 2c %s vcm=%s mat=%s lvl=%.2f lr=(%.2f,%.2f)",
               tag, vcm_kind_name(kind), vcm_mat_name(mat), level, l_bal, r_bal);
    }
}

static void combat_vcm_log_stage2d(const char *tag, int kind, int mat, float level, float l_bal, float r_bal) {
    /* TEMP_RH_VCM_DBG: remove before final build/commit */
    int slot = (kind == AUDIO_VCM_UH_GRAB || kind == AUDIO_VCM_UH_HUM || kind == AUDIO_VCM_UH_GLUE) ? 0
             : (kind == AUDIO_VCM_HORSE_STEP || kind == AUDIO_VCM_HORSE_SPUR) ? 1
             : (kind == AUDIO_VCM_GLIDE_POP || kind == AUDIO_VCM_GLIDE_WIND) ? 2
             : (kind == AUDIO_VCM_CLIMB_GRAB) ? 3 : 4;
    uint64_t gap = (kind == AUDIO_VCM_UH_HUM || kind == AUDIO_VCM_GLIDE_WIND || kind == AUDIO_VCM_DIVE_WIND)
                       ? 280000000ull
                       : 70000000ull;
    static uint64_t dbg_2d_ns[5];
    static int dbg_2d_n[5];
    uint64_t now = kern_now_ns();
    if (dbg_2d_n[slot] < 45 && (now < dbg_2d_ns[slot] || now - dbg_2d_ns[slot] >= gap)) {
        dbg_2d_ns[slot] = now;
        dbg_2d_n[slot]++;
        rt_log("[rh vcm dbg] 2d %s vcm=%s mat=%s lvl=%.2f lr=(%.2f,%.2f)",
               tag, vcm_kind_name(kind), vcm_mat_name(mat), level, l_bal, r_bal);
    }
}

static void combat_vcm_trigger_2d(int kind, int mat, int sub, float near, float rms, uint64_t now_ns) {
    CombatVcmSynth *s = &g_combat_vcm;
    float rboost = vcm_clampf(rms * 5.0f, 0.0f, 0.40f);
    float near_scale = vcm_clampf(0.45f + 0.55f * near, 0.45f, 1.0f);
    if (kind == AUDIO_VCM_UH_GRAB) {
        if (s->uh_last_ns != 0 && now_ns >= s->uh_last_ns && now_ns - s->uh_last_ns < 80000000ull) return;
        s->uh_last_ns = now_ns;
        int is_off = (sub == 1);
        float amp = near_scale * (0.88f + 0.5f * rboost);
        float dur = is_off ? 0.032f : 0.048f;
        s->loco_active = 1; s->loco_kind = kind; s->loco_t = 0.0f; s->loco_dur = dur;
        if (is_off) {
            s->loco_al0 = 0.085f * amp; s->loco_fl0 = 105.0f; s->loco_fl1 = 72.0f; s->loco_tau_l = dur * 0.50f;
            s->loco_ah0 = 0.140f * amp; s->loco_fh0 = 310.0f; s->loco_fh1 = 190.0f; s->loco_tau_h = dur * 0.45f;
        } else {
            s->loco_al0 = 0.155f * amp; s->loco_fl0 = 82.0f; s->loco_fl1 = 125.0f; s->loco_tau_l = dur * 0.58f;
            s->loco_ah0 = 0.240f * amp; s->loco_fh0 = 285.0f; s->loco_fh1 = 390.0f; s->loco_tau_h = dur * 0.50f;
        }
        s->loco_l = 1.0f; s->loco_r = 1.0f;
        combat_vcm_log_stage2d(is_off ? "uh_off" : "uh_grab", kind, AUDIO_MAT_DEFAULT, amp, 1.0f, 1.0f);
    } else if (kind == AUDIO_VCM_UH_GLUE) {
        if (s->uh_last_ns != 0 && now_ns >= s->uh_last_ns && now_ns - s->uh_last_ns < 70000000ull) return;
        s->uh_last_ns = now_ns;
        int is_detach = (sub == 1);
        float amp = near_scale * (0.90f + 0.6f * rboost);
        float dur = is_detach ? 0.045f : 0.052f;
        s->loco_active = 1; s->loco_kind = kind; s->loco_t = 0.0f; s->loco_dur = dur;
        if (is_detach) {
            s->loco_al0 = 0.21f * amp; s->loco_fl0 = 135.0f; s->loco_fl1 = 72.0f; s->loco_tau_l = dur * 0.52f;
            s->loco_ah0 = 0.29f * amp; s->loco_fh0 = 380.0f; s->loco_fh1 = 220.0f; s->loco_tau_h = dur * 0.44f;
        } else {
            s->loco_al0 = 0.24f * amp; s->loco_fl0 = 110.0f; s->loco_fl1 = 168.0f; s->loco_tau_l = dur * 0.56f;
            s->loco_ah0 = 0.34f * amp; s->loco_fh0 = 310.0f; s->loco_fh1 = 440.0f; s->loco_tau_h = dur * 0.48f;
        }
        s->loco_l = 1.0f; s->loco_r = 1.0f;
        combat_vcm_log_stage2d(is_detach ? "uh_detach" : "uh_glue", kind, AUDIO_MAT_DEFAULT, amp, 1.0f, 1.0f);
    } else if (kind == AUDIO_VCM_HORSE_STEP) {
        if (s->horse_last_ns != 0 && now_ns >= s->horse_last_ns && now_ns - s->horse_last_ns < 65000000ull) return;
        if (s->horse_spur_ns != 0 && now_ns >= s->horse_spur_ns && now_ns - s->horse_spur_ns < 95000000ull) return;
        s->horse_last_ns = now_ns;
        int gait = (sub >> 4) & 0x03;
        int fpart = sub & 0x07;
        float w = (gait == 3) ? 1.18f : (gait == 2) ? 1.02f : (gait == 1) ? 0.86f : 0.72f;
        float dur = (gait == 3) ? 0.062f : (gait == 2) ? 0.044f : (gait == 1) ? 0.040f : 0.036f;
        float lb = 1.0f, rb = 1.0f;
        if (gait != 3) {
            int side = s->horse_alt ? 2 : 1;
            s->horse_alt = !s->horse_alt;
            if (fpart == 1) { lb = (side == 1) ? 1.00f : 0.42f; rb = (side == 2) ? 1.00f : 0.42f; }
            else { lb = (side == 1) ? 1.00f : 0.38f; rb = (side == 2) ? 1.00f : 0.38f; }
        }
        float al0 = 0.27f, fl0 = 102.0f, fl1 = 66.0f, ah0 = 0.23f, fh0 = 260.0f, fh1 = 175.0f;
        if (mat == AUDIO_MAT_HARD) {
            al0 = 0.32f; fl0 = 125.0f; fl1 = 78.0f; ah0 = 0.34f; fh0 = 340.0f; fh1 = 215.0f;
        } else if (mat == AUDIO_MAT_SOFT) {
            al0 = 0.24f; fl0 = 82.0f; fl1 = 54.0f; ah0 = 0.14f; fh0 = 195.0f; fh1 = 135.0f;
        } else if (mat == AUDIO_MAT_WATER) {
            al0 = 0.22f; fl0 = 88.0f; fl1 = 56.0f; ah0 = 0.22f; fh0 = 260.0f; fh1 = 365.0f;
        }
        float amp = w * near_scale * (0.80f + rboost);
        s->loco_active = 1; s->loco_kind = kind; s->loco_t = 0.0f; s->loco_dur = dur;
        s->loco_al0 = al0 * amp; s->loco_fl0 = fl0; s->loco_fl1 = fl1; s->loco_tau_l = dur * 0.56f;
        s->loco_ah0 = ah0 * amp; s->loco_fh0 = fh0; s->loco_fh1 = fh1; s->loco_tau_h = dur * 0.46f;
        s->loco_l = lb; s->loco_r = rb;
        combat_vcm_log_stage2d(gait == 3 ? "horse_land" : "horse_hoof", kind, mat, amp, lb, rb);
    } else if (kind == AUDIO_VCM_HORSE_SPUR) {
        if (s->horse_spur_ns != 0 && now_ns >= s->horse_spur_ns && now_ns - s->horse_spur_ns < 120000000ull) return;
        s->horse_spur_ns = now_ns;
        float amp = near_scale * (0.90f + 0.5f * rboost);
        float dur = 0.075f;
        s->loco_active = 1; s->loco_kind = kind; s->loco_t = 0.0f; s->loco_dur = dur;
        s->loco_al0 = 0.38f * amp; s->loco_fl0 = 115.0f; s->loco_fl1 = 65.0f; s->loco_tau_l = dur * 0.58f;
        s->loco_ah0 = 0.30f * amp; s->loco_fh0 = 285.0f; s->loco_fh1 = 190.0f; s->loco_tau_h = dur * 0.46f;
        s->loco_l = 1.0f; s->loco_r = 1.0f;
        combat_vcm_log_stage2d("horse_spur", kind, AUDIO_MAT_DEFAULT, amp, 1.0f, 1.0f);
    } else if (kind == AUDIO_VCM_GLIDE_POP) {
        uint64_t cd = (sub == 2) ? 70000000ull : 100000000ull;
        if (s->glide_pop_ns != 0 && now_ns >= s->glide_pop_ns && now_ns - s->glide_pop_ns < cd) return;
        s->glide_pop_ns = now_ns;
        if (sub == 2) {
            s->glide_wind_env = 0.0f;
            s->glide_wind_live = 0;
        }
        float amp = near_scale * (0.85f + 0.5f * rboost);
        float dur = (sub == 2) ? 0.022f : (sub == 3) ? 0.038f : 0.055f;
        s->loco_active = 1; s->loco_kind = kind; s->loco_t = 0.0f; s->loco_dur = dur;
        if (sub == 2) {
            s->loco_al0 = 0.055f * amp; s->loco_fl0 = 90.0f; s->loco_fl1 = 62.0f; s->loco_tau_l = dur * 0.48f;
            s->loco_ah0 = 0.090f * amp; s->loco_fh0 = 240.0f; s->loco_fh1 = 175.0f; s->loco_tau_h = dur * 0.42f;
        } else if (sub == 3) {
            s->loco_al0 = 0.115f * amp; s->loco_fl0 = 95.0f; s->loco_fl1 = 68.0f; s->loco_tau_l = dur * 0.52f;
            s->loco_ah0 = 0.170f * amp; s->loco_fh0 = 260.0f; s->loco_fh1 = 185.0f; s->loco_tau_h = dur * 0.46f;
        } else {
            s->loco_al0 = 0.220f * amp; s->loco_fl0 = 88.0f; s->loco_fl1 = 56.0f; s->loco_tau_l = dur * 0.58f;
            s->loco_ah0 = 0.280f * amp; s->loco_fh0 = 295.0f; s->loco_fh1 = 175.0f; s->loco_tau_h = dur * 0.48f;
        }
        s->loco_l = 1.0f; s->loco_r = 1.0f;
        combat_vcm_log_stage2d(sub == 2 ? "glide_stow" : sub == 3 ? "glide_flap" : "glide_open", kind, AUDIO_MAT_SOFT,
                               amp, 1.0f, 1.0f);
    } else if (kind == AUDIO_VCM_CLIMB_GRAB) {
        if (s->climb_last_ns != 0 && now_ns >= s->climb_last_ns && now_ns - s->climb_last_ns < 85000000ull) return;
        s->climb_last_ns = now_ns;
        int fside = sub & 0x07;
        int side = (fside == 1 || fside == 2) ? fside : (s->climb_alt ? 2 : 1);
        s->climb_alt = (side == 1) ? 1 : 0;
        int is_slip = ((sub & 0x30) == 0x30);
        int is_hard = ((sub & 0x30) == 0x20);
        int is_strong = ((sub & 0x30) == 0x10);
        float lb = is_slip ? 1.00f : (side == 1 ? 1.00f : 0.28f);
        float rb = is_slip ? 1.00f : (side == 2 ? 1.00f : 0.28f);
        float w = is_slip ? 1.05f : is_hard ? 1.15f : is_strong ? 1.00f : 0.80f;
        float amp = w * near_scale * (0.85f + rboost);
        float dur = is_slip ? 0.065f : (mat == AUDIO_MAT_HARD ? 0.028f : mat == AUDIO_MAT_SOFT ? 0.034f : 0.032f);
        float al0 = 0.135f, fl0 = 112.0f, fl1 = 76.0f, ah0 = 0.160f, fh0 = 275.0f, fh1 = 185.0f;
        if (is_slip) {
            al0 = 0.120f; fl0 = 92.0f; fl1 = 64.0f; ah0 = 0.280f; fh0 = 410.0f; fh1 = 260.0f;
        } else if (mat == AUDIO_MAT_HARD) {
            al0 = 0.115f; fl0 = 135.0f; fl1 = 95.0f; ah0 = 0.210f; fh0 = 380.0f; fh1 = 250.0f;
        } else if (mat == AUDIO_MAT_SOFT) {
            al0 = 0.085f; fl0 = 86.0f; fl1 = 60.0f; ah0 = 0.110f; fh0 = 225.0f; fh1 = 155.0f;
        }
        s->loco_active = 1; s->loco_kind = kind; s->loco_t = 0.0f; s->loco_dur = dur;
        s->loco_al0 = al0 * amp; s->loco_fl0 = fl0; s->loco_fl1 = fl1; s->loco_tau_l = dur * 0.52f;
        s->loco_ah0 = ah0 * amp; s->loco_fh0 = fh0; s->loco_fh1 = fh1; s->loco_tau_h = dur * 0.45f;
        s->loco_l = lb; s->loco_r = rb;
        combat_vcm_log_stage2d(is_slip ? "climb_slip" : "climb_grab", kind, mat, amp, lb, rb);
    }
}

static void combat_vcm_trigger_loco(int kind, int mat, int sub, float near, float rms, int sprinting, uint64_t now_ns) {
    CombatVcmSynth *s = &g_combat_vcm;
    if (kind >= AUDIO_VCM_UH_GRAB) {
        combat_vcm_trigger_2d(kind, mat, sub, near, rms, now_ns);
        return;
    }
    if (kind == AUDIO_VCM_STEP_SLOW) return; /* Running-only footsteps on dry land */
    float rboost = vcm_clampf(rms * 4.5f, 0.0f, 0.35f);
    float near_scale = vcm_clampf(0.45f + 0.55f * near, 0.45f, 1.0f);
    int is_water = (kind == AUDIO_VCM_WATER || kind == AUDIO_VCM_WATER_DEEP ||
                    (kind == AUDIO_VCM_LAND && mat == AUDIO_MAT_WATER));
    if (is_water) {
        int is_splash = (kind == AUDIO_VCM_LAND) ||
                        ((kind == AUDIO_VCM_WATER || kind == AUDIO_VCM_WATER_DEEP) && (sub == 1 || sub == 2));
        int deep = (kind == AUDIO_VCM_WATER_DEEP) || (is_splash && sub == 2) || ((sub & 0x10) != 0);
        uint64_t dt_w = (s->water_last_ns != 0 && now_ns >= s->water_last_ns)
                            ? (now_ns - s->water_last_ns)
                            : 1000000000ull;
        uint64_t wgap = is_splash ? 120000000ull : 85000000ull;
        int upgrade_deep = (!is_splash && deep && !s->water_last_deep && dt_w < 95000000ull);
        if (dt_w < wgap && !upgrade_deep) {
            /* TEMP_RH_VCM_DBG: remove before final build/commit */
            static uint64_t dbg_wskip_ns;
            static int dbg_wskip_n;
            if (dbg_wskip_n < 40 && (now_ns < dbg_wskip_ns || now_ns - dbg_wskip_ns >= 40000000ull)) {
                dbg_wskip_ns = now_ns;
                dbg_wskip_n++;
                rt_log("[rh vcm dbg] 2c water skip reason=wgap vcm=%s dt=%llums",
                       vcm_kind_name(kind), (unsigned long long)(dt_w / 1000000ull));
            }
            return;
        }
        s->water_last_ns = now_ns;
        s->water_last_deep = deep;
        if (s->loco_active && (s->loco_kind == AUDIO_VCM_WATER || s->loco_kind == AUDIO_VCM_WATER_DEEP)) {
            s->loco_active = 0;
        }
        s->water_pcm_env = 0.0f;
        if (kind == AUDIO_VCM_LAND) s->land_fb_pending = 0;
        if (is_splash) {
            float lb = 1.0f, rb = 1.0f;
            float dur = deep ? 0.115f : 0.058f;
            float amp = near_scale * (0.85f + rboost) * (deep ? 1.24f : 0.92f);
            s->loco_active = 1;
            s->loco_kind = deep ? AUDIO_VCM_WATER_DEEP : AUDIO_VCM_WATER;
            s->loco_t = 0.0f;
            s->loco_dur = dur;
            if (deep) {
                s->loco_al0 = 0.48f * amp; s->loco_fl0 = 78.0f; s->loco_fl1 = 55.0f; s->loco_tau_l = dur * 0.50f;
                s->loco_ah0 = 0.25f * amp; s->loco_fh0 = 175.0f; s->loco_fh1 = 285.0f; s->loco_tau_h = dur * 0.38f;
            } else {
                s->loco_al0 = 0.16f * amp; s->loco_fl0 = 84.0f; s->loco_fl1 = 58.0f; s->loco_tau_l = dur * 0.58f;
                s->loco_ah0 = 0.22f * amp; s->loco_fh0 = 260.0f; s->loco_fh1 = 400.0f; s->loco_tau_h = dur * 0.48f;
            }
            s->loco_l = lb; s->loco_r = rb;
            combat_vcm_log_stage2c("water_splash", kind, AUDIO_MAT_WATER, amp, lb, rb);
        } else {
            int fside = sub & 0x07;
            int side;
            if (upgrade_deep && (s->water_last_side == 1 || s->water_last_side == 2)) {
                side = s->water_last_side;
            } else {
                side = (fside == 1 || fside == 2) ? fside : (s->water_alt ? 2 : 1);
            }
            s->water_alt = (side == 1) ? 1 : 0;
            s->water_last_side = side;
            float lb = (side == 1) ? 1.00f : 0.24f;
            float rb = (side == 2) ? 1.00f : 0.24f;
            float pace = deep ? (sprinting ? 1.12f : 1.02f) : (sprinting ? 1.00f : 0.82f);
            float dur = deep ? 0.105f : 0.040f;
            float amp = near_scale * (0.85f + rboost) * pace;
            s->loco_active = 1;
            s->loco_kind = deep ? AUDIO_VCM_WATER_DEEP : AUDIO_VCM_WATER;
            s->loco_t = 0.0f;
            s->loco_dur = dur;
            if (deep) {
                s->loco_al0 = 0.50f * amp; s->loco_fl0 = 78.0f; s->loco_fl1 = 55.0f; s->loco_tau_l = dur * 0.48f;
                s->loco_ah0 = 0.21f * amp; s->loco_fh0 = 165.0f; s->loco_fh1 = 245.0f; s->loco_tau_h = dur * 0.36f;
            } else {
                s->loco_al0 = 0.048f * amp; s->loco_fl0 = 84.0f; s->loco_fl1 = 60.0f; s->loco_tau_l = dur * 0.46f;
                s->loco_ah0 = 0.125f * amp; s->loco_fh0 = 275.0f; s->loco_fh1 = 415.0f; s->loco_tau_h = dur * 0.40f;
            }
            s->loco_l = lb; s->loco_r = rb;
            combat_vcm_log_stage2c(deep ? "water_deep" : "water_shallow", kind, AUDIO_MAT_WATER, amp, lb, rb);
        }
        return;
    }
    if (kind == AUDIO_VCM_STEP_FAST || kind == AUDIO_VCM_STEP_NAKED) {
        if ((s->loco_active && (s->loco_kind == AUDIO_VCM_WATER || s->loco_kind == AUDIO_VCM_WATER_DEEP)) ||
            (s->water_last_ns != 0 && now_ns >= s->water_last_ns && now_ns - s->water_last_ns < 420000000ull)) {
            return;
        }
        if (mat != AUDIO_MAT_DEFAULT && mat != AUDIO_MAT_WATER) s->last_ground_mat = mat;
        if (s->land_last_ns != 0 && now_ns >= s->land_last_ns && now_ns - s->land_last_ns < 140000000ull) return;
        int fside = sub & 0x07;
        uint64_t dt_step = (s->step_last_ns != 0 && now_ns >= s->step_last_ns) ? (now_ns - s->step_last_ns) : 1000000000ull;
        int side = 0;
        if (fside == 3) {
            if (dt_step < 185000000ull) return;
            side = s->step_alt ? 2 : 1;
        } else if (fside == 1 || fside == 2) {
            uint64_t min_gap = (fside == s->step_last_side) ? 190000000ull : 110000000ull;
            if (dt_step < min_gap) return;
            side = fside;
        } else {
            if (dt_step < 135000000ull) return;
            side = s->step_alt ? 2 : 1;
        }
        s->step_last_ns = now_ns;
        s->step_alt = (side == 1) ? 1 : 0;
        s->step_last_side = side;
        float lb = (side == 1) ? 1.00f : 0.30f;
        float rb = (side == 2) ? 1.00f : 0.30f;
        float dur, al0, fl0, fl1, ah0, fh0, fh1;
        if (kind == AUDIO_VCM_STEP_NAKED) {
            /* Bare-foot / lower-body armor unequipped: lighter, crisper skin/sole slap */
            dur = 0.018f; al0 = 0.048f; fl0 = 112.0f; fl1 = 80.0f; ah0 = 0.115f; fh0 = 310.0f; fh1 = 215.0f;
            if (mat == AUDIO_MAT_HARD) {
                dur = 0.016f; al0 = 0.060f; fl0 = 148.0f; fl1 = 105.0f; ah0 = 0.175f; fh0 = 415.0f; fh1 = 280.0f;
            } else if (mat == AUDIO_MAT_SOFT) {
                dur = 0.022f; al0 = 0.055f; fl0 = 86.0f; fl1 = 62.0f; ah0 = 0.090f; fh0 = 245.0f; fh1 = 175.0f;
            }
        } else {
            dur = 0.022f; al0 = 0.08f; fl0 = 96.0f; fl1 = 68.0f; ah0 = 0.14f; fh0 = 260.0f; fh1 = 185.0f;
            if (mat == AUDIO_MAT_HARD) {
                dur = 0.020f; al0 = 0.11f; fl0 = 130.0f; fl1 = 92.0f; ah0 = 0.22f; fh0 = 365.0f; fh1 = 245.0f;
            } else if (mat == AUDIO_MAT_SOFT) {
                dur = 0.028f; al0 = 0.09f; fl0 = 78.0f; fl1 = 56.0f; ah0 = 0.11f; fh0 = 215.0f; fh1 = 155.0f;
            }
        }
        float amp = (0.85f + rboost) * near_scale;
        s->loco_active = 1;
        s->loco_kind = kind;
        s->loco_t = 0.0f;
        s->loco_dur = dur;
        s->loco_al0 = al0 * amp; s->loco_fl0 = fl0; s->loco_fl1 = fl1; s->loco_tau_l = dur * 0.55f;
        s->loco_ah0 = ah0 * amp; s->loco_fh0 = fh0; s->loco_fh1 = fh1; s->loco_tau_h = dur * 0.48f;
        s->loco_l = lb; s->loco_r = rb;
        combat_vcm_log_stage2c(kind == AUDIO_VCM_STEP_NAKED ? "step_naked" : "step", kind, mat, amp, lb, rb);
    } else if (kind == AUDIO_VCM_LAND) {
        if (mat != AUDIO_MAT_DEFAULT && mat != AUDIO_MAT_WATER) s->last_ground_mat = mat;
        if (s->land_last_ns != 0 && now_ns >= s->land_last_ns && now_ns - s->land_last_ns < 140000000ull) return;
        s->land_last_ns = now_ns;
        s->land_fb_pending = 0;
        float w_mul = (sub == 2) ? 1.25f : (sub == 0) ? 0.68f : 0.95f;
        float dur = (sub == 2) ? 0.068f : (sub == 0) ? 0.046f : 0.056f;
        float al0 = 0.34f, fl0 = 96.0f, fl1 = 58.0f, ah0 = 0.34f, fh0 = 245.0f, fh1 = 155.0f;
        if (mat == AUDIO_MAT_HARD) {
            al0 = 0.42f; fl0 = 114.0f; fl1 = 68.0f; ah0 = 0.48f; fh0 = 330.0f; fh1 = 205.0f;
        } else if (mat == AUDIO_MAT_SOFT) {
            al0 = 0.30f; fl0 = 78.0f; fl1 = 48.0f; ah0 = 0.24f; fh0 = 195.0f; fh1 = 135.0f;
        }
        float amp = w_mul * near_scale * (0.85f + rboost);
        s->loco_active = 1;
        s->loco_kind = kind;
        s->loco_t = 0.0f;
        s->loco_dur = dur;
        s->loco_al0 = al0 * amp; s->loco_fl0 = fl0; s->loco_fl1 = fl1; s->loco_tau_l = dur * 0.56f;
        s->loco_ah0 = ah0 * amp; s->loco_fh0 = fh0; s->loco_fh1 = fh1; s->loco_tau_h = dur * 0.45f;
        s->loco_l = 1.0f; s->loco_r = 1.0f;
        combat_vcm_log_stage2c("land", kind, mat, amp, 1.0f, 1.0f);
    }
}

static void combat_vcm_trigger(int kind, int bypass_swing_merge, float near, float rms,
                               float l_bal, float r_bal, uint64_t now_ns, uint32_t crc) {
    CombatVcmSynth *s = &g_combat_vcm;
    uint64_t dt_ms = 0;
    if (kind == AUDIO_VCM_SWING) {
        if (s->swing_last_ns != 0 && now_ns >= s->swing_last_ns && now_ns - s->swing_last_ns < 160000000ull) return;
        if (s->hit_last_ns != 0 && now_ns >= s->hit_last_ns && now_ns - s->hit_last_ns < 140000000ull) return;
        if (s->imp_active && s->imp_kind != AUDIO_VCM_SWING) return;
        dt_ms = (s->swing_last_ns && now_ns >= s->swing_last_ns) ? (now_ns - s->swing_last_ns) / 1000000ull : 0;
        s->swing_pending = 1;
        s->swing_delay_t = 0.055f;
        s->swing_near = near;
        s->swing_l = l_bal;
        s->swing_r = r_bal;
        s->swing_last_ns = now_ns;
        s->imp_last_ns[AUDIO_VCM_SWING] = now_ns;
        s->swing_hit_merged = 0;
    } else if (kind == AUDIO_VCM_HIT_LIGHT) {
        if (s->foliage_guard_ns != 0 && now_ns >= s->foliage_guard_ns &&
            now_ns - s->foliage_guard_ns < 160000000ull) {
            return;
        }
        dt_ms = (s->foliage_guard_ns && now_ns >= s->foliage_guard_ns) ? (now_ns - s->foliage_guard_ns) / 1000000ull : 0;
        float scale = vcm_clampf(0.58f + 0.42f * near, 0.58f, 1.0f);
        int in_swing_win = (s->swing_last_ns != 0 && now_ns >= s->swing_last_ns &&
                            now_ns - s->swing_last_ns < 160000000ull);
        if (s->swing_pending) {
            s->swing_pending = 0;
            s->swing_hit_merged = 1;
        } else if (in_swing_win) {
            if (s->swing_hit_merged) return;
            s->swing_hit_merged = 1;
            if (!(s->imp_active && s->imp_kind == AUDIO_VCM_SWING)) return;
        }
        combat_vcm_set_env(s, AUDIO_VCM_HIT_LIGHT, 0.042f,
                           0.18f * scale, 158.0f, 115.0f, 0.019f,
                           0.42f * scale, 375.0f, 240.0f, 0.017f,
                           l_bal, r_bal);
        s->foliage_guard_ns = now_ns;
        s->imp_last_ns[AUDIO_VCM_HIT_LIGHT] = now_ns;
        s->hit_last_ns = now_ns;
    } else if (kind == AUDIO_VCM_HIT) {
        uint64_t cd = bypass_swing_merge ? 45000000ull : 120000000ull;
        if (now_ns >= s->imp_last_ns[AUDIO_VCM_HIT] && now_ns - s->imp_last_ns[AUDIO_VCM_HIT] < cd) return;
        dt_ms = (s->imp_last_ns[AUDIO_VCM_HIT] && now_ns >= s->imp_last_ns[AUDIO_VCM_HIT])
            ? (now_ns - s->imp_last_ns[AUDIO_VCM_HIT]) / 1000000ull : 0;
        float scale = vcm_clampf(0.60f + 0.40f * near, 0.60f, 1.0f);
        int in_swing_win = (!bypass_swing_merge && s->swing_last_ns != 0 &&
                            now_ns >= s->swing_last_ns && now_ns - s->swing_last_ns < 160000000ull);
        if (s->swing_pending) {
            s->swing_pending = 0;
            s->swing_hit_merged = 1;
        } else if (in_swing_win) {
            if (s->swing_hit_merged) return;
            s->swing_hit_merged = 1;
            if (!(s->imp_active && s->imp_kind == AUDIO_VCM_SWING)) return;
        }
        combat_vcm_set_env(s, AUDIO_VCM_HIT, 0.072f,
                           0.56f * scale, 120.0f, 78.0f, 0.038f,
                           0.58f * scale, 295.0f, 195.0f, 0.028f,
                           l_bal, r_bal);
        s->imp_last_ns[AUDIO_VCM_HIT] = now_ns;
        s->hit_last_ns = now_ns;
    } else if (kind == AUDIO_VCM_GUARD || kind == AUDIO_VCM_BREAK) {
        uint64_t cd = (kind == AUDIO_VCM_GUARD) ? 50000000ull : 70000000ull;
        if (now_ns >= s->imp_last_ns[kind] && now_ns - s->imp_last_ns[kind] < cd) return;
        dt_ms = (s->imp_last_ns[kind] && now_ns >= s->imp_last_ns[kind])
            ? (now_ns - s->imp_last_ns[kind]) / 1000000ull : 0;
        s->swing_pending = 0;
        s->swing_hit_merged = 1;
        s->hit_last_ns = now_ns;
        if (kind == AUDIO_VCM_GUARD) {
            float scale = vcm_clampf(0.62f + 0.38f * near, 0.62f, 1.0f);
            combat_vcm_set_env(s, AUDIO_VCM_GUARD, 0.075f,
                               0.60f * scale, 118.0f, 84.0f, 0.038f,
                               0.56f * scale, 295.0f, 205.0f, 0.030f,
                               l_bal, r_bal);
        } else {
            float scale = vcm_clampf(0.75f + 0.25f * near, 0.75f, 1.0f);
            combat_vcm_set_env(s, AUDIO_VCM_BREAK, 0.115f,
                               0.72f * scale, 132.0f, 74.0f, 0.055f,
                               0.84f * scale, 390.0f, 235.0f, 0.045f,
                               l_bal, r_bal);
        }
        s->imp_last_ns[kind] = now_ns;
    } else {
        return;
    }

    combat_vcm_log_onset(kind, crc, near, rms, l_bal, r_bal, dt_ms);
}

static void combat_vcm_step(int rh_on, float dt, float sr, const float exp_pcm[2][MAX_FRAME],
                            int frames, int exp_voices, float exp_max_near,
                            float surf_frame_lvl, int surf_frame_edge, int surf_frame_mat,
                            int surf_active, int surf_air, float surf_speed, float rain_frame_lvl,
                            float water_frame_lvl, float uh_hum_frame_lvl, float glide_frame_lvl,
                            float dive_frame_lvl, int player_gliding, int freefall_air,
                            int player_fast_dive, float fall_speed, uint32_t air_fall_ms) {
    CombatVcmSynth *s = &g_combat_vcm;
    if (!rh_on || input_haptics_suppressed()) {
        combat_vcm_reset();
        return;
    }

    float imp_gate = input_audio_vcm_gain();
    int imp_is_hit = (s->imp_active &&
                      (s->imp_kind == AUDIO_VCM_HIT || s->imp_kind == AUDIO_VCM_HIT_LIGHT ||
                       s->imp_kind == AUDIO_VCM_GUARD || s->imp_kind == AUDIO_VCM_BREAK));
    if (imp_gate <= 0.001f) {
        s->swing_pending = 0;
        s->loco_active = 0;
        if (!imp_is_hit) {
            s->imp_active = 0;
            s->imp_kind = AUDIO_VCM_NONE;
            s->swing_hit_merged = 0;
        }
    } else if (s->swing_pending) {
        s->swing_delay_t -= dt;
        if (s->swing_delay_t <= 0.0f) {
            s->swing_pending = 0;
            combat_vcm_start_swing(s, s->swing_near, s->swing_l, s->swing_r);
        }
    }

    if (exp_voices > 0 || s->exp_live) {
        const float pi2 = 6.2831853f;
        float safe_sr = sr > 1000.0f ? sr : 48000.0f;
        float a_hp40 = expf(-pi2 * 35.0f / safe_sr);
        float a_lp120 = 1.0f - expf(-pi2 * 130.0f / safe_sr);
        float a_hp120 = expf(-pi2 * 130.0f / safe_sr);
        float a_lp450 = 1.0f - expf(-pi2 * 450.0f / safe_sr);
        float zc_l = 0.0f, zc_h = 0.0f;
        float nframes = (float)(frames > 0 ? frames : 1);
        float dbg_l_rms[2] = {0}, dbg_l_pk[2] = {0}, dbg_h_rms[2] = {0}, dbg_h_pk[2] = {0};
        float rel_alpha = exp_voices > 0 ? 0.30f : 0.45f;

        for (int ch = 0; ch < 2; ch++) {
            float sq_l = 0.0f, pk_l = 0.0f, sq_h = 0.0f, pk_h = 0.0f;
            float prev_l = s->exp_prev_low[ch];
            float prev_m = s->exp_prev_mid[ch];
            for (int k = 0; k < frames; k++) {
                float x = exp_voices > 0 ? exp_pcm[ch][k] : 0.0f;
                float hp40 = a_hp40 * (s->exp_hp40_y[ch] + x - s->exp_hp40_x[ch]);
                s->exp_hp40_x[ch] = x;
                s->exp_hp40_y[ch] = hp40;
                s->exp_lp120_1[ch] += a_lp120 * (hp40 - s->exp_lp120_1[ch]);
                float lo = s->exp_lp120_1[ch];

                float hp120 = a_hp120 * (s->exp_hp120_y[ch] + x - s->exp_hp120_x[ch]);
                s->exp_hp120_x[ch] = x;
                s->exp_hp120_y[ch] = hp120;
                s->exp_lp450_1[ch] += a_lp450 * (hp120 - s->exp_lp450_1[ch]);
                float md = s->exp_lp450_1[ch];

                float al = fabsf(lo);
                float am = fabsf(md);
                sq_l += lo * lo;
                if (al > pk_l) pk_l = al;
                if (al > 0.002f && (lo >= 0.0f) != (prev_l >= 0.0f)) zc_l += 1.0f;
                prev_l = lo;

                sq_h += md * md;
                if (am > pk_h) pk_h = am;
                if (am > 0.002f && (md >= 0.0f) != (prev_m >= 0.0f)) zc_h += 1.0f;
                prev_m = md;
            }
            s->exp_prev_low[ch] = prev_l;
            s->exp_prev_mid[ch] = prev_m;

            float rms_l = sqrtf(sq_l / nframes);
            float rms_h = sqrtf(sq_h / nframes);
            dbg_l_rms[ch] = rms_l; dbg_l_pk[ch] = pk_l;
            dbg_h_rms[ch] = rms_h; dbg_h_pk[ch] = pk_h;
            float raw_l = (0.60f * rms_l + 0.40f * pk_l) * 9.5f;
            float raw_h = (0.60f * rms_h + 0.40f * pk_h) * 6.5f;
            s->exp_env_l[ch] += (raw_l > s->exp_env_l[ch] ? 0.88f : rel_alpha) * (raw_l - s->exp_env_l[ch]);
            s->exp_env_h[ch] += (raw_h > s->exp_env_h[ch] ? 0.88f : rel_alpha) * (raw_h - s->exp_env_h[ch]);
        }

        if (zc_l >= 1.0f) {
            float hz_l = vcm_clampf((zc_l * safe_sr) / (4.0f * nframes), 44.0f, 128.0f);
            s->exp_hz_l += 0.25f * (hz_l - s->exp_hz_l);
        }
        if (zc_h >= 1.0f) {
            float hz_h = vcm_clampf((zc_h * safe_sr) / (4.0f * nframes), 130.0f, 440.0f);
            s->exp_hz_h += 0.25f * (hz_h - s->exp_hz_h);
        }

        s->exp_live = (exp_voices > 0 || s->exp_env_l[0] > 0.008f || s->exp_env_l[1] > 0.008f ||
                       s->exp_env_h[0] > 0.008f || s->exp_env_h[1] > 0.008f) ? 1 : 0;
        if (s->exp_live) {
            /* TEMP_RH_VCM_DBG: remove before final build/commit */
            static uint64_t dbg_exp_ns;
            static int dbg_exp_count;
            uint64_t now = kern_now_ns();
            if (dbg_exp_count < 80 && (now < dbg_exp_ns || now - dbg_exp_ns >= 50000000ull)) {
                dbg_exp_ns = now;
                dbg_exp_count++;
                rt_log("[rh vcm dbg] exp pcm voices=%d near=%.2f low_rms=(%.3f,%.3f) low_pk=(%.3f,%.3f) "
                       "mid_rms=(%.3f,%.3f) mid_pk=(%.3f,%.3f) env_l=(%.2f,%.2f) env_h=(%.2f,%.2f) hz=(%.0f,%.0f)",
                       exp_voices, exp_max_near, dbg_l_rms[0], dbg_l_rms[1], dbg_l_pk[0], dbg_l_pk[1],
                       dbg_h_rms[0], dbg_h_rms[1], dbg_h_pk[0], dbg_h_pk[1],
                       s->exp_env_l[0], s->exp_env_l[1], s->exp_env_h[0], s->exp_env_h[1],
                       s->exp_hz_l, s->exp_hz_h);
            }
        }
        if (!s->exp_live) combat_vcm_clear_exp_filters(s);
    }

    float b_al = 0.0f, b_fl = 70.0f, b_ah = 0.0f, b_fh = 180.0f;
    if (s->exp_blast_active) {
        float u = s->exp_blast_dur > 0.0f ? vcm_clampf(s->exp_blast_t / s->exp_blast_dur, 0.0f, 1.0f) : 1.0f;
        float td = s->exp_blast_t > 0.015f ? s->exp_blast_t - 0.015f : 0.0f;
        float env_l = s->exp_blast_t <= 0.015f ? 1.0f : expf(-td / 0.075f) * (1.0f - u * u);
        float env_h = s->exp_blast_t <= 0.015f ? 1.0f : expf(-td / 0.032f) * (1.0f - u);
        b_fl = 95.0f - 49.0f * u;
        b_al = 0.98f * s->exp_blast_amp * env_l;
        b_fh = 245.0f - 120.0f * u;
        b_ah = 0.56f * s->exp_blast_amp * env_h;
        s->exp_blast_t += dt;
        if (s->exp_blast_t >= s->exp_blast_dur) s->exp_blast_active = 0;
    }

    int have_exp = (s->exp_live || b_al > 0.005f || b_ah > 0.005f);
    int have_imp = (s->imp_active && (imp_is_hit || imp_gate > 0.001f));

    /* Stage 2C: Update sound-driven shield surfing envelope + atomic telemetry for ZL trigger */
    float spd01 = vcm_clampf((surf_speed - 0.45f) / 11.0f, 0.0f, 1.0f);
    if (surf_air || !surf_active) {
        s->surf_env = 0.0f;
        s->surf_edge_env = 0.0f;
        s->surf_live = 0;
        atomic_store_explicit(&g_surf_snd_ns, 0, memory_order_release);
    } else {
        float surf_tgt = vcm_clampf(surf_frame_lvl * 3.8f, 0.0f, 1.0f);
        if (surf_tgt > 0.01f && spd01 > 0.05f) surf_tgt = 0.55f * surf_tgt + 0.45f * spd01;
        float a_s = surf_tgt > s->surf_env ? 0.50f : 0.28f;
        s->surf_env += a_s * (surf_tgt - s->surf_env);
        float edge_tgt = surf_frame_edge ? 1.0f : 0.0f;
        s->surf_edge_env += (edge_tgt > s->surf_edge_env ? 0.45f : 0.20f) * (edge_tgt - s->surf_edge_env);
        if (surf_frame_mat != AUDIO_MAT_DEFAULT) s->surf_mat = surf_frame_mat;
        s->surf_live = (s->surf_env > 0.015f) ? 1 : 0;
        if (surf_frame_lvl > 0.002f || s->surf_live) {
            atomic_store_explicit(&g_surf_snd_mat, s->surf_mat, memory_order_release);
            atomic_store_explicit(&g_surf_snd_edge, surf_frame_edge ? 1 : 0, memory_order_release);
            atomic_store_explicit(&g_surf_snd_lvl_milli, (int)(vcm_clampf(s->surf_env, 0.0f, 1.0f) * 1000.0f + 0.5f),
                                  memory_order_release);
            atomic_store_explicit(&g_surf_snd_ns, kern_now_ns(), memory_order_release);
        }
    }

    /* Stage 2C/2D: Track rain, water PCM, Ultrahand magnetic hum, Paraglider wind flutter, and Speaker tactile presence */
    s->water_pcm_env += (water_frame_lvl > s->water_pcm_env ? 0.65f : 0.25f) * (water_frame_lvl - s->water_pcm_env);
    float rain_tgt = vcm_clampf((rain_frame_lvl - 0.003f) * 4.5f, 0.0f, 1.0f);
    s->rain_env += (rain_tgt > s->rain_env ? 0.12f : 0.18f) * (rain_tgt - s->rain_env);
    s->rain_live = (s->rain_env > 0.015f) ? 1 : 0;
    if (s->rain_live && imp_gate > 0.001f) {
        for (int ch = 0; ch < 2; ch++) {
            s->rain_drop_a[ch] *= expf(-dt / 0.017f);
            s->rain_rng = s->rain_rng * 1664525u + 1013904223u;
            uint32_t rbits = s->rain_rng >> 16;
            float prob = 0.055f + 0.145f * s->rain_env;
            if ((float)rbits / 65535.0f < prob) {
                s->rain_rng = s->rain_rng * 1664525u + 1013904223u;
                float u_a = (float)(s->rain_rng >> 24) / 255.0f;
                float u_f = (float)((s->rain_rng >> 16) & 0xFFu) / 255.0f;
                float pk = (0.035f + 0.075f * s->rain_env) * (0.55f + 0.45f * u_a);
                if (pk > s->rain_drop_a[ch]) s->rain_drop_a[ch] = pk;
                s->rain_drop_f[ch] = 310.0f + 150.0f * u_f;
            }
        }
    } else {
        s->rain_drop_a[0] = s->rain_drop_a[1] = 0.0f;
    }

    float uh_tgt = vcm_clampf(uh_hum_frame_lvl * 4.5f, 0.0f, 1.0f);
    s->uh_hum_env += (uh_tgt > s->uh_hum_env ? 0.38f : 0.22f) * (uh_tgt - s->uh_hum_env);
    s->uh_hum_live = (s->uh_hum_env > 0.012f) ? 1 : 0;

    if (!player_gliding) {
        s->glide_wind_env = 0.0f;
        s->glide_wind_live = 0;
    } else {
        float gw_tgt = fmaxf(0.42f, vcm_clampf(glide_frame_lvl * 18.0f, 0.0f, 1.0f));
        s->glide_wind_env += (gw_tgt > s->glide_wind_env ? 0.35f : 0.28f) * (gw_tgt - s->glide_wind_env);
        s->glide_wind_live = (s->glide_wind_env > 0.012f) ? 1 : 0;
        if (s->glide_wind_live) s->glide_phase += dt * (24.0f + 20.0f * s->glide_wind_env);
    }

    if (!freefall_air) {
        s->fall_env = 0.0f;
        s->dive_env = 0.0f;
        s->fall_live = 0;
    } else {
        float slow_tgt = 0.0f, dive_tgt = 0.0f;
        if (air_fall_ms >= 280 || fall_speed >= 10.0f || dive_frame_lvl >= 0.004f) {
            float spd_slow = vcm_clampf((fall_speed - 8.5f) / 15.0f, 0.0f, 1.0f);
            float snd_slow = (air_fall_ms >= 280 || fall_speed >= 10.0f)
                                 ? vcm_clampf(glide_frame_lvl * 12.0f, 0.0f, 0.8f)
                                 : 0.0f;
            slow_tgt = fmaxf(spd_slow, snd_slow);
            if (air_fall_ms >= 280 && slow_tgt < 0.22f) slow_tgt = 0.22f;
            float spd_dive = vcm_clampf((fall_speed - 22.0f) / 28.0f, 0.0f, 1.0f);
            float snd_dive = vcm_clampf(dive_frame_lvl * 14.0f, 0.0f, 1.0f);
            dive_tgt = fmaxf(spd_dive, snd_dive);
            if (player_fast_dive && fall_speed > 18.0f) {
                float fd = vcm_clampf((fall_speed - 18.0f) / 24.0f, 0.0f, 1.0f);
                if (fd > dive_tgt) dive_tgt = fd;
            }
        }
        s->fall_env += (slow_tgt > s->fall_env ? 0.25f : 0.30f) * (slow_tgt - s->fall_env);
        s->dive_env += (dive_tgt > s->dive_env ? 0.35f : 0.25f) * (dive_tgt - s->dive_env);
        s->fall_live = (s->fall_env > 0.015f || s->dive_env > 0.015f) ? 1 : 0;
        if (s->fall_live) s->fall_phase += dt * (32.0f + 55.0f * s->dive_env);
    }

    int have_loco = (s->loco_active && imp_gate > 0.001f);
    int have_surf = (s->surf_live && imp_gate > 0.001f);
    int have_uh_hum = (s->uh_hum_live && imp_gate > 0.001f);
    int have_glide_wind = (s->glide_wind_live && imp_gate > 0.001f);
    int have_fall = (s->fall_live && imp_gate > 0.001f);
    int have_rain = (s->rain_live && imp_gate > 0.001f);

    if (!have_exp && !have_imp && !have_loco && !have_surf &&
        !have_uh_hum && !have_glide_wind && !have_fall && !have_rain) {
        if (s->vcm_pushed) {
            rh_audio_vcm_clear();
            s->vcm_pushed = 0;
        }
        return;
    }

    float pcm_l0 = s->exp_live ? s->exp_env_l[0] : 0.0f;
    float pcm_l1 = s->exp_live ? s->exp_env_l[1] : 0.0f;
    float pcm_h0 = s->exp_live ? s->exp_env_h[0] : 0.0f;
    float pcm_h1 = s->exp_live ? s->exp_env_h[1] : 0.0f;
    float b_l0 = b_al * s->exp_blast_l, b_l1 = b_al * s->exp_blast_r;
    float b_h0 = b_ah * s->exp_blast_l, b_h1 = b_ah * s->exp_blast_r;
    float e_l0 = fmaxf(pcm_l0, b_l0);
    float e_l1 = fmaxf(pcm_l1, b_l1);
    float e_h0 = fmaxf(pcm_h0, b_h0);
    float e_h1 = fmaxf(pcm_h1, b_h1);
    float e_l_avg = 0.5f * (e_l0 + e_l1);
    float e_h_avg = 0.5f * (e_h0 + e_h1);
    float pcm_l_avg = 0.5f * (pcm_l0 + pcm_l1);
    float pcm_h_avg = 0.5f * (pcm_h0 + pcm_h1);
    float exp_w_l = pcm_l_avg + b_al;
    float exp_w_h = pcm_h_avg + b_ah;
    float exp_fl = exp_w_l > 1e-5f ? (s->exp_hz_l * pcm_l_avg + b_fl * b_al) / exp_w_l : b_fl;
    float exp_fh = exp_w_h > 1e-5f ? (s->exp_hz_h * pcm_h_avg + b_fh * b_ah) / exp_w_h : b_fh;

    float i_al = 0.0f, i_fl = 110.0f, i_ah = 0.0f, i_fh = 260.0f;
    if (have_imp) {
        float hit_g = imp_is_hit ? 1.0f : imp_gate;
        float u = s->imp_dur > 0.0f ? vcm_clampf(s->imp_t / s->imp_dur, 0.0f, 1.0f) : 1.0f;
        i_fl = s->imp_fl0 + (s->imp_fl1 - s->imp_fl0) * u;
        i_al = s->imp_al0 * expf(-s->imp_t / s->imp_tau_l) * hit_g;
        i_fh = s->imp_fh0 + (s->imp_fh1 - s->imp_fh0) * u;
        i_ah = s->imp_ah0 * expf(-s->imp_t / s->imp_tau_h) * hit_g;
        s->imp_t += dt;
        if (s->imp_t >= s->imp_dur) s->imp_active = 0;
    }

    float l_al = 0.0f, r_al = 0.0f, l_ah = 0.0f, r_ah = 0.0f;
    float fl = 80.0f, fh = 240.0f;
    if (have_exp || have_imp) {
        /* Tier 1 (Stage 2B Combat) takes priority; still advance loco timer cleanly if running. */
        if (s->loco_active) {
            s->loco_t += dt;
            if (s->loco_t >= s->loco_dur) s->loco_active = 0;
        }
        l_al = e_l0 + i_al * s->imp_l;
        r_al = e_l1 + i_al * s->imp_r;
        l_ah = e_h0 + i_ah * s->imp_l;
        r_ah = e_h1 + i_ah * s->imp_r;
        float sum_l = e_l_avg + i_al;
        float sum_h = e_h_avg + i_ah;
        fl = sum_l > 1e-5f ? (exp_fl * e_l_avg + i_fl * i_al) / sum_l : 80.0f;
        fh = sum_h > 1e-5f ? (exp_fh * e_h_avg + i_fh * i_ah) / sum_h : 240.0f;
    } else if (have_surf || have_loco || have_uh_hum || have_glide_wind || have_fall) {
        /* Tier 2 (Stage 2C/2D Traversal & Ability: Shield Surf, Footsteps, Horse, Glide, Freefall/Dive, Climb, Ultrahand) */
        float sl = 0.0f, sh = 0.0f, sfl = 80.0f, sfh = 240.0f;
        if (have_surf) {
            float g = s->surf_env * imp_gate;
            float rough = s->surf_mat == AUDIO_MAT_HARD ? 1.0f : s->surf_mat == AUDIO_MAT_MED ? 0.55f :
                          s->surf_mat == AUDIO_MAT_WATER ? 0.20f : 0.25f;
            float base_fl = s->surf_mat == AUDIO_MAT_HARD ? 88.0f : s->surf_mat == AUDIO_MAT_MED ? 74.0f :
                            s->surf_mat == AUDIO_MAT_WATER ? 64.0f : 62.0f;
            float base_fh = s->surf_mat == AUDIO_MAT_HARD ? 260.0f : s->surf_mat == AUDIO_MAT_MED ? 185.0f :
                            s->surf_mat == AUDIO_MAT_WATER ? 215.0f : 220.0f;
            float drv = 0.55f * g + 0.45f * spd01;
            sfl = base_fl + (s->surf_mat == AUDIO_MAT_HARD ? 44.0f : 30.0f) * drv;
            sfh = base_fh + (s->surf_mat == AUDIO_MAT_HARD ? 150.0f : 105.0f) * drv + 45.0f * s->surf_edge_env;
            sl = (0.040f + 0.080f * g + 0.035f * rough * g) * (0.60f + 0.40f * spd01);
            sh = (0.030f + 0.070f * g + 0.045f * rough * g + 0.050f * s->surf_edge_env) * (0.60f + 0.40f * spd01);
            combat_vcm_log_stage2c("surf", surf_frame_edge ? AUDIO_VCM_SURF_EDGE : AUDIO_VCM_SURF_FAST,
                                   s->surf_mat, sl > sh ? sl : sh, s->surf_edge_env, spd01);
        }
        float cl = 0.0f, ch = 0.0f, cfl = 100.0f, cfh = 240.0f;
        if (have_uh_hum) {
            float g = s->uh_hum_env;
            float ufl = 108.0f + 42.0f * g;
            float ufh = 240.0f + 115.0f * g;
            float ul = (0.018f + 0.055f * g) * imp_gate;
            float uh = (0.025f + 0.085f * g) * imp_gate;
            cfl = (cl + ul) > 1e-5f ? (cfl * cl + ufl * ul) / (cl + ul) : ufl;
            cfh = (ch + uh) > 1e-5f ? (cfh * ch + ufh * uh) / (ch + uh) : ufh;
            cl += ul; ch += uh;
            combat_vcm_log_stage2d("uh_hum", AUDIO_VCM_UH_HUM, AUDIO_MAT_DEFAULT, g, ul, uh);
        }
        if (have_glide_wind) {
            float g = s->glide_wind_env;
            float flutter = 0.80f + 0.20f * sinf(s->glide_phase);
            float gfl = 64.0f + 22.0f * g;
            float gfh = 210.0f + 110.0f * g;
            float gl = (0.065f + 0.065f * g) * flutter * imp_gate;
            float gh = (0.085f + 0.085f * g) * (1.12f - 0.12f * flutter) * imp_gate;
            cfl = (cl + gl) > 1e-5f ? (cfl * cl + gfl * gl) / (cl + gl) : gfl;
            cfh = (ch + gh) > 1e-5f ? (cfh * ch + gfh * gh) / (ch + gh) : gfh;
            cl += gl; ch += gh;
            combat_vcm_log_stage2d("glide_wind", AUDIO_VCM_GLIDE_WIND, AUDIO_MAT_SOFT, g, gl, gh);
        }
        if (have_fall) {
            float f = s->fall_env;
            float d = s->dive_env;
            float blend = vcm_clampf(d / 0.28f, 0.0f, 1.0f);
            float gentle = 0.86f + 0.14f * sinf(s->fall_phase);
            float buffet = 0.78f + 0.14f * sinf(s->fall_phase) + 0.08f * sinf(s->fall_phase * 1.73f);
            float slow_fl = 76.0f + 16.0f * f;
            float slow_fh = 225.0f + 60.0f * f;
            float slow_al = (0.032f + 0.045f * f) * gentle;
            float slow_ah = (0.050f + 0.055f * f) * gentle;
            float dive_fl = 58.0f - 10.0f * d;
            float dive_fh = 265.0f + 135.0f * d;
            float dive_al = (0.095f + 0.170f * d) * buffet;
            float dive_ah = (0.115f + 0.175f * d) * (1.08f - 0.08f * buffet);
            float ffl = slow_fl + (dive_fl - slow_fl) * blend;
            float ffh = slow_fh + (dive_fh - slow_fh) * blend;
            float fl_a = (slow_al + (dive_al - slow_al) * blend) * imp_gate;
            float fh_a = (slow_ah + (dive_ah - slow_ah) * blend) * imp_gate;
            cfl = (cl + fl_a) > 1e-5f ? (cfl * cl + ffl * fl_a) / (cl + fl_a) : ffl;
            cfh = (ch + fh_a) > 1e-5f ? (cfh * ch + ffh * fh_a) / (ch + fh_a) : ffh;
            cl += fl_a; ch += fh_a;
            combat_vcm_log_stage2d(d > 0.18f ? "fall_dive" : "fall_slow", AUDIO_VCM_DIVE_WIND, AUDIO_MAT_DEFAULT,
                                   d > 0.18f ? d : f, fl_a, fh_a);
        }
        float t_al = 0.0f, t_fl = 90.0f, t_ah = 0.0f, t_fh = 240.0f;
        if (have_loco) {
            float u = s->loco_dur > 0.0f ? vcm_clampf(s->loco_t / s->loco_dur, 0.0f, 1.0f) : 1.0f;
            float pcm_mod = 1.0f;
            float win_l = 1.0f, win_h = 1.0f;
            if (s->loco_kind == AUDIO_VCM_WATER || s->loco_kind == AUDIO_VCM_WATER_DEEP) {
                pcm_mod = 1.00f + 0.18f * vcm_clampf(s->water_pcm_env * 4.0f, 0.0f, 1.0f);
                win_l = 1.0f - u * u;
                win_h = 1.0f - u;
            }
            t_fl = s->loco_fl0 + (s->loco_fl1 - s->loco_fl0) * u;
            t_al = s->loco_al0 * expf(-s->loco_t / s->loco_tau_l) * imp_gate * pcm_mod * win_l;
            t_fh = s->loco_fh0 + (s->loco_fh1 - s->loco_fh0) * u;
            t_ah = s->loco_ah0 * expf(-s->loco_t / s->loco_tau_h) * imp_gate * pcm_mod * win_h;
            s->loco_t += dt;
            if (s->loco_t >= s->loco_dur) s->loco_active = 0;
        }
        float bg_l = sl + cl;
        float bg_h = sh + ch;
        l_al = bg_l + t_al * s->loco_l;
        r_al = bg_l + t_al * s->loco_r;
        l_ah = bg_h + t_ah * s->loco_l;
        r_ah = bg_h + t_ah * s->loco_r;
        float wl = bg_l + t_al, wh = bg_h + t_ah;
        fl = wl > 1e-5f ? (sfl * sl + cfl * cl + t_fl * t_al) / wl : sfl;
        fh = wh > 1e-5f ? (sfh * sh + cfh * ch + t_fh * t_ah) / wh : sfh;
    } else {
        /* Tier 3 (Stage 2C Rain): organic L/R micro-droplet patter when idle/walking calmly */
        l_al = 0.0f; r_al = 0.0f;
        l_ah = s->rain_drop_a[0] * imp_gate;
        r_ah = s->rain_drop_a[1] * imp_gate;
        fl = 80.0f;
        fh = 0.5f * (s->rain_drop_f[0] + s->rain_drop_f[1]);
        if (fh < 40.0f) fh = 340.0f;
        combat_vcm_log_stage2c("rain", AUDIO_VCM_RAIN, AUDIO_MAT_WATER, s->rain_env, l_ah, r_ah);
    }

    int vcm_mode = have_exp ? RH_AUDIO_VCM_BLEND : (imp_is_hit ? RH_AUDIO_VCM_REPLACE : RH_AUDIO_VCM_YIELD);
    rh_audio_vcm_set_ex(l_al, fl, l_ah, fh, r_al, fl, r_ah, fh, vcm_mode);
    s->vcm_pushed = 1;
}
#else
void audio_mixer_rh_flush(void) {}
uint64_t audio_mixer_blood_moon_ns(void) { return 0; }
int audio_mixer_surf_telemetry(uint64_t now_ns, int *out_mat, int *out_edge, float *out_level) {
    (void)now_ns;
    if (out_mat) *out_mat = AUDIO_MAT_DEFAULT;
    if (out_edge) *out_edge = 0;
    if (out_level) *out_level = 0.0f;
    return 0;
}
#endif

static unsigned audio_revision(const AudioRenderer *r) { unsigned byte = r->revision >> 24; return byte >= '0' ? byte - '0' : 0; }
static void report_once(Mixer *m, unsigned bit, const char *msg, int value) {
    if (m->reported & (1u << bit)) return;
    m->reported |= 1u << bit;
    rt_log("audio: %s (%d)", msg, value);
}

// ---- output: SDL3 audio stream fed from the ring
// How much audio the output waits for before it starts, and again after an underrun: TOTK_AUDIO_PREFILL_MS rounded up
// to whole 5 ms render blocks. Returns -1 for a value outside 0..500 ms.
// The Linux default is higher: at 20 ms PipeWire's queue (max(prefill, two 1024-sample periods)) underran
// thousands of times within minutes in busy scenes, and 60 ms removed the underruns.
#ifdef __linux__
#define PREFILL_DEFAULT_MS 60
#else
#define PREFILL_DEFAULT_MS 20
#endif
static int prefill_blocks_for(const char *e) {
    if (!e || !*e) return PREFILL_DEFAULT_MS / 5;
    char *end;
    double ms = strtod(e, &end);
    if (end == e || *end || !(ms >= 0) || ms > 500) return -1;
    return (int)ceil(ms / 5.0);
}

// TOTK_AUDIO_DEVICE: the playback device by the name SDL reports (SDL_GetAudioDeviceName), since SDL's device ids
// change between runs. Unset, empty or "default": the system default, which SDL follows when Windows changes it.
static int device_is_default(const char *want) { return !want || !*want || !strcmp(want, "default"); }

// The device for `want`: the first playback device of that name, *found 1; else the system default, *found 0 for a name
// SDL does not list (unplugged). The default asks SDL nothing.
static SDL_AudioDeviceID device_pick(const char *want, int *found) {
    *found = 1;
    if (device_is_default(want)) return SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    int n = 0;
    SDL_AudioDeviceID *ids = SDL_GetAudioPlaybackDevices(&n), id = 0;
    for (int i = 0; ids && i < n && !id; i++) {
        const char *name = SDL_GetAudioDeviceName(ids[i]);
        if (name && !strcmp(name, want)) id = ids[i];
    }
    SDL_free(ids);
    *found = id != 0;
    return id ? id : SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
}

int audio_output_devices(char (*names)[AUDIO_DEVICE_NAME_MAX], int max) {
    if (!SDL_WasInit(SDL_INIT_AUDIO)) return 0;   // TOTK_AUDIO=none or no output: nothing to pick
    int n = 0, k = 0;
    SDL_AudioDeviceID *ids = SDL_GetAudioPlaybackDevices(&n);
    for (int i = 0; ids && i < n && k < max; i++) {
        const char *name = SDL_GetAudioDeviceName(ids[i]);
        if (name && *name && strlen(name) < AUDIO_DEVICE_NAME_MAX) snprintf(names[k++], AUDIO_DEVICE_NAME_MAX, "%s", name);
    }
    SDL_free(ids);
    return k;
}

// TOTK_AUDIO_CHANNELS: the output channels of this run, decided once. stereo gives 2; 5.1 gives 6 (FL FR C LFE RL RR,
// the device sink's order and SDL's); auto gives 6 when the chosen playback device (TOTK_AUDIO_DEVICE at start, the
// system default without one) has at least six channels (a 5.1
// or 7.1 speaker setup in Windows; SDL places 5.1 on 7.1) and 2 otherwise. IAudioDevice reports the same count to the
// game (GetActiveChannelCount), which picks its sink layout from it. TOTK_AUDIO=none: 2, without touching SDL.
static int output_channels(void) {
    static _Atomic int decided;
    int n = atomic_load(&decided);
    if (n) return n;
    const char *want = cfg_value("TOTK_AUDIO_CHANNELS"), *mode = cfg_get("TOTK_AUDIO");
    if ((mode && !strcmp(mode, "none")) || cfg_get("TOTK_AUDIO_OFF")) n = 2;
    else if (!strcmp(want, "5.1")) n = 6;
    else if (!strcmp(want, "stereo")) n = 2;
    else {
        SDL_AudioSpec dev = {0};
        int found, ok = SDL_InitSubSystem(SDL_INIT_AUDIO);
        SDL_AudioDeviceID id = ok ? device_pick(cfg_get("TOTK_AUDIO_DEVICE"), &found) : 0;
        n = ok && SDL_GetAudioDeviceFormat(id, &dev, NULL) && dev.channels >= 6 ? 6 : 2;
        const char *name = ok ? SDL_GetAudioDeviceName(id) : NULL;
        rt_log("audio: TOTK_AUDIO_CHANNELS=auto: device '%s' has %d channels, output %s", name ? name : "?",
               dev.channels, n == 6 ? "5.1" : "stereo");
    }
    int expected = 0;
    return atomic_compare_exchange_strong(&decided, &expected, n) ? n : expected;
}

// Fills `frames` output frames from the ring (zeros for what is missing). Lock-free; runs on SDL's audio thread.
static void ring_pull(Mixer *m, float *out, uint32_t frames) {
    const int oc = m->channels;
    atomic_fetch_add(&m->callback_frames, frames);
    unsigned epoch = atomic_load_explicit(&m->stop_epoch, memory_order_acquire);
    uint64_t rd = atomic_load(&m->rd), wr = atomic_load_explicit(&m->wr, memory_order_acquire), have = wr - rd;
    if (epoch != m->callback_epoch) {   // the renderer stopped: drop what was queued before the stop
        uint64_t until = atomic_load_explicit(&m->flush_until, memory_order_acquire);
        if (until > rd) {
            rd = until < wr ? until : wr;
            atomic_store_explicit(&m->rd, rd, memory_order_release);
        }
        have = wr - rd;
        m->callback_epoch = epoch;
        m->ready = 0;
    }
    if (!atomic_load_explicit(&m->playing, memory_order_acquire)) {
        memset(out, 0, (size_t)frames * oc * sizeof(float));
        m->ready = 0;
        atomic_store_explicit(&m->rd, wr, memory_order_release);
        return;
    }
    uint64_t prefill = (uint64_t)m->frame * (uint64_t)m->prefill;
    if (prefill < frames) prefill = frames;
    if (prefill > RING_FRAMES) prefill = RING_FRAMES;
    if (!m->ready) {
        if (have < prefill) {
            memset(out, 0, (size_t)frames * oc * sizeof(float));
            return;
        }
        m->ready = 1;
    }
    uint64_t keep = (prefill > (uint64_t)m->target ? prefill : (uint64_t)m->target) + frames;
    uint64_t slack = (uint64_t)m->rate * QUEUE_SLACK_MS / 1000;
    if (have > keep + slack) {   // piled up while the device stalled: skip the oldest, keep target + request
        atomic_fetch_add(&m->skipped_frames, have - keep);
        rd = wr - keep;
        have = keep;
    }
    uint32_t n = frames < have ? frames : (uint32_t)have;
    uint64_t nonzero = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t k = (rd + i) % RING_FRAMES;
        int sound = 0;
        for (int c = 0; c < oc; c++) {
            out[oc * i + c] = m->ring[oc * k + c];
            sound |= out[oc * i + c] != 0;
        }
        nonzero += sound;
    }
    atomic_fetch_add(&m->callback_nonzero, nonzero);
    if (n < frames) {
        memset(out + (size_t)oc * n, 0, (size_t)(frames - n) * oc * sizeof(float));
        atomic_fetch_add(&m->underruns, 1);
        atomic_fetch_add(&m->missing_frames, frames - n);
        m->ready = 0;
    }
    atomic_store_explicit(&m->rd, rd + n, memory_order_release);
}

static void SDLCALL sdl_pull(void *user, SDL_AudioStream *stream, int additional, int total) {
    (void)total;
    Mixer *m = user;
    float tmp[OUT_MAX * 1024];
    const uint32_t frame_bytes = (uint32_t)m->channels * sizeof(float);
    atomic_store_explicit(&m->pulled_ns, kern_now_ns(), memory_order_release);
    while (additional > 0) {
        uint32_t frames = (uint32_t)additional / frame_bytes;
        if (!frames) break;
        if (frames > 1024) frames = 1024;
        ring_pull(m, tmp, frames);
        if (!SDL_PutAudioStreamData(stream, tmp, (int)(frames * frame_bytes))) break;
        additional -= (int)(frames * frame_bytes);
    }
}

// The pacing figures of the stream's device: its period, the output target and the stall time. Set before the stream
// is resumed; the render thread reads target and stall_ns while a switch sets them (audio_mixer_pace_ns).
static void output_timing(Mixer *m, SDL_AudioSpec *dev) {
    int period = 0;
    if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(m->stream), dev, &period) || period <= 0) period = m->frame;
    m->period = period;
    int target = m->frame * m->prefill > 2 * period ? m->frame * m->prefill : 2 * period;
    __atomic_store_n(&m->target, target > RING_FRAMES / 2 ? RING_FRAMES / 2 : target, __ATOMIC_RELAXED);
    uint64_t period_ns = (uint64_t)period * 1000000000ull / (uint64_t)m->rate;
    __atomic_store_n(&m->stall_ns, 4 * period_ns > STALL_MS * 1000000ull ? 4 * period_ns : STALL_MS * 1000000ull,
                     __ATOMIC_RELAXED);
}

static void output_log(Mixer *m, const char *what, const SDL_AudioSpec *dev) {
    const char *name = SDL_GetAudioDeviceName(SDL_GetAudioStreamDevice(m->stream));
    rt_log("audio: SDL device '%s' %s, %d Hz %s float (device %d channels), prefill %d ms, device period %d frames; "
           "the device paces rendering at %.1f ms queued", name ? name : "?", what, m->rate,
           m->channels == 6 ? "5.1" : "stereo", dev->channels, m->prefill * 5, m->period, m->target * 1000.0 / m->rate);
}

static void output_worker_start(Mixer *m);

static void output_open(Mixer *m, int rate) {
    const char *mode = cfg_get("TOTK_AUDIO");
    if ((mode && !strcmp(mode, "none")) || cfg_get("TOTK_AUDIO_OFF")) {
        rt_log("audio: TOTK_AUDIO=none: mixing without a device");
        return;
    }
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        rt_log("audio: SDL audio init failed (%s): mixing without sound", SDL_GetError());
        return;
    }
    const char *want = cfg_get("TOTK_AUDIO_DEVICE");
    int found;
    m->open_id = device_pick(want, &found);
    if (!found) rt_log("audio: TOTK_AUDIO_DEVICE '%s' is not connected: the system default plays", want);
    SDL_AudioSpec spec = {SDL_AUDIO_F32, m->channels, rate};
    m->stream = SDL_OpenAudioDeviceStream(m->open_id, &spec, sdl_pull, m);
    if (!m->stream) {
        rt_log("audio: no output device (%s): mixing without sound", SDL_GetError());
        return;
    }
    SDL_AudioSpec dev = {0};
    output_timing(m, &dev);
    if (!SDL_ResumeAudioStreamDevice(m->stream)) {
        rt_log("audio: starting the output failed (%s): mixing without sound", SDL_GetError());
        SDL_DestroyAudioStream(m->stream);
        m->stream = NULL;
        return;
    }
    m->device_ok = 1;
    output_log(m, "opened", &dev);
    m->watch_ver = cfg_version();
    if (!device_is_default(want)) output_worker_start(m);   // watches the chosen device from the start
}

// ---- switching the output device while the game plays (TOTK_AUDIO_DEVICE is live)
// One worker thread per mixer, started when a device is first chosen, owns the stream from then on: it opens the new
// device (tens of ms) off the render thread, so the game's audio never waits for it. Once a second, and at once when
// cfg changes, it resolves the setting again: a chosen device that disappears falls back to the system default, and the
// output returns to it within a second of it being plugged in again. SDL's device events are not used: on Windows
// nothing pumps SDL's event queue (the window is Win32, gfx_window_win.c), while SDL's device list stays current.

// Moves the output to device `id` with the same spec; SDL converts to the device's own format and channels.
static void output_switch(Mixer *m, SDL_AudioDeviceID id) {
    SDL_AudioSpec spec = {SDL_AUDIO_F32, m->channels, m->rate};
    SDL_AudioStream *s = SDL_OpenAudioDeviceStream(id, &spec, sdl_pull, m);   // opens paused: no callback yet
    if (!s) {
        const char *name = SDL_GetAudioDeviceName(id);
        rt_log("audio: opening device '%s' failed (%s): the output stays where it was", name ? name : "?",
               SDL_GetError());
        m->failed_id = id;   // not tried again until the setting or the device list leads elsewhere
        return;
    }
    SDL_DestroyAudioStream(m->stream);   // closes the old device; returns once its callback has finished
    m->stream = s;
    m->open_id = id;
    m->failed_id = 0;
    // No callback runs until the resume: its prefill starts over, and the render thread paces by its timer (pulled_ns
    // 0) until the new device asks for audio. The ring and the game go on; ring_pull trims what piled up meanwhile.
    m->ready = 0;
    atomic_store_explicit(&m->pulled_ns, 0, memory_order_release);
    SDL_AudioSpec dev = {0};
    output_timing(m, &dev);
    if (!SDL_ResumeAudioStreamDevice(s)) rt_log("audio: starting the output failed (%s)", SDL_GetError());
    output_log(m, "switched to", &dev);
}

static void output_worker(void *p) {
    Mixer *m = p;
    while (!atomic_load(&m->worker_quit)) {
        const char *want = cfg_get("TOTK_AUDIO_DEVICE");
        int found;
        SDL_AudioDeviceID id = device_pick(want, &found);
        if (id != m->open_id && id != m->failed_id) {
            if (!found) rt_log("audio: TOTK_AUDIO_DEVICE '%s' is not connected: switching to the system default", want);
            output_switch(m, id);
        }
        if (id == m->open_id) m->failed_id = 0;
        plat_event_wait_ns(&m->wake, 1000000000ull);
    }
}

static void output_worker_start(Mixer *m) {
    plat_event_init(&m->wake, 0, 0);
    m->worker = plat_thread_new(output_worker, m, "audio-out");
    if (!m->worker) rt_log("audio: no output worker thread: the device stays as it is until the next start");
}

// Render thread: wakes the worker when cfg changed, or starts it when a device is chosen for the first time. Until the
// worker runs the stream plays on the system default (output_open), so an unset setting costs this check alone.
static void output_watch(Mixer *m) {
    unsigned ver = cfg_version();
    if (ver == m->watch_ver) return;
    m->watch_ver = ver;
    if (m->worker) plat_event_set(&m->wake);
    else if (!device_is_default(cfg_get("TOTK_AUDIO_DEVICE"))) output_worker_start(m);
}

int64_t audio_mixer_pace_ns(AudioRenderer *r, uint64_t now) {
    Mixer *m = r->mixer;
    if (m && m->device_ok) output_watch(m);
    if (!m || !m->device_ok || !atomic_load_explicit(&m->playing, memory_order_acquire)) return -1;
    uint64_t pulled = atomic_load_explicit(&m->pulled_ns, memory_order_acquire);
    if (!pulled || (now > pulled && now - pulled > __atomic_load_n(&m->stall_ns, __ATOMIC_RELAXED))) return -1;
    uint64_t have = atomic_load(&m->wr) - atomic_load_explicit(&m->rd, memory_order_acquire);
    uint64_t target = (uint64_t)__atomic_load_n(&m->target, __ATOMIC_RELAXED);
    if (have < target) return 0;
    int64_t ns = (int64_t)((have - target + 1) * 1000000000ull / (uint64_t)m->rate);
    return ns < 500000 ? 500000 : ns;   // until the device has taken it below the target
}

// Render thread only.
static void output_push(Mixer *m, const float *out, int frames) {
    const int oc = m->channels;
    uint64_t wr = atomic_load(&m->wr), rd = atomic_load_explicit(&m->rd, memory_order_acquire);
    if (m->device_ok && wr + (uint64_t)frames - rd > RING_FRAMES) {   // device stalled: drop this frame
        atomic_fetch_add(&m->overruns, 1);
        return;
    }
    for (int i = 0; i < frames; i++) {
        uint64_t k = (wr + (uint64_t)i) % RING_FRAMES;
        memcpy(&m->ring[oc * k], &out[oc * i], (size_t)oc * sizeof(float));
    }
    atomic_store_explicit(&m->wr, wr + (uint64_t)frames, memory_order_release);
    if (!m->device_ok) atomic_store(&m->rd, wr + (uint64_t)frames);   // no device: the ring only keeps the latest frames
}

// TOTK_AUDIO_DUMP=<path>: the sink mix before the clamp as raw interleaved float32 stereo, and every 5 s one log line with
// how many frames were rendered less than 1 ms after the one before (a burst refill). File writes on the render thread:
// for diagnosis only.
static void sink_dump(const float *raw, int frames) {
    static FILE *f;
    static int opened;
    static uint64_t last, window_start, total, bursts;
    if (!opened) {
        opened = 1;
        const char *path = cfg_get("TOTK_AUDIO_DUMP");
        if (path && *path) f = fopen(path, "wb");
    }
    if (!f) return;
    fwrite(raw, sizeof(float), (size_t)frames * 2, f);
    uint64_t now = kern_now_ns();
    total++;
    if (last && now - last < 1000000ull) bursts++;
    last = now;
    if (!window_start) window_start = now;
    if (now - window_start >= 5000000000ull) {
        rt_log("audio: dump: %llu frames in %.1f s, %llu rendered under 1 ms after the previous", (unsigned long long)total,
               (now - window_start) / 1e9, (unsigned long long)bursts);
        total = bursts = 0;
        window_start = now;
        fflush(f);
    }
}

// Level meter (TOTK_TRACE=audio): one line per 5 s of output, and the first nonzero frame.
static void level_note(AudioRenderer *r, Mixer *m, const float *out, int frames) {
    if (!(rt_trace & RT_TRACE_AUDIO)) return;
    int sound = 0;
    for (int k = 0; k < m->channels * frames; k++) {
        double x = out[k];
        m->level_sum += x * x;
        if (fabs(x) > m->level_peak) m->level_peak = fabs(x);
        if (x != 0) sound = 1;
    }
    m->level_count += (uint64_t)m->channels * (uint64_t)frames;
    m->level_frames += (uint64_t)frames;
    if (sound && !m->first_sound_logged) {
        m->first_sound_logged = 1;
        rt_log("audio: first nonzero output after %llu frames", (unsigned long long)r->elapsed_frames);
    }
    if (m->level_frames >= (uint64_t)r->param.sample_rate * 5) {
        uint64_t wr = atomic_load(&m->wr), queued = wr - atomic_load(&m->rd);
        rt_log("audio: level rms %.4f peak %.4f over %.1f s; written %llu frames, underruns %llu, overruns %llu, "
               "missing frames %llu, callback frames %llu (nonzero %llu), queued %.1f ms, skipped %llu frames",
               sqrt(m->level_sum / (double)m->level_count), m->level_peak, m->level_frames / (double)r->param.sample_rate,
               (unsigned long long)wr, (unsigned long long)atomic_load(&m->underruns),
               (unsigned long long)atomic_load(&m->overruns), (unsigned long long)atomic_load(&m->missing_frames),
               (unsigned long long)atomic_load(&m->callback_frames), (unsigned long long)atomic_load(&m->callback_nonzero),
               queued * 1000.0 / r->param.sample_rate, (unsigned long long)atomic_load(&m->skipped_frames));
        m->level_sum = m->level_peak = 0;
        m->level_count = m->level_frames = 0;
    }
}

void audio_mixer_open(AudioRenderer *r) {
    Mixer *m = calloc(1, sizeof *m);
    if (!m) rt_fatal("audio mixer allocation");
    m->frame = r->param.sample_count;
    m->nbuf = r->param.mix_buffer_count;
    m->rate = r->param.sample_rate;
    if (m->frame <= 0 || m->frame > MAX_FRAME || m->nbuf <= 0 || m->nbuf > 512) rt_fatal("audio mixer frame / buffer count");
    m->buf = calloc((size_t)m->nbuf * (size_t)m->frame, sizeof(float));
    m->offset = calloc((size_t)r->param.submix_count + 1, sizeof(int));
    m->nsplit = r->param.splitter_count;
    m->ndest = r->param.splitter_destination_count;
    m->split = calloc((size_t)(m->nsplit ? m->nsplit : 1), sizeof *m->split);
    m->dest = calloc((size_t)(m->ndest ? m->ndest : 1), sizeof *m->dest);
    if (!m->buf || !m->offset || !m->split || !m->dest) rt_fatal("audio mixer tables");
    m->effect = calloc((size_t)(r->param.effect_count ? r->param.effect_count : 1), sizeof *m->effect);
    m->effect_order = calloc((size_t)(r->param.effect_count ? r->param.effect_count : 1), sizeof *m->effect_order);
    if (!m->effect || !m->effect_order) rt_fatal("audio effect tables");
    size_t sinks = (size_t)r->param.sink_count;
    m->sink_address = calloc(sinks, sizeof(uint64_t));
    m->sink_size = calloc(sinks, sizeof(uint32_t));
    m->sink_offset = calloc(sinks, sizeof(uint32_t));
    m->sink_old = calloc(sinks, sizeof(uint32_t));
    m->sink_written = calloc(sinks, sizeof(uint32_t));
    if (!m->sink_address || !m->sink_size || !m->sink_offset || !m->sink_old || !m->sink_written)
        rt_fatal("audio sink state allocation");
    const char *pe = cfg_get("TOTK_AUDIO_PREFILL_MS");
    m->prefill = prefill_blocks_for(pe);
    if (m->prefill < 0) {
        rt_log("audio: TOTK_AUDIO_PREFILL_MS=%s is not 0..500 ms: using %d", pe, PREFILL_DEFAULT_MS);
        m->prefill = PREFILL_DEFAULT_MS / 5;
    }
    m->channels = output_channels();
    r->mixer = m;
    atomic_store(&m->playing, r->state == 0);
    output_open(m, r->param.sample_rate);
}

void audio_mixer_set_running(AudioRenderer *r, int running) {
    Mixer *m = r->mixer;
    if (!m) return;
    if (!running) {
        atomic_store_explicit(&m->flush_until, atomic_load_explicit(&m->wr, memory_order_acquire), memory_order_release);
        atomic_fetch_add_explicit(&m->stop_epoch, 1, memory_order_release);
    }
    atomic_store_explicit(&m->playing, running, memory_order_release);
}

void audio_mixer_close(AudioRenderer *r) {
    Mixer *m = r->mixer;
    if (!m) return;
#ifdef _WIN32
    combat_vcm_reset();
#endif
    if (m->worker) {   // the render thread is joined: nothing wakes or starts the worker any more
        atomic_store(&m->worker_quit, 1);
        plat_event_set(&m->wake);
        plat_thread_join(m->worker);
    }
    if (m->stream) {   // destroying the stream closes the device and waits for the callback to finish
        SDL_DestroyAudioStream(m->stream);
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
    for (int i = 0; i < m->nsplit; i++) free(m->split[i].ids);
    for (int i = 0; i < r->param.effect_count; i++) {
        audio_reverb_free(m->effect[i].reverb);
        audio_effect_free(m->effect[i].dsp);
        free(m->effect[i].delay);
    }
    free(m->sink_address);
    free(m->sink_size);
    free(m->sink_offset);
    free(m->sink_old);
    free(m->sink_written);
    free(m->effect);
    free(m->effect_order);
    free(m->buf);
    free(m->offset);
    free(m->split);
    free(m->dest);
    free(m);
    r->mixer = NULL;
}

/* ---------- routing input: splitters and mixes ---------- */
static void splitters_update(AudioRenderer *r, const uint8_t *p, uint32_t n) {
    Mixer *m = r->mixer;
    if (!n) return;
    uint32_t hdr[3];
    if (n < 0x20) rt_fatal("audio splitter section header");
    memcpy(hdr, p, 12);
    if (hdr[0] != 0x48444e53u) rt_fatal("audio splitter header magic (SNDH)");
    uint32_t ni = hdr[1], nd = hdr[2], at = 0x20;
    for (uint32_t i = 0; i < ni; i++) {
        uint32_t h[4]; if (at + 16 > n) rt_fatal("audio splitter info overruns section");
        memcpy(h, p + at, 16); at += 16;
        if (h[0] != 0x49444e53u || h[1] >= (uint32_t)m->nsplit || h[3] > (uint32_t)m->ndest || at + 4u * h[3] > n) {
            rt_log("audio: splitter info %u at %#x: %08x %08x %08x %08x (section %u bytes, infos %u, destinations %u)", i, at - 16, h[0], h[1], h[2], h[3], n, ni, nd);
            rt_fatal("audio splitter info (SNDI)");
        }
        SplitInfo *s = &m->split[h[1]]; free(s->ids);
        s->ndest = (int32_t)h[3]; s->ids = calloc(h[3] ? h[3] : 1, sizeof(int32_t));
        if (!s->ids) rt_fatal("audio splitter destinations");
        memcpy(s->ids, p + at, 4u * h[3]); at += 4u * h[3] + 12;   /* 12 reserved bytes follow the ids (measured, TOTK REV11) */
        if (at > n) rt_fatal("audio splitter info padding overruns section");
        for (uint32_t k = 0; k < h[3]; k++) if (s->ids[k] < 0 || s->ids[k] >= m->ndest) rt_fatal("audio splitter destination id");
    }
    for (uint32_t i = 0; i < nd; i++) {
        unsigned rev=(r->revision>>24)-'0',stride=rev>=15?0xa8:rev>=12?0x90:0x70;
        uint8_t e[0xa8]={0}; if (at>n||stride>n-at) rt_fatal("audio splitter destination overruns section");
        memcpy(e, p + at, stride); at += stride;
        uint32_t magic, id; int32_t dst; memcpy(&magic, e, 4); memcpy(&id, e + 4, 4); memcpy(&dst, e + 0x68, 4);
        if (magic != 0x44444e53u || id >= (uint32_t)m->ndest) rt_fatal("audio splitter destination (SNDD)");
        SplitDest *d = &m->dest[id]; memcpy(d->vol, e + 8, sizeof d->vol); d->dest = dst;
        d->used=e[rev>=15?0x9c:rev>=12?0x84:0x6c];
        for(unsigned f=0;f<2;f++){
            AudrenBiquadFloat b={0};
            if(rev>=15)memcpy(&b,e+0x6c+f*sizeof b,sizeof b);
            else if(rev>=12){AudrenBiquad q;memcpy(&q,e+0x6c+f*sizeof q,sizeof q);b.enable=q.enable;for(unsigned c=0;c<3;c++)b.numerator[c]=q.numerator[c]/16384.0f;for(unsigned c=0;c<2;c++)b.denominator[c]=q.denominator[c]/16384.0f;}
            if(b.enable){for(unsigned c=0;c<3;c++)if(!isfinite(b.numerator[c]))rt_fatal("audio splitter nonfinite numerator");for(unsigned c=0;c<2;c++)if(!isfinite(b.denominator[c]))rt_fatal("audio splitter nonfinite denominator");}
            if(!b.enable||!d->biquads[f].enable||!d->used)memset(d->state[f],0,sizeof d->state[f]);
            d->biquads[f]=b;
        }
    }
    if (at <= n && n - at < 16) at = n;   /* the section is padded to 16 bytes; the padding is not cleared by the game (measured) */
    if (at != n) { rt_log("audio: splitter section %u bytes, parsed %u (infos %u, destinations %u)", n, at, ni, nd); rt_fatal("audio splitter section size"); }
}
void audio_mixer_update_routing(AudioRenderer *r, const uint8_t *splitters, uint32_t splitter_bytes, const uint8_t *mixes, uint32_t mix_bytes, int mix_count) {
    splitters_update(r, splitters, splitter_bytes);
    if (mix_bytes == (uint32_t)mix_count * sizeof(AudrenMixIn)) { memcpy(r->mixes, mixes, mix_bytes); return; }
    /* MixInParameterDirtyOnly: 0x20-byte header {u32 magic 0xCAFEBABE, u32 count, pad} followed by the dirty mixes */
    if (mix_bytes >= 0x20 && (mix_bytes - 0x20) % sizeof(AudrenMixIn) == 0) {
        uint32_t magic, n; memcpy(&magic, mixes, 4); memcpy(&n, mixes + 4, 4);
        if (magic != 0xcafebabeu || n * sizeof(AudrenMixIn) != mix_bytes - 0x20) rt_fatal("audio dirty mix header");
        for (uint32_t i = 0; i < n; i++) {
            AudrenMixIn m; memcpy(&m, mixes + 0x20 + i * sizeof m, sizeof m);
            if (m.mix_id < 0 || m.mix_id >= mix_count) rt_fatal("audio mix id");
            r->mixes[m.mix_id] = m;
        }
        return;
    }
    rt_log("audio: mix section %u bytes for %d mixes", mix_bytes, mix_count);
    rt_fatal("audio mix section size");
}

/* Effect parameters arrive once per IPC update, while the DSP may process multiple frames. */
void audio_mixer_update_effects(AudioRenderer *r) {
    Mixer *m = r->mixer;
    for (int i=0;i<r->param.effect_count;i++) {
        const AudrenEffectIn *e=&r->effects[i]; EffectState *s=&m->effect[i];
        unsigned revision=audio_revision(r);
        int reset=e->is_new || s->type!=e->type;
        if(reset){audio_effect_free(s->dsp);s->dsp=NULL;memset(s->biquad_z,0,sizeof s->biquad_z);}
        if(e->type==3 || e->type==4 || e->type==9) {
            unsigned status,channels;int dimensions_changed=0;
            if(e->type==3){AudrenDelayParam p,old;memcpy(&p,e->specific,sizeof p);memcpy(&old,s->wire,sizeof old);status=p.status;channels=p.channels;dimensions_changed=p.channels!=old.channels || p.sample_rate!=old.sample_rate || p.delay_max!=old.delay_max;}
            else if(e->type==4){AudrenReverbParam p,old;memcpy(&p,e->specific,sizeof p);memcpy(&old,s->wire,sizeof old);status=p.status;channels=p.channels;dimensions_changed=p.channels!=old.channels || p.sample_rate!=old.sample_rate;}
            else {AudrenCompressorParam p,old;memcpy(&p,e->specific,sizeof p);memcpy(&old,s->wire,sizeof old);status=p.status;channels=p.channels;dimensions_changed=p.channels!=old.channels;}
            if(status==0 || dimensions_changed){audio_effect_free(s->dsp);s->dsp=NULL;}
            if(e->enabled && channels){if(!s->dsp)s->dsp=audio_effect_create(e->type,e->specific,revision);else audio_effect_update(s->dsp,e->specific);}
        } else if(s->dsp){audio_effect_free(s->dsp);s->dsp=NULL;}
        if(e->type==6){
            unsigned status;
            if(revision>=15){AudrenBiquadEffectV2 p;memcpy(&p,e->specific,sizeof p);s->biquad_channels=p.channels;status=p.status;memcpy(s->numerator,p.numerator,sizeof p.numerator);memcpy(s->denominator,p.denominator,sizeof p.denominator);}
            else {AudrenBiquadEffectV1 p;memcpy(&p,e->specific,sizeof p);s->biquad_channels=p.channels;status=p.status;for(int k=0;k<3;k++)s->numerator[k]=p.numerator[k]/16384.f;for(int k=0;k<2;k++)s->denominator[k]=p.denominator[k]/16384.f;}
            if(status==0 || (status==1 && revision<6))memset(s->biquad_z,0,sizeof s->biquad_z);
            if(e->enabled && (s->biquad_channels<1 || s->biquad_channels>6))rt_fatal("biquad effect channel count");
        }
        s->type=e->type;memcpy(s->wire,e->specific,sizeof s->wire);
        if(e->type!=5 || e->is_new) { audio_reverb_free(s->reverb); s->reverb=NULL; s->pending=1; }
        if(e->type==7) {
            AudrenLimiterParam p; memcpy(&p,e->specific,sizeof p);
            if(e->is_new || !s->delay || p.status==0 || p.channels!=s->channels || p.delay_max!=s->delay_max) {
                free(s->delay);s->delay=NULL;s->delay_max=p.delay_max;s->channels=p.channels;
                memset(s->detector,0,sizeof s->detector);memset(s->position,0,sizeof s->position);
                for(int c=0;c<6;c++)s->compression[c]=s->minimum[c]=1;
                memset(s->peak,0,sizeof s->peak);
                if(e->enabled) {
                    if(p.channels<1 || p.channels>6 || p.delay_max<1 || p.delay_max>192000)rt_fatal("limiter delay dimensions");
                    s->delay=calloc((size_t)p.channels*p.delay_max,sizeof(float));if(!s->delay)rt_fatal("limiter delay allocation");
                }
            }
            if(p.statistics_reset) { memset(s->peak,0,sizeof s->peak); for(int c=0;c<6;c++)s->minimum[c]=1; }
        } else if(s->delay) { free(s->delay);s->delay=NULL; }
        if(e->type!=5) continue;
        Reverb3dParam p; memcpy(&p,e->specific,sizeof p);
        if(s->reverb && p.sample_rate!=s->param.sample_rate) { audio_reverb_free(s->reverb); s->reverb=NULL; }
        if(memcmp(&p,&s->param,72) || p.status<2) s->pending=1;
        s->param=p;
    }
}

/* ---------- voice decoding along the voice clock's sample path ---------- */
typedef struct { ServerVoice *v; unsigned index; uint64_t offset; int32_t loops; uint8_t valid[4]; int ended; int16_t h1, h2; int32_t abuf; uint64_t aat; } Walk;
static int fmt_bytes(int f) { return f == FMT_PCM8 ? 1 : f == FMT_PCM16 ? 2 : f==FMT_PCM24?3:f == FMT_PCM32 || f == FMT_PCMF32 ? 4 : 0; }
/* DSP-ADPCM: 8-byte frames of a predictor/scale byte and 14 4-bit samples; the history runs across samples. */
static int16_t adpcm_next(Walk *w, const AudrenWaveBuffer *b, const int16_t *coef, uint64_t i) {
    const uint8_t *d = (const uint8_t *)(uintptr_t)b->address;
    uint64_t frame = i / 14, nib = i % 14;
    if ((frame + 1) * 8 > b->size) return 0;
    uint8_t ps = d[frame * 8]; int scale = 1 << (ps & 15), pred = (ps >> 4) & 7;
    int n = (d[frame * 8 + 1 + nib / 2] >> ((nib & 1) ? 0 : 4)) & 15; if (n >= 8) n -= 16;
    int64_t s = (int64_t)n * scale * 2048 + 1024 + (int64_t)coef[pred * 2] * w->h1 + (int64_t)coef[pred * 2 + 1] * w->h2;
    s >>= 11; if (s > 32767) s = 32767; if (s < -32768) s = -32768;
    w->h2 = w->h1; w->h1 = (int16_t)s; return (int16_t)s;
}
static float sample_at(Walk *w, int ch) {
    if (w->ended || !w->valid[w->index]) return 0;
    ServerVoice *v = w->v; const AudrenWaveBuffer *b = &v->buffers[w->index];
    uint64_t i = (uint64_t)b->start + w->offset; int f = v->in.sample_format, cc = (int)v->in.channel_count;
    if (f == FMT_ADPCM) {
        if (cc != 1 || !v->in.extra_address || v->in.extra_size < 32) return 0;
        const int16_t *coef = (const int16_t *)(uintptr_t)v->in.extra_address;
        if (w->abuf != (int32_t)w->index || w->aat > i + 1) {   /* (re)start this buffer: from its context, else from the frame boundary with carried history */
            w->abuf = (int32_t)w->index;
            if (b->context_address && b->context_size >= 6) { const int16_t *c = (const int16_t *)(uintptr_t)b->context_address; w->h1 = c[1]; w->h2 = c[2]; w->aat = (uint64_t)b->start; }
            else w->aat = (uint64_t)b->start - (uint64_t)b->start % 14;
            if (i < w->aat) w->aat = i;
        }
        while (w->aat <= i) adpcm_next(w, b, coef, w->aat++);
        return w->h1 / 32768.0f;
    }
    int bytes = fmt_bytes(f); if (!bytes || ch >= cc) return 0;
    uint64_t at = (i * (uint64_t)cc + (uint64_t)ch) * (uint64_t)bytes;
    if (at + (uint64_t)bytes > b->size) return 0;
    const uint8_t *p = (const uint8_t *)(uintptr_t)b->address + at;
    switch (f) {
    case FMT_PCM8: return (int8_t)p[0] / 128.0f;
    case FMT_PCM16: { int16_t s; memcpy(&s, p, 2); return s / 32768.0f; }
    case FMT_PCM24: {uint32_t word=(uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16;return ((int32_t)(word<<8)>>8)/8388608.f;}
    case FMT_PCM32: { int32_t s; memcpy(&s, p, 4); return (float)(s / 2147483648.0); }
    default: { float s; memcpy(&s, p, 4); return s; }
    }
}
static void walk_skip_empty(Walk *w) {   /* the same as skip_empty in audio_renderer.c: no samples, played on arrival */
    while (!w->ended && w->valid[w->index] && audio_buffer_empty(&w->v->buffers[w->index])) {
        const AudrenWaveBuffer *b = &w->v->buffers[w->index];
        if (b->loop && b->loop_count < 0) break;
        w->valid[w->index] = 0; w->offset = 0; w->loops = 0; w->index = (w->index + 1) & 3;
        if (b->end_of_stream) w->ended = 1;
    }
}
static void walk_step(Walk *w) {   /* the same transitions as advance_voice in audio_renderer.c */
    if (w->ended || !w->valid[w->index]) { w->ended = 1; return; }
    const AudrenWaveBuffer *b = &w->v->buffers[w->index];
    uint64_t length = (uint64_t)(b->end - b->start);
    if (++w->offset < length) return;
    if (b->loop && (b->loop_count < 0 || w->loops < b->loop_count)) { w->loops++; w->offset = b->loop_start > b->start && b->loop_start < b->end ? (uint64_t)(b->loop_start - b->start) : 0; return; }
    w->valid[w->index] = 0; w->offset = 0; w->loops = 0; w->index = (w->index + 1) & 3;
    if (b->end_of_stream) w->ended = 1;
    walk_skip_empty(w);
}
/* Decodes `frames` output samples per channel into out[c][k]; the renderer advances the voice afterwards by the same amount. */
static double voice_step(const AudioRenderer *r, const ServerVoice *v) {
    return v->in.sample_rate * (v->in.pitch > 0 ? v->in.pitch : 1.0) / r->param.sample_rate;
}
/* Source samples the voice consumes over `frames` output samples, counted with the exact accumulation voice_render steps by
   (float rounding makes `fraction + seconds * rate * pitch` differ from it by one sample on some frames, a seam click);
   leaves the fractional position in v->fraction. */
uint64_t audio_voice_consumed(const AudioRenderer *r, ServerVoice *v, int frames) {
    const double step = voice_step(r, v);
    double frac = v->fraction;
    uint64_t consumed = 0;
    for (int k = 0; k < frames; k++) {
        frac += step;
        while (frac >= 1.0) { frac -= 1.0; consumed++; }
    }
    v->fraction = frac;
    return consumed;
}
static void voice_render(AudioRenderer *r, ServerVoice *v, float out[6][MAX_FRAME], int frames) {
    const double step = voice_step(r, v);
    Walk w = {v, v->index, v->offset, v->loops_done, {0}, 0, v->adpcm.history[0], v->adpcm.history[1], v->adpcm.buffer, v->adpcm.at};
    memcpy(w.valid, v->valid, sizeof w.valid);
    walk_skip_empty(&w);
    int cc = (int)v->in.channel_count; double frac = v->fraction;
    for (int k = 0; k < frames; k++) {
        Walk next = w; walk_step(&next);
        for (int c = 0; c < cc; c++) { float s0 = sample_at(&w, c), s1 = sample_at(&next, c); out[c][k] = (float)(s0 + (s1 - s0) * frac); }
        frac += step;
        while (frac >= 1.0) { frac -= 1.0; walk_step(&w); }
    }
    v->adpcm.history[0] = w.h1; v->adpcm.history[1] = w.h2; v->adpcm.buffer = w.abuf; v->adpcm.at = w.aat;
}

/* ---------- mixing ---------- */
static float *mixbuf(Mixer *m, int i) { return m->buf + (size_t)i * (size_t)m->frame; }
static void accumulate(Mixer *m, int buffer, const float *src, float vol, int frames) {
    if (vol == 0 || buffer < 0 || buffer >= m->nbuf) return;
    float *d = mixbuf(m, buffer); for (int k = 0; k < frames; k++) d[k] += src[k] * vol;
}
static int mix_valid(AudioRenderer *r, int32_t id) { return id >= 0 && id <= r->param.submix_count && r->mixes[id].in_use; }
static int mix_depth(AudioRenderer *r, int id) {
    int d = 0;
    for (int guard = 0; id > 0 && guard < 64; guard++, d++) {
        if (!mix_valid(r, r->mixes[id].dest_mix_id)) return d + 1;
        id = r->mixes[id].dest_mix_id;
    }
    return d;
}

/* Guest custom effects exchange int32 samples in two rings. Each ring has CPU and DSP
   0x40-byte headers followed by samples; only the DSP header's owned cursor is advanced. */
static void mix_aux(AudioRenderer *r, int mix, const AudrenEffectIn *e) {
    Mixer *m=r->mixer; AudrenAuxParam p; memcpy(&p,e->specific,sizeof p);
    if(!p.send_info || !p.return_info || !p.capacity || !p.channels) return;
    if(p.channels>24 || p.capacity>16*1024*1024)rt_fatal("auxiliary effect dimensions");
    uint8_t *send=ipc_guest(p.send_info,128+(uint64_t)p.capacity*4), *ret=ipc_guest(p.return_info,128+(uint64_t)p.capacity*4);
    uint32_t *sh=(uint32_t *)(send+64),*rh=(uint32_t *)(ret+64); int32_t *sd=(int32_t *)(send+128),*rd=(int32_t *)(ret+128);
    uint32_t wr=sh[1],read=rh[0],total=p.channels*(uint32_t)m->frame;
    if(e->enabled) report_once(m,6,"auxiliary effect in use, channels",(int)p.channels);
    for(unsigned c=0;c<p.channels;c++) {
        if(p.input[c]>=r->mixes[mix].buffer_count || p.output[c]>=r->mixes[mix].buffer_count)rt_fatal("auxiliary effect mix buffer");
        float *input=mixbuf(m,m->offset[mix]+p.input[c]),*output=mixbuf(m,m->offset[mix]+p.output[c]);
        if(!e->enabled) { if(input!=output)memmove(output,input,m->frame*sizeof(float)); continue; }
        uint64_t w=(uint64_t)wr+c*m->frame,at=(uint64_t)read+c*m->frame;
        for(int k=0;k<m->frame;k++) {
            double scaled=trunc((double)input[k]*32768); int32_t value=scaled>INT32_MAX?INT32_MAX:scaled<INT32_MIN?INT32_MIN:!isfinite(scaled)?0:(int32_t)scaled;
            input[k]=value/32768.f;
            if(w<=p.capacity)sd[(w+(unsigned)k)%p.capacity]=value;
        }
        for(int k=0;k<m->frame;k++)output[k]=at<=p.capacity?rd[(at+(unsigned)k)%p.capacity]/32768.f:0;
        if(c==p.channels-1) { if(w<=p.capacity)sh[1]=(wr+total)%p.capacity; if(at<=p.capacity)rh[0]=(read+total)%p.capacity; }
    }
    if(!e->enabled) { sh[0]=sh[1]=sh[3]=0; rh[0]=rh[1]=rh[3]=0; }
}

void audio_mixer_effect_result(AudioRenderer *r, int id, void *output, unsigned size) {
    Mixer *m=r->mixer;
    if(size>=48 && r->effects[id].type==7) { memcpy(output,m->effect[id].peak,24);memcpy((uint8_t *)output+24,m->effect[id].minimum,24); }
    if(r->effects[id].type==9)audio_effect_statistics(m->effect[id].dsp,output,size);
}
static void mix_limiter(AudioRenderer *r, int mix, int id) {
    Mixer *m=r->mixer; EffectState *s=&m->effect[id]; const AudrenEffectIn *e=&r->effects[id];
    AudrenLimiterParam p;memcpy(&p,e->specific,sizeof p);
    if(p.channels<1 || p.channels>6) { if(e->enabled)rt_fatal("limiter channel count");return; }
    if(e->enabled && (!s->delay || p.delay_min<1 || p.delay_min>p.delay_max || p.attack<0 || p.attack>1 || p.release<0 || p.release>1))rt_fatal("limiter parameters");
    for(int c=0;c<p.channels;c++) {
        if(p.input[c]>=r->mixes[mix].buffer_count || p.output[c]>=r->mixes[mix].buffer_count)rt_fatal("limiter mix buffer");
        float *input=mixbuf(m,m->offset[mix]+p.input[c]),*output=mixbuf(m,m->offset[mix]+p.output[c]);
        if(!e->enabled) { if(input!=output)memmove(output,input,m->frame*sizeof(float));continue; }
        for(int k=0;k<m->frame;k++) {
            float x=(input[k]*(32768.f/32767.f))*p.input_gain,level=fabsf(x);
            float coeff=level>s->detector[c]?p.attack:p.release;s->detector[c]+=coeff*(level-s->detector[c]);
            float attenuation=s->detector[c]>p.threshold?p.threshold/s->detector[c]:1;
            coeff=s->compression[c]>attenuation?p.attack:p.release;s->compression[c]+=coeff*(attenuation-s->compression[c]);
            int slot=c*p.delay_max+s->position[c];output[k]=s->delay[slot]*s->compression[c]*p.output_gain*(32767.f/32768.f);
            s->delay[slot]=x;s->position[c]=(s->position[c]+1)%p.delay_min;
            if(p.statistics_enabled) { s->peak[c]=fmaxf(s->peak[c],level);s->minimum[c]=fminf(s->minimum[c],s->compression[c]); }
        }
    }
}

static int32_t effect_integer(float value) {
    double x=trunc((double)value*32768);return !isfinite(x)?0:x>INT32_MAX?INT32_MAX:x<INT32_MIN?INT32_MIN:(int32_t)x;
}
static void prepare_ring_write(uint8_t *base,uint32_t size,uint32_t at,uint64_t bytes) {
    if(bytes>=size){dm_guest_write_prepare(base,size);return;}
    uint32_t first=(uint32_t)bytes;if(first>size-at)first=size-at;
    dm_guest_write_prepare(base+at,first);if(bytes>first)dm_guest_write_prepare(base,(size_t)bytes-first);
}
/* SDK SampleCounter::Add advances the producer counter itself, not the
   producer-consumer difference or the ring cursor. Saturate on diff overflow. */
static void effect_counter_add(uint32_t cpu,uint32_t *dsp,uint32_t count) {
    uint32_t previous=*dsp-cpu,next=*dsp+count;
    *dsp=next-cpu<previous?cpu-1:next;
}
static void mix_capture(AudioRenderer *r,int mix,const AudrenEffectIn *e) {
    Mixer *m=r->mixer;AudrenAuxParam p;memcpy(&p,e->specific,sizeof p);
    if(!p.send_info || !p.capacity || !p.channels)return;
    if(p.channels>24 || p.capacity>16*1024*1024)rt_fatal("capture effect dimensions");
    uint8_t *base=ipc_guest(p.send_info,128+(uint64_t)p.capacity*4);uint32_t *cpu=(uint32_t *)base,*dsp=(uint32_t *)(base+64);int32_t *data=(int32_t *)(base+128);
    dm_guest_write_prepare(base+64,64);
    if(!e->enabled){dsp[0]=dsp[1]=dsp[3]=0;return;}
    uint32_t wr=dsp[1],total=p.channels*(uint32_t)m->frame;
    for(unsigned c=0;c<p.channels;c++){
        if(p.input[c]>=r->mixes[mix].buffer_count)rt_fatal("capture effect input buffer");
        float *in=mixbuf(m,m->offset[mix]+p.input[c]);uint64_t at=(uint64_t)wr+c*m->frame;
        if(at<=p.capacity)prepare_ring_write((uint8_t *)data,p.capacity*4,(uint32_t)(at%p.capacity)*4,(uint64_t)m->frame*4);
        for(int k=0;k<m->frame;k++){int32_t value=effect_integer(in[k]);in[k]=value/32768.f;if(at<=p.capacity)data[(at+(unsigned)k)%p.capacity]=value;}
    }
    if((uint64_t)wr+(p.channels-1)*(uint32_t)m->frame<=p.capacity){
        uint32_t diff=dsp[3]-cpu[3];
        if(diff>=p.capacity)effect_counter_add(cpu[2],&dsp[2],total);
        dsp[1]=(wr+total)%p.capacity;effect_counter_add(cpu[3],&dsp[3],total);
    }
}
static void mix_simple_effect(AudioRenderer *r,int mix,int id) {
    Mixer *m=r->mixer;const AudrenEffectIn *e=&r->effects[id];EffectState *s=&m->effect[id];
    if(e->type==1){
        AudrenBufferMixParam p;memcpy(&p,e->specific,sizeof p);if(!e->enabled)return;
        if(p.count>24)rt_fatal("buffer-mix effect count");
        for(unsigned c=0;c<p.count;c++){
            if(p.input[c]>=r->mixes[mix].buffer_count || p.output[c]>=r->mixes[mix].buffer_count)rt_fatal("buffer-mix effect index");
            float *in=mixbuf(m,m->offset[mix]+p.input[c]),*out=mixbuf(m,m->offset[mix]+p.output[c]);
            for(int k=0;k<m->frame;k++)out[k]+=ceilf(in[k]*32768*p.volume[c])/32768;
        }return;
    }
    unsigned channels;if(e->type==6)channels=s->biquad_channels;else {uint16_t n;memcpy(&n,e->specific+14,2);channels=n;}
    if(channels<1 || channels>6){if(e->enabled)rt_fatal("audio DSP effect channels");return;}
    float *in[6]={0},*out[6]={0};unsigned revision=audio_revision(r);
    for(unsigned c=0;c<channels;c++){
        unsigned idx=c;
        if(channels==6 && ((e->type==3 && revision<11)||(e->type==4 && revision>=11))){static const unsigned map[6]={0,1,4,5,2,3};idx=map[c];}
        if(e->specific[idx]>=r->mixes[mix].buffer_count || e->specific[6+idx]>=r->mixes[mix].buffer_count)rt_fatal("audio DSP effect buffer index");
        in[c]=mixbuf(m,m->offset[mix]+e->specific[idx]);out[c]=mixbuf(m,m->offset[mix]+e->specific[6+idx]);
    }
    if(!e->enabled){for(unsigned c=0;c<channels;c++)if(in[c]!=out[c])memmove(out[c],in[c],(size_t)m->frame*sizeof(float));return;}
    if(e->type==6){
        for(unsigned c=0;c<channels;c++)for(int k=0;k<m->frame;k++){
            float x=in[c][k],y=s->numerator[0]*x+s->biquad_z[c][0];
            s->biquad_z[c][0]=s->numerator[1]*x+s->denominator[0]*y+s->biquad_z[c][1];s->biquad_z[c][1]=s->numerator[2]*x+s->denominator[1]*y;out[c][k]=y;
        }
    } else {if(!s->dsp)rt_fatal("audio DSP effect state missing");audio_effect_process(s->dsp,in,out,m->frame);}
}
static void mix_effects(AudioRenderer *r, int mix) {
    Mixer *m=r->mixer; int count=0;
    for(int i=0;i<r->param.effect_count;i++) if(r->effects[i].type && r->effects[i].mix_id==mix) {
        int j=count++; while(j>0 && r->effects[m->effect_order[j-1]].order>r->effects[i].order) { m->effect_order[j]=m->effect_order[j-1]; j--; } m->effect_order[j]=i;
    }
    for(int n=0;n<count;n++) {
        int id=m->effect_order[n]; const AudrenEffectIn *e=&r->effects[id]; EffectState *s=&m->effect[id];
        if(e->type==1 || e->type==3 || e->type==4 || e->type==6 || e->type==9){mix_simple_effect(r,mix,id);continue;}
        if(e->type==2) { mix_aux(r,mix,e); continue; }
        if(e->type==8) { mix_capture(r,mix,e);continue; }
        if(e->type==7) { mix_limiter(r,mix,id); continue; }
        if(e->type!=5) {
            if(e->enabled && e->type<32 && !(m->effect_reported&(1u<<e->type))) { m->effect_reported|=1u<<e->type; rt_log("audio: effect type %u not implemented",e->type); }
            continue;
        }
        Reverb3dParam *p=&s->param; float *input[6]={0},*output[6]={0};
        if(p->channels!=1 && p->channels!=2 && p->channels!=4 && p->channels!=6) { if(e->enabled)rt_fatal("audio reverb channel count"); continue; }
        for(int c=0;c<p->channels;c++) {
            int idx=c; /* REV11+ channel resources use L,R,C,LFE,BL,BR; the reference DSP uses legacy order. */
            if(p->channels==6 && (r->revision>>24)>='0'+11) { static const int map[6]={0,1,4,5,2,3}; idx=map[c]; }
            if(p->input[idx]>=r->mixes[mix].buffer_count || p->output[idx]>=r->mixes[mix].buffer_count)rt_fatal("audio reverb buffer index");
            input[c]=mixbuf(m,m->offset[mix]+p->input[idx]); output[c]=mixbuf(m,m->offset[mix]+p->output[idx]);
        }
        if(!e->enabled) { for(int c=0;c<p->channels;c++)if(input[c]!=output[c])memmove(output[c],input[c],m->frame*sizeof(float)); continue; }
        if(!s->reverb)s->reverb=audio_reverb_create(p); else if(s->pending)audio_reverb_update(s->reverb,p);
        s->pending=0; audio_reverb_process(s->reverb,input,output,m->frame);
    }
}

static const float *splitter_filter(SplitDest *d,const float *input,float *output,int frames){
    if(!d->biquads[0].enable&&!d->biquads[1].enable)return input;
    memcpy(output,input,(size_t)frames*sizeof *output);
    for(unsigned f=0;f<2;f++)if(d->biquads[f].enable){
        const AudrenBiquadFloat *b=&d->biquads[f];float *z=d->state[f];
        for(int k=0;k<frames;k++){
            float x=output[k],y=b->numerator[0]*x+z[0];
            z[0]=b->numerator[1]*x+b->denominator[0]*y+z[1];
            z[1]=b->numerator[2]*x+b->denominator[1]*y;output[k]=y;
        }
    }
    return output;
}
typedef struct {
    uint64_t address;uint32_t size,channels,samples,last_read;
    uint8_t format,reserved[3],input[6],padding[2];
} CircularSinkParam;
_Static_assert(__builtin_offsetof(CircularSinkParam,input)==28,"circular sink wire layout");
static void mix_circular_sink(AudioRenderer *r,int id) {
    Mixer *m=r->mixer;CircularSinkParam p;memcpy(&p,r->sinks[id].name,sizeof p);
    if(!p.address || !p.size)return;
    if(p.channels<1 || p.channels>6 || p.format!=FMT_PCM16 || p.size>256*1024*1024 || p.size%2)rt_fatal("circular audio sink parameters");
    if(m->sink_address[id]!=p.address || m->sink_size[id]!=p.size){m->sink_address[id]=p.address;m->sink_size[id]=p.size;m->sink_offset[id]=m->sink_old[id]=m->sink_written[id]=0;}
    uint8_t *data=ipc_guest(p.address,p.size);uint32_t at=m->sink_offset[id];
    prepare_ring_write(data,p.size,at,(uint64_t)p.channels*m->frame*2);
    float gain=r->mixes[0].in_use?r->mixes[0].volume:1;
    for(unsigned c=0;c<p.channels;c++){
        if(p.input[c]>=m->nbuf)rt_fatal("circular audio sink input index");
        float *in=mixbuf(m,p.input[c]);
        for(int k=0;k<m->frame;k++){
            float scaled=in[k]*gain*32768;int16_t value=!isfinite(scaled)?0:scaled>=32767?32767:scaled<=-32768?-32768:(int16_t)scaled;
            memcpy(data+at,&value,2);at=(at+2)%p.size;
        }
    }
    m->sink_written[id]=m->sink_old[id];m->sink_old[id]=m->sink_offset[id];m->sink_offset[id]=at;
}
uint32_t audio_mixer_sink_written(AudioRenderer *r,int id) {Mixer *m=r->mixer;return m?m->sink_written[id]:0;}

#ifdef _WIN32
static float voice_near_gain(AudioRenderer *r, const Mixer *m, const ServerVoice *v, int cc) {
    float max_mix = 0.0f;
    if (v->in.splitter_id != SPLITTER_UNUSED && v->in.splitter_id < (uint32_t)m->nsplit) {
        const SplitInfo *s = &m->split[v->in.splitter_id];
        for (int c = 0; c < cc; c++) {
            for (int k = c; k < s->ndest; k += cc) {
                const SplitDest *d = &m->dest[s->ids[k]];
                if (!d->used || !mix_valid(r, d->dest)) continue;
                for (int b = 0; b < r->mixes[d->dest].buffer_count && b < 24; b++) {
                    float g = fabsf(d->vol[b]);
                    if (g > max_mix) max_mix = g;
                }
            }
        }
    } else if (mix_valid(r, v->in.mix_id)) {
        for (int c = 0; c < cc; c++) {
            int32_t id = v->in.channel_ids[c];
            if (id < 0 || id >= r->param.voice_count * 6) continue;
            const AudrenChannelIn *ch = &r->channels[id];
            for (int b = 0; b < r->mixes[v->in.mix_id].buffer_count && b < 24; b++) {
                float g = fabsf(ch->mix[b]);
                if (g > max_mix) max_mix = g;
            }
        }
    }
    return fabsf(v->in.volume) * max_mix;
}

static void accum_pan_gains(const float *vols, int nb, float *max_l, float *max_r, float *max_any) {
    for (int b = 0; b < nb && b < 24; b++) {
        float g = fabsf(vols[b]);
        if (g <= 0.0f) continue;
        if (b == 0 || b == 4) { if (g > *max_l) *max_l = g; }
        else if (b == 1 || b == 5) { if (g > *max_r) *max_r = g; }
        else if (b == 2) {
            float gc = 0.7071f * g;
            if (gc > *max_l) *max_l = gc;
            if (gc > *max_r) *max_r = gc;
        }
        if (g > *max_any) *max_any = g;
    }
}

static void voice_pan_gains(AudioRenderer *r, const Mixer *m, const ServerVoice *v, int cc,
                            float *out_l, float *out_r) {
    float max_l = 0.0f, max_r = 0.0f, max_any = 0.0f;
    if (v->in.splitter_id != SPLITTER_UNUSED && v->in.splitter_id < (uint32_t)m->nsplit) {
        const SplitInfo *s = &m->split[v->in.splitter_id];
        for (int c = 0; c < cc; c++) {
            for (int k = c; k < s->ndest; k += cc) {
                const SplitDest *d = &m->dest[s->ids[k]];
                if (!d->used || !mix_valid(r, d->dest)) continue;
                accum_pan_gains(d->vol, r->mixes[d->dest].buffer_count, &max_l, &max_r, &max_any);
            }
        }
    } else if (mix_valid(r, v->in.mix_id)) {
        for (int c = 0; c < cc; c++) {
            int32_t id = v->in.channel_ids[c];
            if (id < 0 || id >= r->param.voice_count * 6) continue;
            accum_pan_gains(r->channels[id].mix, r->mixes[v->in.mix_id].buffer_count, &max_l, &max_r, &max_any);
        }
    }
    if (max_l == 0.0f && max_r == 0.0f && max_any > 0.0f) {
        max_l = max_r = max_any;
    }
    float vol = fabsf(v->in.volume);
    *out_l = vol * max_l;
    *out_r = vol * max_r;
}

static int rh_effective_audio_route(int cls) {
    if (!input_haptics_extended()) return RENHDRUM_ROUTE_MAIN;
    int routing = input_speaker_routing();
    if (routing == INPUT_SPEAKER_GAME) return RENHDRUM_ROUTE_MAIN;
    int mask = rh_game_audio_route(cls);
    if (!(mask & RENHDRUM_ROUTE_PAD)) return RENHDRUM_ROUTE_MAIN;
    if (routing == INPUT_SPEAKER_CONTROLLER) return RENHDRUM_ROUTE_PAD;
    return RENHDRUM_ROUTE_MAIN | RENHDRUM_ROUTE_PAD;
}

static int voice_rh(AudioRenderer *r, const Mixer *m, ServerVoice *v, int cc, uint64_t now_ns) {
    uint64_t addr = v->buffers[v->index].address, extra = v->in.extra_address;
    if (v->rh_seen && v->rh_address == addr && v->rh_extra == extra) return v->rh;
    uint32_t crc = 0;
    int raw_rh = audio_cat_lookup_rh(extra, v->in.extra_size, addr, &crc);
    char name[256] = "";
    if (crc != 0 && rh_sound_name_of(crc, name, sizeof name) <= 0) name[0] = '\0';
    uint8_t dev = RH_DEV_NONE;
    if (name[0]) {
        if (strncmp(name, "SpObj_FlameThrower_", 19) == 0)
            dev = RH_DEV_FLAME;
        else if (strncmp(name, "SpObj_Cannon_ChargeFirst", 24) == 0)
            dev = RH_DEV_CHARGE;
        else if (strncmp(name, "SpObj_Cannon_Launch", 19) == 0)
            atomic_store_explicit(&g_rh_cannon_launch_ns, now_ns, memory_order_release);
        else if (strncmp(name, "Event_Ganon_VoiceBloodyMoon", 27) == 0 ||
                 strncmp(name, "Event_DmT_SY_BloodyMoon", 23) == 0 ||
                 strncmp(name, "BGM_BloodyMoon", 14) == 0) {
            dev = RH_DEV_BLOOD_MOON;
            atomic_store_explicit(&g_blood_moon_ns, now_ns, memory_order_release);
        }
    }
    float near = voice_near_gain(r, m, v, cc);
    int is_bow = name[0] && (strncmp(name, "Bow_", 4) == 0 || strstr(name, "Arrow_") != NULL);
    int is_player_hit = name[0] && strncmp(name, "Hit_Player_", 11) == 0;
    int bow_recent = (is_bow && (raw_rh == RENHDRUM_SND_WEAPON || raw_rh == RENHDRUM_SND_HIT))
                         ? input_player_bow_recent()
                         : 0;
    int rh = rh_pad_gate(raw_rh, is_bow, bow_recent, is_player_hit, near);
    if (rh == RENHDRUM_SND_DEVICE && name[0]) {
        int is_pad_ui = !strncmp(name, "PuruaPad_", 9) || !strncmp(name, "Map_Stamp", 9) || !strncmp(name, "Sys_", 4);
        int is_loop = strstr(name, "_lp") != NULL || strstr(name, "Loop") != NULL || strstr(name, "loop") != NULL;
        if (!is_pad_ui && (is_loop || ((!strncmp(name, "SpecialParts_", 13) || !strncmp(name, "Zonau_Focus", 11)) &&
                                         near < 0.45f))) {
            rh = RENHDRUM_SND_NONE;
        }
    }
    int vcm_mat = AUDIO_MAT_DEFAULT;
    int vcm_kind = name[0] ? audio_cat_vcm_kind_from_name(name)
                           : audio_cat_lookup_vcm_ex(extra, v->in.extra_size, addr, &vcm_mat);
    int same_stream_voice = (v->rh_seen && v->played > 0 &&
                             ((extra != 0 && v->rh_extra == extra) ||
                              (crc != 0 && v->rh_crc == crc) ||
                              (vcm_kind != AUDIO_VCM_NONE && vcm_kind != AUDIO_VCM_EXPLOSION &&
                               v->rh_vcm == (uint8_t)vcm_kind)));
    if (name[0] && vcm_kind != AUDIO_VCM_NONE) vcm_mat = audio_cat_material_from_name(name);
    int vcm_sub = (vcm_kind == AUDIO_VCM_LAND) ? 1 : (vcm_kind == AUDIO_VCM_WATER_DEEP) ? 3 : 0;
    if (vcm_kind == AUDIO_VCM_LAND && name[0]) {
        vcm_sub = strstr(name, "LandStrong") ? 2 : strstr(name, "LandWeak") ? 0 : 1;
    } else if (vcm_kind == AUDIO_VCM_WATER || vcm_kind == AUDIO_VCM_WATER_DEEP) {
        if (name[0] && (!strncmp(name, "Fol_Pl_WaterIn_", 15) || !strncmp(name, "Water_Out_", 10))) {
            vcm_sub = (vcm_kind == AUDIO_VCM_WATER_DEEP || strstr(name, "Deep")) ? 2 : 1;
        } else {
            vcm_sub = (vcm_kind == AUDIO_VCM_WATER_DEEP) ? 3 : 0;
        }
        vcm_mat = AUDIO_MAT_WATER;
    } else if ((vcm_kind == AUDIO_VCM_STEP_FAST || vcm_kind == AUDIO_VCM_STEP_SLOW ||
                vcm_kind == AUDIO_VCM_STEP_NAKED) && name[0]) {
        vcm_sub = strstr(name, "Accent") ? 3 :
                  (strstr(name, "ToeL") || strstr(name, "HeelL") || strstr(name, "_L0") || strstr(name, "_L1")) ? 1 :
                  (strstr(name, "ToeR") || strstr(name, "HeelR") || strstr(name, "_R0") || strstr(name, "_R1")) ? 2 : 0;
        if (vcm_mat == AUDIO_MAT_WATER &&
            (strstr(name, "Mud") || strstr(name, "Tar") || strstr(name, "Bog") || strstr(name, "Sludge"))) {
            vcm_sub |= 0x10;
        }
    } else if (vcm_kind == AUDIO_VCM_UH_GRAB && name[0]) {
        vcm_sub = (strstr(name, "End") || strstr(name, "Off") || strstr(name, "Cancel")) ? 1 : 0;
    } else if (vcm_kind == AUDIO_VCM_UH_GLUE && name[0]) {
        vcm_sub = (strstr(name, "Before_Remove") || strstr(name, "Bond_End")) ? 1 : 0;
    } else if (vcm_kind == AUDIO_VCM_HORSE_STEP && name[0]) {
        int part = strstr(name, "Accent") ? 3 : strstr(name, "Front") ? 1 : strstr(name, "Rear") ? 2 : 0;
        int gait = strstr(name, "Land") ? 0x30 : (strstr(name, "MoveFast") || strstr(name, "Jump")) ? 0x20 :
                   strstr(name, "MoveNormal") ? 0x10 : 0x00;
        vcm_sub = gait | part;
    } else if (vcm_kind == AUDIO_VCM_GLIDE_POP && name[0]) {
        vcm_sub = strstr(name, "UnEquip") ? 2 : strstr(name, "FlapFast") ? 3 : 1;
    } else if (vcm_kind == AUDIO_VCM_CLIMB_GRAB && name[0]) {
        int side = strstr(name, "Accent") ? 3 : (strstr(name, "HandL") || strstr(name, "FootL")) ? 1 :
                   (strstr(name, "HandR") || strstr(name, "FootR")) ? 2 : 0;
        int lvl = strstr(name, "DragSlip") ? 0x30 : strstr(name, "ClimbHard") ? 0x20 :
                  strstr(name, "ClimbStrong") ? 0x10 : 0x00;
        vcm_sub = lvl | side;
    }
    int is_2c_cont = (vcm_kind == AUDIO_VCM_SURF_FAST || vcm_kind == AUDIO_VCM_SURF_EDGE ||
                      vcm_kind == AUDIO_VCM_RAIN || vcm_kind == AUDIO_VCM_UH_HUM ||
                      vcm_kind == AUDIO_VCM_GLIDE_WIND || vcm_kind == AUDIO_VCM_DIVE_WIND);
    if (vcm_kind != AUDIO_VCM_NONE && vcm_kind != AUDIO_VCM_EXPLOSION && !is_2c_cont) {
        int vcm_bow_recent = bow_recent ? 1
            : ((name[0] && (!strncmp(name, "Arrow_Hit_", 10) || !strncmp(name, "ArrowBounceCommon", 17) ||
                            !strncmp(name, "Fol_Obj_Arrow_Land_", 19) || !strncmp(name, "BombArrow_Shoot", 15)))
                   ? input_player_bow_recent()
                   : 0);
        if (!audio_cat_vcm_gate(vcm_kind, name[0] ? name : NULL, vcm_bow_recent, near))
            vcm_kind = AUDIO_VCM_NONE;
    }
    uint8_t fresh = 0;
    if (vcm_kind == AUDIO_VCM_EXPLOSION) {
        if (v->rh_vcm != AUDIO_VCM_EXPLOSION || !same_stream_voice || v->played == 0) {
            v->rh_vcm_exp_state = 0;
            v->rh_vcm_exp_age = 0.0f;
        }
        if (v->rh_vcm_exp_state == 0) fresh = 1;
    } else {
        int is_water_vcm = (vcm_kind == AUDIO_VCM_WATER || vcm_kind == AUDIO_VCM_WATER_DEEP);
        if (!is_water_vcm || !same_stream_voice || v->played == 0) {
            v->rh_vcm_exp_state = 0;
            v->rh_vcm_exp_age = 0.0f;
        }
        if (vcm_kind != AUDIO_VCM_NONE && !is_2c_cont && !same_stream_voice) {
            int is_non_melee_hit = (vcm_kind == AUDIO_VCM_HIT) && name[0] &&
                (!strncmp(name, "Hit_Player_", 11) || !strncmp(name, "Arrow_Hit_", 10) ||
                 !strncmp(name, "ArrowBounceCommon", 17) || !strncmp(name, "Fol_Obj_Arrow_Land_", 19) ||
                 !strncmp(name, "BombArrow_Shoot", 15));
            fresh = is_non_melee_hit ? 2 : 1;
        }
        if (is_water_vcm && !same_stream_voice) {
            /* TEMP_RH_VCM_DBG: remove before final build/commit */
            static uint64_t dbg_wv_ns[2];
            static int dbg_wv_n[2];
            int slot = (vcm_kind == AUDIO_VCM_WATER_DEEP) ? 1 : 0;
            if (dbg_wv_n[slot] < 40 && (now_ns < dbg_wv_ns[slot] || now_ns - dbg_wv_ns[slot] >= 80000000ull)) {
                dbg_wv_ns[slot] = now_ns;
                dbg_wv_n[slot]++;
                rt_log("[rh vcm dbg] water voice name='%s' crc=%08x vcm=%s sub=%d near=%.2f same=%d played=%llu",
                       name[0] ? name : "(stream)", crc, vcm_kind_name(vcm_kind), vcm_sub, near,
                       same_stream_voice, (unsigned long long)v->played);
            }
        }
    }
    if (vcm_kind != AUDIO_VCM_NONE && vcm_kind <= AUDIO_VCM_HIT_LIGHT &&
        (!same_stream_voice || vcm_kind == AUDIO_VCM_EXPLOSION)) {
        /* TEMP_RH_VCM_DBG: remove before final build/commit */
        static uint64_t dbg_vrh_ns;
        static int dbg_vrh_n;
        if (dbg_vrh_n < 160 &&
            (vcm_kind == AUDIO_VCM_EXPLOSION || now_ns < dbg_vrh_ns || now_ns - dbg_vrh_ns >= 20000000ull)) {
            dbg_vrh_ns = now_ns;
            dbg_vrh_n++;
            rt_log("[rh vcm dbg] voice name='%s' crc=%08x vcm=%s raw_rh=%d rh=%d near=%.2f fresh=%u same=%d played=%llu",
                   name[0] ? name : "(stream)", crc, vcm_kind_name(vcm_kind), raw_rh, rh, near,
                   (unsigned)fresh, same_stream_voice, (unsigned long long)v->played);
        }
    }
    v->rh = (uint8_t)rh;
    v->rh_crc = crc;
    v->rh_dev = dev;
    v->rh_vcm = (uint8_t)vcm_kind;
    v->rh_vcm_fresh = fresh;
    v->rh_vcm_mat = (uint8_t)vcm_mat;
    v->rh_vcm_sub = (uint8_t)vcm_sub;
    v->rh_vcm_near = near;
    v->rh_address = addr;
    v->rh_extra = extra;
    v->rh_seen = 1;
    if (rh == RENHDRUM_SND_DEVICE && name[0] && input_haptics_extended() &&
        (!strncmp(name, "PuruaPad_", 9) || !strncmp(name, "Map_Stamp", 9) ||
         !strncmp(name, "Sys_Camera_", 11) || !strncmp(name, "Sys_Map_PointerActive", 21) ||
         !strncmp(name, "Sys_WarpMarker_", 15))) {
        static int logged_pad_spk;
        int mask = rh_effective_audio_route(rh);
        if (logged_pad_spk < 16 && (mask & RENHDRUM_ROUTE_PAD)) {
            logged_pad_spk++;
            rt_log("rh audio: controller speaker DEVICE '%s' routed (mask=0x%x)", name, mask);
        }
    }
    rh_snd_record_play(crc, name, rh, near, rh != 0 ? 1 : 0);
    return rh;
}
#endif

void audio_mixer_render(AudioRenderer *r, double seconds) {
    (void)seconds;
    Mixer *m = r->mixer; if (!m) return;
    const int frames = m->frame, mc = r->param.submix_count + 1;
    memset(m->buf, 0, (size_t)m->nbuf * (size_t)frames * sizeof(float));
    int at = 0;
    for (int i = 0; i < mc; i++) { m->offset[i] = at; if (r->mixes[i].in_use) at += r->mixes[i].buffer_count; }
    if (at > m->nbuf) { rt_log("audio: mixes use %d buffers, renderer has %d", at, m->nbuf); rt_fatal("audio mix buffer layout"); }

    float (*vs)[MAX_FRAME]=m->voice_scratch,*filtered=m->filter_scratch;
    const int by_category = audio_cat_active();   // the defaults (all 100) skip the category lookups
    const int rh_on = audio_cat_rh_on();
    if (by_category) category_report();
#ifdef _WIN32
    uint64_t rh_now_ns = 0;
    float exp_pcm[2][MAX_FRAME];
    int exp_voices = 0;
    float exp_max_near = 0.0f;
    float surf_frame_lvl = 0.0f, rain_frame_lvl = 0.0f, water_frame_lvl = 0.0f;
    float uh_hum_frame_lvl = 0.0f, glide_frame_lvl = 0.0f, dive_frame_lvl = 0.0f;
    int surf_frame_edge = 0, surf_frame_mat = AUDIO_MAT_DEFAULT;
    int surf_active = 0, surf_air = 0, player_sprinting = 0, player_swimming = 0, player_landing = 0;
    int player_riding = 0, player_gliding = 0, player_ladder = 0, player_fast_dive = 0;
    float surf_speed = 0.0f, fall_speed = 0.0f;
    uint32_t air_fall_ms = 0;
    int rh_suppressed = 0;
    if (rh_on) {
        rh_audio_report_tick();
        rh_now_ns = kern_now_ns();
        memset(exp_pcm[0], 0, (size_t)frames * sizeof(float));
        memset(exp_pcm[1], 0, (size_t)frames * sizeof(float));
        InputGameplayState gs;
        input_gameplay_state(&gs);
        surf_active = (gs.flags & INPUT_PLAYER_SHIELD_SURF) != 0;
        surf_air = (gs.flags & (INPUT_PLAYER_SURF_AIRBORNE | INPUT_PLAYER_AIRBORNE)) != 0;
        player_sprinting = (gs.flags & INPUT_PLAYER_SPRINTING) != 0;
        player_swimming = (gs.flags & INPUT_PLAYER_SWIMMING) != 0;
        player_landing = (gs.flags & INPUT_PLAYER_LANDING) != 0;
        player_riding = (gs.flags & INPUT_PLAYER_RIDING) != 0;
        player_gliding = (gs.flags & INPUT_PLAYER_GLIDING) != 0;
        player_ladder = (gs.flags & INPUT_PLAYER_LADDER) != 0;
        player_fast_dive = (gs.flags & INPUT_PLAYER_FAST_DIVE) != 0;
        surf_speed = gs.surf_speed;
        fall_speed = gs.fall_speed;
        air_fall_ms = gs.air_fall_ms;
        rh_suppressed = input_haptics_suppressed();
    }
#else
    (void)rh_on;
#endif
    for (int i = 0; i < r->param.voice_count; i++) {
        ServerVoice *v = &r->voices[i];
        if (!v->in.in_use || v->state != SV_STARTED || !v->in.sample_rate || !v->valid[v->index]) continue;
        int cc = (int)v->in.channel_count; if (cc < 1 || cc > 6) { report_once(m, 2, "voice channel count unsupported", cc); continue; }
        float vvol = by_category ? v->in.volume * category_volume(voice_category(v)) : v->in.volume;
        voice_render(r, v, vs, frames);
        for (int f = 0; f < 2; f++) if (v->in.biquads[f].enable) {
            const AudrenBiquad *b = &v->in.biquads[f];
            const AudrenBiquadFloat *bf=&v->float_biquads[f];
            const float a0 = v->use_float_biquads?bf->numerator[0]:b->numerator[0]/16384.0f;
            const float a1 = v->use_float_biquads?bf->numerator[1]:b->numerator[1]/16384.0f;
            const float a2 = v->use_float_biquads?bf->numerator[2]:b->numerator[2]/16384.0f;
            const float b1 = v->use_float_biquads?bf->denominator[0]:b->denominator[0]/16384.0f;
            const float b2 = v->use_float_biquads?bf->denominator[1]:b->denominator[1]/16384.0f;
            for (int c = 0; c < cc; c++) {
                float *z = v->biquad_state[f][c];
                for (int k = 0; k < frames; k++) {
                    float x = vs[c][k], y = a0 * x + z[0];
                    z[0] = a1 * x + b1 * y + z[1];
                    z[1] = a2 * x + b2 * y;
                    vs[c][k] = y;
                }
            }
        }
#ifdef _WIN32
        if (rh_on) {
            int rh = voice_rh(r, m, v, cc, rh_now_ns);
            if (v->rh_dev == RH_DEV_FLAME)
                atomic_store_explicit(&g_rh_flame_ns, rh_now_ns, memory_order_release);
            else if (v->rh_dev == RH_DEV_CHARGE)
                atomic_store_explicit(&g_rh_cannon_charge_ns, rh_now_ns, memory_order_release);
            else if (v->rh_dev == RH_DEV_BLOOD_MOON)
                atomic_store_explicit(&g_blood_moon_ns, rh_now_ns, memory_order_release);
            if (v->rh_vcm == AUDIO_VCM_EXPLOSION) {
                float sr_v = v->in.sample_rate > 0 ? (float)v->in.sample_rate : (float)r->param.sample_rate;
                float dt_v = (float)frames / (sr_v > 1000.0f ? sr_v : 48000.0f);
                float nl = 0.0f, nr = 0.0f;
                voice_pan_gains(r, m, v, cc, &nl, &nr);
                float near = nl > nr ? nl : nr;
                int sup = input_haptics_suppressed();
                int near_ok = audio_cat_vcm_gate(AUDIO_VCM_EXPLOSION, NULL, 0, near);
                if (v->rh_vcm_exp_state == 2) {
                    /* Expired echo tail: ignore. */
                } else if (sup || !near_ok) {
                    if (v->rh_vcm_fresh) {
                        /* TEMP_RH_VCM_DBG: remove before final build/commit */
                        static uint64_t dbg_skip_ns;
                        static int dbg_skip_n;
                        if (dbg_skip_n < 40 && (rh_now_ns < dbg_skip_ns || rh_now_ns - dbg_skip_ns >= 50000000ull)) {
                            dbg_skip_ns = rh_now_ns;
                            dbg_skip_n++;
                            const char *reason = sup ? "suppressed" : "far";
                            rt_log("[rh vcm dbg] exp skip reason=%s crc=%08x near=%.2f played=%llu sup=%d",
                                   reason, v->rh_crc, near, (unsigned long long)v->played, sup);
                        }
                        if (sup) v->rh_vcm_fresh = 0;
                    }
                    if (v->rh_vcm_exp_state == 1) {
                        v->rh_vcm_exp_age += dt_v;
                        if (sup || v->rh_vcm_exp_age >= 0.210f) v->rh_vcm_exp_state = 2;
                    }
                } else {
                    float pan_l = near > 1e-4f ? nl / near : 1.0f;
                    float pan_r = near > 1e-4f ? nr / near : 1.0f;
                    if (v->rh_vcm_exp_state == 0) {
                        v->rh_vcm_exp_state = 1;
                        v->rh_vcm_exp_age = 0.0f;
                        v->rh_vcm_fresh = 0;
                        double e_tot = 0.0;
                        for (int k = 0; k < frames; k++) {
                            for (int c = 0; c < cc; c++) {
                                float s = vs[c][k];
                                e_tot += (double)s * (double)s;
                            }
                        }
                        float rms = (float)sqrt(e_tot / (double)(frames * cc));
                        combat_vcm_arm_explosion(near, pan_l, pan_r, rh_now_ns, v->rh_crc, rms, v->played);
                    }
                    float win = 1.0f;
                    if (v->rh_vcm_exp_age >= 0.210f) {
                        win = 0.0f;
                        v->rh_vcm_exp_state = 2;
                    } else if (v->rh_vcm_exp_age > 0.120f) {
                        float u = (0.210f - v->rh_vcm_exp_age) / 0.090f;
                        win = u * u;
                    }
                    v->rh_vcm_exp_age += dt_v;
                    if (win > 0.0f) {
                        exp_voices++;
                        if (near > exp_max_near) exp_max_near = near;
                        float prox = vcm_clampf((near - 0.12f) / 0.45f, 0.35f, 1.25f) * win;
                        float gl = pan_l * prox;
                        float gr = pan_r * prox;
                        if (cc == 1) {
                            for (int k = 0; k < frames; k++) {
                                float x = vs[0][k];
                                exp_pcm[0][k] += x * gl;
                                exp_pcm[1][k] += x * gr;
                            }
                        } else {
                            for (int k = 0; k < frames; k++) {
                                exp_pcm[0][k] += vs[0][k] * gl;
                                exp_pcm[1][k] += vs[1][k] * gr;
                            }
                        }
                    }
                }
            } else if (v->rh_vcm == AUDIO_VCM_SURF_FAST || v->rh_vcm == AUDIO_VCM_SURF_EDGE ||
                       v->rh_vcm == AUDIO_VCM_RAIN || v->rh_vcm == AUDIO_VCM_UH_HUM ||
                       v->rh_vcm == AUDIO_VCM_GLIDE_WIND || v->rh_vcm == AUDIO_VCM_DIVE_WIND) {
                int skip_cont = rh_suppressed ||
                                ((v->rh_vcm == AUDIO_VCM_SURF_FAST || v->rh_vcm == AUDIO_VCM_SURF_EDGE) && surf_air) ||
                                (v->rh_vcm == AUDIO_VCM_GLIDE_WIND && !(player_gliding || surf_air)) ||
                                (v->rh_vcm == AUDIO_VCM_DIVE_WIND && (!surf_air || player_gliding || player_swimming || surf_active));
                if (!skip_cont) {
                    float near = voice_near_gain(r, m, v, cc);
                    if (audio_cat_vcm_gate(v->rh_vcm, NULL, 0, near)) {
                        double e_tot = 0.0;
                        for (int k = 0; k < frames; k++) {
                            for (int c = 0; c < cc; c++) {
                                float sv = vs[c][k];
                                e_tot += (double)sv * (double)sv;
                            }
                        }
                        float rms = (float)sqrt(e_tot / (double)(frames * cc));
                        float lvl = rms * vcm_clampf(near, 0.25f, 1.35f);
                        if (v->rh_vcm == AUDIO_VCM_RAIN) {
                            if (lvl > rain_frame_lvl) rain_frame_lvl = lvl;
                        } else if (v->rh_vcm == AUDIO_VCM_UH_HUM) {
                            if (lvl > uh_hum_frame_lvl) uh_hum_frame_lvl = lvl;
                        } else if (v->rh_vcm == AUDIO_VCM_GLIDE_WIND) {
                            if (lvl > glide_frame_lvl) glide_frame_lvl = lvl;
                        } else if (v->rh_vcm == AUDIO_VCM_DIVE_WIND) {
                            if (lvl > dive_frame_lvl) dive_frame_lvl = lvl;
                        } else {
                            if (lvl > surf_frame_lvl) surf_frame_lvl = lvl;
                            if (v->rh_vcm == AUDIO_VCM_SURF_EDGE && lvl > 0.002f) surf_frame_edge = 1;
                            if (v->rh_vcm_mat != AUDIO_MAT_DEFAULT && lvl > 0.002f) surf_frame_mat = v->rh_vcm_mat;
                        }
                    }
                }
            } else if (v->rh_vcm_fresh) {
                uint8_t fresh = v->rh_vcm_fresh;
                int vcm_is_swing = (v->rh_vcm == AUDIO_VCM_SWING);
                int vcm_is_2d = (v->rh_vcm == AUDIO_VCM_UH_GRAB || v->rh_vcm == AUDIO_VCM_UH_GLUE ||
                                 v->rh_vcm == AUDIO_VCM_HORSE_STEP || v->rh_vcm == AUDIO_VCM_HORSE_SPUR ||
                                 v->rh_vcm == AUDIO_VCM_GLIDE_POP || v->rh_vcm == AUDIO_VCM_CLIMB_GRAB);
                int vcm_is_loco = (v->rh_vcm == AUDIO_VCM_STEP_FAST || v->rh_vcm == AUDIO_VCM_STEP_SLOW ||
                                   v->rh_vcm == AUDIO_VCM_STEP_NAKED || v->rh_vcm == AUDIO_VCM_LAND ||
                                   v->rh_vcm == AUDIO_VCM_WATER || v->rh_vcm == AUDIO_VCM_WATER_DEEP || vcm_is_2d);
                int is_water_loco = (v->rh_vcm == AUDIO_VCM_WATER || v->rh_vcm == AUDIO_VCM_WATER_DEEP ||
                                     (v->rh_vcm == AUDIO_VCM_LAND && v->rh_vcm_mat == AUDIO_MAT_WATER));
                int is_water_splash = (v->rh_vcm == AUDIO_VCM_LAND && v->rh_vcm_mat == AUDIO_MAT_WATER) ||
                                      ((v->rh_vcm == AUDIO_VCM_WATER || v->rh_vcm == AUDIO_VCM_WATER_DEEP) &&
                                       (v->rh_vcm_sub == 1 || v->rh_vcm_sub == 2));
                int is_2c_foot = (v->rh_vcm == AUDIO_VCM_STEP_FAST || v->rh_vcm == AUDIO_VCM_STEP_SLOW ||
                                  v->rh_vcm == AUDIO_VCM_STEP_NAKED || v->rh_vcm == AUDIO_VCM_LAND || is_water_loco);
                int gate_ok = (vcm_is_swing || vcm_is_loco) ? (input_audio_vcm_gain() > 0.001f) : !rh_suppressed;
                if (is_water_loco && !is_water_splash && player_swimming) gate_ok = 0;
                if (is_2c_foot && surf_air && v->rh_vcm != AUDIO_VCM_LAND && !is_water_splash) gate_ok = 0;
                if ((v->rh_vcm == AUDIO_VCM_STEP_FAST || v->rh_vcm == AUDIO_VCM_STEP_SLOW ||
                     v->rh_vcm == AUDIO_VCM_STEP_NAKED) && surf_active) gate_ok = 0;
                if ((v->rh_vcm == AUDIO_VCM_HORSE_STEP || v->rh_vcm == AUDIO_VCM_HORSE_SPUR) && !player_riding)
                    gate_ok = 0;
                if (v->rh_vcm == AUDIO_VCM_CLIMB_GRAB && (player_ladder || surf_active)) gate_ok = 0;
                int is_dry_sprint_step = (v->rh_vcm == AUDIO_VCM_STEP_FAST || v->rh_vcm == AUDIO_VCM_STEP_NAKED) &&
                                         !is_water_loco;
                if (is_dry_sprint_step && !player_sprinting) {
                    if (gate_ok) {
                        /* TEMP_RH_VCM_DBG: remove before final build/commit */
                        static uint64_t dbg_jog_ns;
                        static int dbg_jog_n;
                        if (dbg_jog_n < 30 && (rh_now_ns < dbg_jog_ns || rh_now_ns - dbg_jog_ns >= 350000000ull)) {
                            dbg_jog_ns = rh_now_ns;
                            dbg_jog_n++;
                            rt_log("[rh vcm dbg] 2c step skip (not sprinting) vcm=%s mat=%s sub=%u",
                                   vcm_kind_name(v->rh_vcm), vcm_mat_name(v->rh_vcm_mat), (unsigned)v->rh_vcm_sub);
                        }
                    }
                    gate_ok = 0;
                }
                if (v->rh_vcm == AUDIO_VCM_STEP_SLOW && !is_water_loco) {
                    /* Running-only footsteps on dry land: ignore normal walking voices cleanly */
                    v->rh_vcm_fresh = 0;
                } else if (!gate_ok && is_water_loco) {
                    /* TEMP_RH_VCM_DBG: remove before final build/commit */
                    static uint64_t dbg_wg_ns;
                    static int dbg_wg_n;
                    if (dbg_wg_n < 40 && (rh_now_ns < dbg_wg_ns || rh_now_ns - dbg_wg_ns >= 80000000ull)) {
                        dbg_wg_ns = rh_now_ns;
                        dbg_wg_n++;
                        const char *reason = (player_swimming && !is_water_splash) ? "swimming"
                                           : (surf_air && v->rh_vcm != AUDIO_VCM_LAND && !is_water_splash) ? "airborne"
                                           : "suppressed_or_ducked";
                        rt_log("[rh vcm dbg] 2c water skip reason=%s vcm=%s crc=%08x",
                               reason, vcm_kind_name(v->rh_vcm), v->rh_crc);
                    }
                    v->rh_vcm_fresh = 0;
                } else if (gate_ok) {
                    double e_tot = 0.0, e_l = 0.0, e_r = 0.0;
                    for (int k = 0; k < frames; k++) {
                        for (int c = 0; c < cc; c++) {
                            float s = vs[c][k];
                            e_tot += (double)s * (double)s;
                        }
                        if (cc >= 2) {
                            e_l += (double)vs[0][k] * (double)vs[0][k];
                            e_r += (double)vs[1][k] * (double)vs[1][k];
                        }
                    }
                    float rms = (float)sqrt(e_tot / (double)(frames * cc));
                    float pre_thr = (v->rh_vcm == AUDIO_VCM_LAND) ? 0.0015f : 0.003f;
                    uint64_t pre_cap = (uint64_t)frames * (v->rh_vcm == AUDIO_VCM_LAND ? 8ull : 4ull);
                    int immediate_2d = (v->rh_vcm == AUDIO_VCM_UH_GRAB || v->rh_vcm == AUDIO_VCM_UH_GLUE ||
                                        v->rh_vcm == AUDIO_VCM_HORSE_SPUR || v->rh_vcm == AUDIO_VCM_GLIDE_POP);
                    if ((v->rh_vcm == AUDIO_VCM_HIT_LIGHT || (vcm_is_loco && !is_water_loco && !immediate_2d)) &&
                        rms < pre_thr && v->played < pre_cap) {
                        /* Pre-roll leading silence: wait for audible contact before firing snap/step/land. */
                    } else {
                        v->rh_vcm_fresh = 0;
                        if (vcm_is_loco) {
                            float fire_thr = (v->rh_vcm == AUDIO_VCM_LAND) ? 0.0008f : 0.0015f;
                            if (is_water_loco || immediate_2d || rms >= fire_thr) {
                                float trig_rms = (is_water_loco || immediate_2d) ? fmaxf(rms, 0.025f) : rms;
                                uint8_t trig_sub = v->rh_vcm_sub;
                                if (v->rh_vcm == AUDIO_VCM_GLIDE_POP && trig_sub == 0) {
                                    trig_sub = g_combat_vcm.glide_wind_live ? 2 : 1;
                                }
                                combat_vcm_trigger_loco(v->rh_vcm, v->rh_vcm_mat, trig_sub, v->rh_vcm_near,
                                                        trig_rms, player_sprinting, rh_now_ns);
                                if (is_water_loco && g_combat_vcm.water_last_ns == rh_now_ns) {
                                    water_frame_lvl = 0.0f;
                                    for (int j = 0; j < r->param.voice_count; j++) {
                                        if (j != i && r->voices[j].rh_vcm_exp_state == 1 &&
                                            (r->voices[j].rh_vcm == AUDIO_VCM_WATER ||
                                             r->voices[j].rh_vcm == AUDIO_VCM_WATER_DEEP)) {
                                            r->voices[j].rh_vcm_exp_state = 2;
                                        }
                                    }
                                }
                                if (v->rh_vcm == AUDIO_VCM_WATER || v->rh_vcm == AUDIO_VCM_WATER_DEEP) {
                                    v->rh_vcm_exp_state = 1;
                                    v->rh_vcm_exp_age = 0.0f;
                                }
                            }
                        } else if (!(v->rh_vcm == AUDIO_VCM_HIT_LIGHT && rms < 0.004f)) {
                            float l_bal = 1.0f, r_bal = 1.0f;
                            if (cc >= 2) {
                                float rms_l = (float)sqrt(e_l / (double)frames);
                                float rms_r = (float)sqrt(e_r / (double)frames);
                                float hi = rms_l > rms_r ? rms_l : rms_r;
                                if (hi > 1e-4f) {
                                    l_bal = vcm_clampf(rms_l / hi, 0.72f, 1.0f);
                                    r_bal = vcm_clampf(rms_r / hi, 0.72f, 1.0f);
                                }
                            }
                            combat_vcm_trigger(v->rh_vcm, fresh == 2, v->rh_vcm_near, rms, l_bal, r_bal, rh_now_ns, v->rh_crc);
                        }
                    }
                } else {
                    v->rh_vcm_fresh = 0;
                }
            }
            if ((v->rh_vcm == AUDIO_VCM_WATER || v->rh_vcm == AUDIO_VCM_WATER_DEEP) &&
                v->rh_vcm_exp_state == 1 && !rh_suppressed && !player_swimming && !surf_air) {
                float sr_v = v->in.sample_rate > 0 ? (float)v->in.sample_rate : (float)r->param.sample_rate;
                float dt_v = (float)frames / (sr_v > 1000.0f ? sr_v : 48000.0f);
                float max_age = (v->rh_vcm == AUDIO_VCM_WATER_DEEP) ? 0.115f : 0.065f;
                float full_age = (v->rh_vcm == AUDIO_VCM_WATER_DEEP) ? 0.055f : 0.032f;
                float win = 1.0f;
                if (v->rh_vcm_exp_age >= max_age) {
                    win = 0.0f;
                    v->rh_vcm_exp_state = 2;
                } else if (v->rh_vcm_exp_age > full_age) {
                    float u = (max_age - v->rh_vcm_exp_age) / (max_age - full_age);
                    win = u * u;
                }
                v->rh_vcm_exp_age += dt_v;
                if (win > 0.0f) {
                    double e_tot = 0.0;
                    float pk = 0.0f;
                    for (int k = 0; k < frames; k++) {
                        for (int c = 0; c < cc; c++) {
                            float s = vs[c][k];
                            e_tot += (double)s * (double)s;
                            float a = fabsf(s);
                            if (a > pk) pk = a;
                        }
                    }
                    float w_rms = (float)sqrt(e_tot / (double)(frames * cc));
                    float lvl = (0.60f * w_rms + 0.40f * pk) * vcm_clampf(v->rh_vcm_near, 0.25f, 1.35f) * win;
                    if (lvl > water_frame_lvl) water_frame_lvl = lvl;
                }
            }
            if (rh != RENHDRUM_SND_NONE && input_haptics_extended()) {
                float mix_g = voice_near_gain(r, m, v, cc);
                int mask = rh_effective_audio_route(rh);
                if ((mask & RENHDRUM_ROUTE_PAD) && mix_g >= 0.02f) {
                    float mono[MAX_FRAME];
                    float g = vcm_clampf(mix_g, 0.0f, 1.0f);
                    float pk = 0.0f;
                    const float inv_cc = g / (float)cc;
                    if (cc == 1) {
                        for (int k = 0; k < frames; k++) {
                            float s = vs[0][k] * g;
                            mono[k] = s;
                            float a = fabsf(s);
                            if (a > pk) pk = a;
                        }
                    } else {
                        for (int k = 0; k < frames; k++) {
                            float sum = 0.0f;
                            for (int c = 0; c < cc; c++) sum += vs[c][k];
                            float s = sum * inv_cc;
                            mono[k] = s;
                            float a = fabsf(s);
                            if (a > pk) pk = a;
                        }
                    }
                    if (pk >= 0.0005f) {
                        int pushed = rh_game_audio_push((uint32_t)(i + 1), rh, mono, (size_t)frames, 1,
                                                        (int)r->param.sample_rate);
                        {
                            /* TEMP_RH_VCM_DBG: remove before final build/commit */
                            static uint64_t dbg_spk_ns;
                            static int dbg_spk_n;
                            if (dbg_spk_n < 24 && (rh_now_ns < dbg_spk_ns || rh_now_ns - dbg_spk_ns >= 250000000ull)) {
                                char snm[128] = "";
                                if (v->rh_crc != 0) rh_sound_name_of(v->rh_crc, snm, sizeof snm);
                                dbg_spk_ns = rh_now_ns;
                                dbg_spk_n++;
                                rt_log("[rh vcm dbg] spk push name='%s' cls=%s mix=%.2f pk=%.3f routing=%d raw_mask=0x%x eff_mask=0x%x pushed=%d",
                                       snm[0] ? snm : "?", rh_class_name(rh), mix_g, pk, input_speaker_routing(),
                                       rh_game_audio_route(rh), mask, pushed);
                            }
                        }
                        if (rh_snd_log_enabled()) {
                            plat_mutex_lock(&rh_log_lock);
                            rh_log_pushed_frames += (uint64_t)frames;
                            plat_mutex_unlock(&rh_log_lock);
                        }
                    }
                }
                if (!(mask & RENHDRUM_ROUTE_MAIN)) vvol = 0.0f;
            }
        }
#endif
        if (v->in.splitter_id != SPLITTER_UNUSED && v->in.splitter_id < (uint32_t)m->nsplit) {
            const SplitInfo *s = &m->split[v->in.splitter_id];
            for (int c = 0; c < cc; c++) for (int k = c; k < s->ndest; k += cc) {
                SplitDest *d = &m->dest[s->ids[k]];
                if (!d->used || !mix_valid(r, d->dest)) continue;
                const float *source=splitter_filter(d,vs[c],filtered,frames);
                for (int b = 0; b < r->mixes[d->dest].buffer_count && b < 24; b++) accumulate(m, m->offset[d->dest] + b, source, d->vol[b] * vvol, frames);
            }
        } else if (mix_valid(r, v->in.mix_id)) {
            for (int c = 0; c < cc; c++) {
                int32_t id = v->in.channel_ids[c]; if (id < 0 || id >= r->param.voice_count * 6) continue;
                const AudrenChannelIn *ch = &r->channels[id];
                for (int b = 0; b < r->mixes[v->in.mix_id].buffer_count && b < 24; b++) accumulate(m, m->offset[v->in.mix_id] + b, vs[c], ch->mix[b] * vvol, frames);
            }
        }
    }
#ifdef _WIN32
    if (rh_on && !rh_suppressed && !player_swimming && !surf_active && input_audio_vcm_gain() > 0.001f) {
        if (player_gliding || air_fall_ms >= 140) g_combat_vcm.real_air_ns = rh_now_ns;
        if (player_landing && !g_combat_vcm.prev_verb_land && g_combat_vcm.real_air_ns != 0 &&
            rh_now_ns >= g_combat_vcm.real_air_ns && (rh_now_ns - g_combat_vcm.real_air_ns) < 450000000ull) {
            g_combat_vcm.land_fb_pending = 1;
            g_combat_vcm.land_fb_due_ns = rh_now_ns + 45000000ull;
        }
        if (g_combat_vcm.land_fb_pending && rh_now_ns >= g_combat_vcm.land_fb_due_ns) {
            g_combat_vcm.land_fb_pending = 0;
            int recent_land = g_combat_vcm.land_last_ns != 0 && rh_now_ns >= g_combat_vcm.land_last_ns &&
                              (rh_now_ns - g_combat_vcm.land_last_ns) < 180000000ull;
            int recent_water = g_combat_vcm.water_last_ns != 0 && rh_now_ns >= g_combat_vcm.water_last_ns &&
                               (rh_now_ns - g_combat_vcm.water_last_ns) < 180000000ull;
            if (!recent_land && !recent_water) {
                int fb_mat = g_combat_vcm.last_ground_mat ? g_combat_vcm.last_ground_mat : AUDIO_MAT_MED;
                combat_vcm_trigger_loco(AUDIO_VCM_LAND, fb_mat, 0, 0.70f, 0.03f, player_sprinting, rh_now_ns);
            }
        }
        g_combat_vcm.prev_verb_land = player_landing;
    } else {
        g_combat_vcm.land_fb_pending = 0;
        g_combat_vcm.prev_verb_land = 0;
    }
    int freefall_air = (surf_air && !player_gliding && !player_swimming && !surf_active);
    combat_vcm_step(rh_on, (float)frames / (float)r->param.sample_rate,
                    (float)r->param.sample_rate, exp_pcm, frames, exp_voices, exp_max_near,
                    surf_frame_lvl, surf_frame_edge, surf_frame_mat, surf_active, surf_air, surf_speed,
                    rain_frame_lvl, water_frame_lvl, uh_hum_frame_lvl, glide_frame_lvl, dive_frame_lvl,
                    player_gliding, freefall_air, player_fast_dive, fall_speed, air_fall_ms);
#endif
    /* submixes: deepest first, so every mix is complete before it is folded into its destination */
    int order[256], n = 0, depth[256];
    for (int i = 1; i < mc && n < 256; i++) if (r->mixes[i].in_use) { depth[n] = mix_depth(r, i); order[n++] = i; }
    for (int a = 0; a < n; a++) for (int b = a + 1; b < n; b++) if (depth[b] > depth[a]) { int t = order[a]; order[a] = order[b]; order[b] = t; t = depth[a]; depth[a] = depth[b]; depth[b] = t; }
    for (int a = 0; a < n; a++) {
        mix_effects(r, order[a]);
        const AudrenMixIn *x = &r->mixes[order[a]]; int src = m->offset[order[a]];
        if (x->dest_splitter_id != SPLITTER_UNUSED && x->dest_splitter_id < (uint32_t)m->nsplit) {
            const SplitInfo *s = &m->split[x->dest_splitter_id];
            for (int c = 0; c < x->buffer_count && c < 24; c++) for (int k = c; k < s->ndest; k += x->buffer_count) {
                SplitDest *d = &m->dest[s->ids[k]];
                if (!d->used || !mix_valid(r, d->dest)) continue;
                const float *source=splitter_filter(d,mixbuf(m,src+c),filtered,frames);
                for (int b = 0; b < r->mixes[d->dest].buffer_count && b < 24; b++) accumulate(m, m->offset[d->dest] + b, source, d->vol[b] * x->volume, frames);
            }
        } else if (mix_valid(r, x->dest_mix_id)) {
            for (int c = 0; c < x->buffer_count && c < 24; c++)
                for (int b = 0; b < r->mixes[x->dest_mix_id].buffer_count && b < 24; b++) accumulate(m, m->offset[x->dest_mix_id] + b, mixbuf(m, src + c), x->mix[c][b] * x->volume, frames);
        }
    }
    if (r->mixes[0].in_use) mix_effects(r, 0);
    /* device sink */
    const AudrenSinkIn *sink = NULL;int circular=0;
    for (int i = 0; i < r->param.sink_count; i++) if (r->sinks[i].in_use) {
        if(r->sinks[i].type!=SINK_CIRCULAR){m->sink_address[i]=0;m->sink_size[i]=m->sink_offset[i]=m->sink_old[i]=m->sink_written[i]=0;}
        if (r->sinks[i].type == SINK_DEVICE && !sink) sink = &r->sinks[i];
        else if (r->sinks[i].type == SINK_CIRCULAR){mix_circular_sink(r,i);circular=1;}
    } else {m->sink_address[i]=0;m->sink_size[i]=m->sink_offset[i]=m->sink_old[i]=m->sink_written[i]=0;}
    const int oc = m->channels;
    float *out=m->output_scratch;
    memset(out, 0, sizeof(float) * (size_t)oc * (size_t)frames);
    if (sink && sink->input_count >= 1 && sink->input_count <= 6) {
        if (!(m->reported & (1u << 6))) {
            m->reported |= 1u << 6;
            rt_log("audio: device sink has %u inputs, output %s", sink->input_count, oc == 6 ? "5.1" : "stereo");
        }
        const float gain = host_volume() * atomic_load(&device_volume) * (r->mixes[0].in_use ? r->mixes[0].volume : 1.0f);
        const float *ch[6] = {0};
        float raw[2 * MAX_FRAME];
        for (uint32_t c = 0; c < sink->input_count; c++) if (sink->inputs[c] >= 0 && sink->inputs[c] < m->nbuf) ch[c] = mixbuf(m, sink->inputs[c]);
        for (int k = 0; k < frames; k++) {
            float s[OUT_MAX] = {0};   /* FL FR C LFE RL RR */
            if (sink->input_count >= 6 && oc == 6) {
                for (int c = 0; c < 6; c++) s[c] = ch[c] ? ch[c][k] : 0;
            } else if (sink->input_count >= 6) {   /* 5.1 -> stereo; the LFE is left out, as the Switch's downmix does */
                float ff = sink->downmix_enabled ? sink->downmix[0] : 1.0f, cf = sink->downmix_enabled ? sink->downmix[1] : 0.7071f, sf = sink->downmix_enabled ? sink->downmix[2] : 0.7071f;
                float C = ch[2] ? ch[2][k] : 0;
                s[0] = ff * (ch[0] ? ch[0][k] : 0) + cf * C + sf * (ch[4] ? ch[4][k] : 0);
                s[1] = ff * (ch[1] ? ch[1][k] : 0) + cf * C + sf * (ch[5] ? ch[5][k] : 0);
            } else if (sink->input_count >= 2) { s[0] = ch[0] ? ch[0][k] : 0; s[1] = ch[1] ? ch[1][k] : 0; }
            else s[0] = s[1] = ch[0] ? ch[0][k] : 0;
            raw[2 * k] = s[0] * gain; raw[2 * k + 1] = s[1] * gain;   /* TOTK_AUDIO_DUMP: the front pair before clipping */
            for (int c = 0; c < oc; c++) {
                float x = s[c] * gain;
                out[oc * k + c] = x > 1 ? 1 : x < -1 ? -1 : x;
            }
        }
        sink_dump(raw, frames);
    } else if (!sink && !circular) report_once(m, 5, "no device sink in use", r->param.sink_count);
    level_note(r, m, out, frames);
    output_push(m, out, frames);
}

// ---- IAudioDevice: one output device, stereo or 5.1 (output_channels)
static const char device_name[] = "AudioTvOutput";

static void put_name(const IpcBuffer *b, IpcResponse *rs, int pointer) {
    if (!b->size) return;
    char *dst = ipc_guest(b->addr, b->size);
    size_t n = b->size < sizeof device_name ? b->size : sizeof device_name;
    memset(dst, 0, b->size);
    memcpy(dst, device_name, n);
    if (pointer) rs->xout[rs->nxout++] = (IpcBuffer){b->addr, b->size, b->index};
}

static IpcBuffer out_buffer(const IpcRequest *rq, int *pointer) {
    *pointer = !(rq->nb && rq->b[0].size) && rq->nc && rq->c[0].size;
    return *pointer ? rq->c[0] : rq->nb ? rq->b[0] : (IpcBuffer){0};
}

void audio_device_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    static uint32_t change_event;   // device change events: never signalled, the device does not change
    int pointer;
    switch (rq->cmd) {
    case 0: case 6: case 14: {   // ListAudioDeviceName(Auto), ListAudioOutputDeviceName [13.0.0+]
        IpcBuffer b = out_buffer(rq, &pointer);
        int32_t n = b.size >= 0x100 ? 1 : 0;
        if (n) put_name(&b, rs, pointer);
        IPC_OUT(rs, n);
        return;
    }
    case 1: case 7: {   // SetAudioDeviceOutputVolume(Auto)
        float v = IPC_ARG(rq, float, 0);
        atomic_store(&device_volume, isfinite(v) ? v : 0.0f);
        return;
    }
    case 2: case 8: { float v = atomic_load(&device_volume); IPC_OUT(rs, v); return; }   // GetAudioDeviceOutputVolume(Auto)
    case 3: case 10: case 13: {   // GetActiveAudioDeviceName(Auto), GetActiveAudioOutputDeviceName [13.0.0+]
        IpcBuffer b = out_buffer(rq, &pointer);
        put_name(&b, rs, pointer);
        return;
    }
    case 5: { int32_t n = output_channels(); IPC_OUT(rs, n); return; }   // GetActiveChannelCount
    case 4: case 11: case 12: {   // QueryAudioDeviceSystemEvent, ...InputEvent, ...OutputEvent
        uint32_t ev = __atomic_load_n(&change_event, __ATOMIC_ACQUIRE);
        if (!ev) {
            uint32_t mine = kern_event_new(), expected = 0;
            if (__atomic_compare_exchange_n(&change_event, &expected, mine, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                ev = mine;
            else
                ev = expected;   // the loser's event stays unused (no host-side close yet)
        }
        rs->copy[rs->ncopy++] = kern_event_readable(ev);
        return;
    }
    default: ipc_unimplemented(s, rq);
    }
}
