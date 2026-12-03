// Sound categories (music, effects, voices) for the volume_music / volume_sfx / volume_voice settings.
//
// The audio renderer only sees sample memory, so the category is learned where the game loads its sounds:
//   - RomFS opens and reads of Sound/Resource/ files (romfs.c romfs_open / romfs_read): the file name gives the
//     category (BGM_* music, NV_* and *_Vo_* / *Voice* voices, the rest effects);
//   - zstd decodes of BARS banks (ov_zstd.c decode): each bank entry's AMTA name refines the bank's category;
//   - Opus decodes (ov_media.c ov_decode): the decoded PCM inherits the category of the packet it came from.
// Two tables answer the mixer (audio_mixer.c voice_category):
//   - DSP-ADPCM coefficient tables, by a hash of their 32 bytes, read from each BWAV channel header. The game copies
//     these coefficients next to the voice, so a voice's own table names its sound wherever its samples live;
//   - guest address ranges of loaded or decoded audio, newest first, for PCM voices (Opus output).
// Everything here runs only while one of the three settings is below 100 (audio_cat_active): at the defaults no table
// is written or read. A setting moved during play classifies what loads from then on; sounds loaded before (an area's
// effect banks, a stream opened earlier) are found when their next stream read lands, otherwise they count as effects.
#include "audio_cat.h"
#include "cfg.h"
#include "host.h"
#include "platform/platform.h"
#ifdef _WIN32
#include "renhdrum_recomp_bridge.h"
#include "totk_sound_rules.h"
#endif

#include <stdatomic.h>
#include <string.h>
#include <strings.h>

#define RANGE_CAP 4096    // address ranges, a ring: the oldest go first. Lookups scan it, so it stays small
#define COEF_CAP 65536    // coefficient tables, open addressing; a full probe run drops the new table (it counts as SFX)
#define COEF_PROBES 64
#define RH_NEAR_GAIN 0.35f

#ifndef RENHDRUM_SND_DEVICE
#define RENHDRUM_SND_DEVICE 1
#endif
#ifndef RENHDRUM_SND_WEAPON
#define RENHDRUM_SND_WEAPON 2
#define RENHDRUM_SND_HIT 3
#endif

int rh_pad_gate(int cls, int is_bow_name, int bow_recent, int is_player_hit, float near) {
    if (cls != RENHDRUM_SND_WEAPON && cls != RENHDRUM_SND_HIT) return cls;
    if (is_bow_name) return bow_recent ? cls : 0;
    if (is_player_hit) return cls;
    return near >= RH_NEAR_GAIN ? cls : 0;
}

typedef struct {
    uint64_t start, end;
    uint8_t cat;
    uint8_t rh;
    uint8_t vcm;
    uint8_t mat;
    uint32_t rh_crc;
} Range;

static Range ranges[RANGE_CAP];
static uint32_t range_head;              // ranges written so far; under range_lock
static PlatMutex range_lock = PLAT_MUTEX_INIT;

typedef struct {
    _Atomic uint64_t hash;   // 0 = free; a slot is claimed once and never freed
    _Atomic uint8_t cat;
    _Atomic uint8_t rh;
    _Atomic uint8_t vcm;
    _Atomic uint8_t mat;
    _Atomic uint32_t rh_crc;
} Coef;

static Coef coefs[COEF_CAP];

typedef struct {
    uint64_t guest;
    uint8_t cat;
} Decoder;

static Decoder decoders[64];             // the category each Opus decoder produced last; under decoder_lock
static unsigned decoder_next;
static PlatMutex decoder_lock = PLAT_MUTEX_INIT;

static _Atomic uint64_t coef_count[4], range_count, bars_count;

int audio_cat_active(void) {
    static _Atomic unsigned seen = ~0u;
    static _Atomic int on;
    unsigned ver = cfg_version();
    if (atomic_load_explicit(&seen, memory_order_acquire) != ver) {
        int a = cfg_double("TOTK_VOLUME_MUSIC") < 100 || cfg_double("TOTK_VOLUME_SFX") < 100 ||
                cfg_double("TOTK_VOLUME_VOICE") < 100;
        atomic_store_explicit(&on, a, memory_order_relaxed);
        atomic_store_explicit(&seen, ver, memory_order_release);
    }
    return atomic_load_explicit(&on, memory_order_relaxed);
}

int audio_cat_rh_on(void) {
#ifdef _WIN32
    static _Atomic unsigned seen = ~0u;
    static _Atomic int on;
    static _Atomic int tbl_state;   // 0 = untested, 1 = missing, 2 = ready
    static PlatMutex init_lock = PLAT_MUTEX_INIT;
    unsigned ver = cfg_version();
    if (atomic_load_explicit(&seen, memory_order_acquire) != ver) {
        int hd = cfg_bool("TOTK_HD_RUMBLE") != 0;
        int ready = 0;
        if (hd) {
            int st = atomic_load_explicit(&tbl_state, memory_order_acquire);
            if (st == 0) {
                plat_mutex_lock(&init_lock);
                st = atomic_load_explicit(&tbl_state, memory_order_relaxed);
                if (st == 0) {
                    static const uint8_t probe = 0;
                    int has_tbl = rh_sound_table_add_bars(&probe, 1) < 0;
                    if (has_tbl) rh_sound_table_rules(TOTK_SOUND_RULES);
                    st = has_tbl ? 2 : 1;
                    atomic_store_explicit(&tbl_state, st, memory_order_release);
                }
                plat_mutex_unlock(&init_lock);
            }
            ready = (st == 2);
        }
        atomic_store_explicit(&on, hd && ready, memory_order_relaxed);
        atomic_store_explicit(&seen, ver, memory_order_release);
    }
    return atomic_load_explicit(&on, memory_order_relaxed);
#else
    return 0;
#endif
}

static int ci_str_has(const char *haystack, const char *needle) {
    size_t nlen = strlen(needle);
    for (; *haystack; haystack++)
        if (strncasecmp(haystack, needle, nlen) == 0) return 1;
    return 0;
}

static int has_any_token(const char *name, const char *const *tokens, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (ci_str_has(name, tokens[i])) return 1;
    }
    return 0;
}

int audio_cat_vcm_kind_from_name(const char *name) {
    if (!name || !name[0]) return AUDIO_VCM_NONE;

    // Bomb & explosion checks: exclude countdown beeps, warning signs, charge/shocked loops, voice lines, enemy deaths, and bow launch first.
    if (strncmp(name, "BombArrow_Shoot", 15) == 0) return AUDIO_VCM_HIT;
    int exp_excluded = ci_str_has(name, "Sign") || ci_str_has(name, "SwitchOn") ||
                       ci_str_has(name, "Charge") || ci_str_has(name, "Warning") ||
                       ci_str_has(name, "Shocked") || ci_str_has(name, "Fuse_Loop") ||
                       ci_str_has(name, "_Vo_") || strncasecmp(name, "Vo_", 3) == 0 ||
                       ci_str_has(name, "DEAD") || ci_str_has(name, "Death") ||
                       ci_str_has(name, "Die") || ci_str_has(name, "_KO") ||
                       ci_str_has(name, "KO_");
    if (!exp_excluded &&
        (strncmp(name, "BombArrow_", 10) == 0 ||
         strncmp(name, "SpObj_TimerBomb_", 16) == 0 ||
         strncmp(name, "TimerBarrelBomb", 15) == 0 ||
         strncmp(name, "PhysicsKinematicsCollision_Bomb", 31) == 0 ||
         strncmp(name, "SE_BM_EXPLODE", 13) == 0 ||
         ci_str_has(name, "Explosion") ||
         ci_str_has(name, "Explode"))) {
        return AUDIO_VCM_EXPLOSION;
    }

    // Weapon / armor / ice break
    if (strncmp(name, "Weapon_Broken", 13) == 0 ||
        strncmp(name, "Armor_Stone_Break", 17) == 0 ||
        strncmp(name, "IceBreak_EnemyHit", 17) == 0) {
        return AUDIO_VCM_BREAK;
    }

    // Shield guard
    if (strncmp(name, "Guard_", 6) == 0) {
        return AUDIO_VCM_GUARD;
    }

    // Sword swings & player spin / beam attacks (exclude Ganondorf boss swings)
    if (!ci_str_has(name, "Ganondorf") &&
        (strncmp(name, "LSword_Whoosh_", 14) == 0 ||
         strncmp(name, "SE_SW_KAITENGIRI", 16) == 0 ||
         strncmp(name, "Pl_SpinAttack", 13) == 0 ||
         strncmp(name, "PlayerBeam_", 11) == 0)) {
        return AUDIO_VCM_SWING;
    }

    // Light foliage / grass cuts (distinguished from heavy solid hits)
    static const char *const light_tokens[] = {
        "Grass", "Leaf", "Leaves", "Bush", "Plant", "Weed", "Flower", "Foliage",
        "Cloth", "Fabric", "Rope", "Web", "Twig", "Shrub",
    };
    static const char *const solid_tokens[] = {
        "Stone", "Rock", "Metal", "Iron", "Wood", "Tree", "Armor", "Shield",
        "Wall", "Ground", "Ice", "Bone", "Mineral", "Ore", "Crystal",
        "Hard", "Heavy", "Box", "Barrel", "Pot", "Zonau", "Steel",
    };
    if (strncmp(name, "GrassCut", 8) == 0 ||
        strncmp(name, "CutGrass", 8) == 0 ||
        strncmp(name, "Obj_GrassCut", 12) == 0 ||
        (strncmp(name, "Fol_", 4) == 0 && !ci_str_has(name, "Arrow") &&
         (ci_str_has(name, "Cut") || ci_str_has(name, "Grass") || ci_str_has(name, "Leaf") ||
          ci_str_has(name, "Bush") || ci_str_has(name, "Plant")))) {
        return AUDIO_VCM_HIT_LIGHT;
    }
    if ((strncmp(name, "SE_SW_HIT_", 10) == 0 || strncmp(name, "Hit_Obj_", 8) == 0) &&
        has_any_token(name, light_tokens, sizeof light_tokens / sizeof *light_tokens) &&
        !has_any_token(name, solid_tokens, sizeof solid_tokens / sizeof *solid_tokens)) {
        return AUDIO_VCM_HIT_LIGHT;
    }

    // Solid strikes, hits & arrow impacts
    if (strncmp(name, "SE_SW_HIT_", 10) == 0 ||
        strncmp(name, "Hit_Enemy_", 10) == 0 ||
        strncmp(name, "EnemyHit_", 9) == 0 ||
        strncmp(name, "Hit_Player_", 11) == 0 ||
        strncmp(name, "Hit_Obj_", 8) == 0 ||
        strncmp(name, "Low_Damage_", 11) == 0 ||
        strncmp(name, "Mineral_ObjDamage", 17) == 0 ||
        strncmp(name, "Arrow_Hit_", 10) == 0 ||
        strncmp(name, "ArrowBounceCommon", 17) == 0 ||
        strncmp(name, "Fol_Obj_Arrow_Land_", 19) == 0) {
        return AUDIO_VCM_HIT;
    }

    // Outdoor near rain (exclude Cave/Far rain and voice lines)
    if (strncmp(name, "Env_Rain_Near", 13) == 0) {
        return AUDIO_VCM_RAIN;
    }

    // Player water splashes & wading (shallow vs. deep; exclude continuous _lp/Loop & swimming)
    if (!ci_str_has(name, "_lp") && !ci_str_has(name, "Loop") && !ci_str_has(name, "Swim")) {
        if (strncmp(name, "Fol_Pl_WaterIn_Deep", 19) == 0 ||
            strncmp(name, "Water_Out_Deep", 14) == 0 ||
            strncmp(name, "Pl_WaterTrackBog", 16) == 0 ||
            strncmp(name, "Cmn_Water_In_Move_", 18) == 0 ||
            strncmp(name, "Cmn_Water_HarfWater_", 20) == 0) {
            return AUDIO_VCM_WATER_DEEP;
        }
        if (strncmp(name, "Fol_Pl_WaterIn_", 15) == 0 ||
            strncmp(name, "Water_Out_Shallow", 17) == 0) {
            return AUDIO_VCM_WATER;
        }
        if (strncmp(name, "Fol_Pl_WaterMove_", 17) == 0 || strncmp(name, "Fol_Cmn_WaterMove_", 18) == 0) {
            if (ci_str_has(name, "Knee") || ci_str_has(name, "Waist") ||
                ci_str_has(name, "Bog") || ci_str_has(name, "Deep") ||
                ci_str_has(name, "Mid"))
                return AUDIO_VCM_WATER_DEEP;
            return AUDIO_VCM_WATER;
        }
        if (strncmp(name, "Water_Pl_Move", 13) == 0 || strncmp(name, "WaterLava_Pl_Move", 17) == 0) {
            if (ci_str_has(name, "Deep") || ci_str_has(name, "Knee") ||
                ci_str_has(name, "Waist") || ci_str_has(name, "Bog") ||
                ci_str_has(name, "Mid"))
                return AUDIO_VCM_WATER_DEEP;
            if (ci_str_has(name, "Shallow"))
                return AUDIO_VCM_WATER;
        }
    }

    // Ultrahand / Fuse ability (grab, active magnetic loop, glue attach / shake detach)
    if (!ci_str_has(name, "_Vo_") && strncasecmp(name, "Vo_", 3) != 0 &&
        strncasecmp(name, "Npc_Sage_", 9) != 0 && strncasecmp(name, "ZonauBoss_", 10) != 0) {
        if (strncmp(name, "UltraHand_Grab_lp", 17) == 0 ||
            strncmp(name, "UltraHand_Base_lp", 17) == 0 ||
            strncmp(name, "ScraBuild_Rope_Base_lp", 22) == 0 ||
            strncmp(name, "ScraBuild_Rope_Near_lp", 22) == 0 ||
            strncmp(name, "ScraBuild_Weapon_lp", 19) == 0) {
            return AUDIO_VCM_UH_HUM;
        }
        if (strncmp(name, "UltraHand_Cling", 15) == 0 ||
            strncmp(name, "UltraHand_Bond_Start", 20) == 0 ||
            strncmp(name, "UltraHand_Bond_End", 18) == 0 ||
            strncmp(name, "UltraHand_Before_Remove", 23) == 0 ||
            strncmp(name, "ScraBuild_Cling", 15) == 0 ||
            strncmp(name, "BluePrint_Part_Attach", 21) == 0 ||
            (strncmp(name, "SpecialParts_ScrabuildOn_", 25) == 0 && !ci_str_has(name, "Sage"))) {
            return AUDIO_VCM_UH_GLUE;
        }
        if (strncmp(name, "UltraHand_Start", 15) == 0 ||
            strncmp(name, "UltraHand_Shot", 14) == 0 ||
            strncmp(name, "UltraHand_Hit", 13) == 0 ||
            strncmp(name, "UltraHand_End", 13) == 0 ||
            strncmp(name, "UltraHand_Obj_Off", 17) == 0 ||
            strncmp(name, "UltraHand_Obj_Failure", 21) == 0 ||
            strncmp(name, "ScraBuild_Start", 15) == 0 ||
            strncmp(name, "ScraBuild_Cancel", 16) == 0) {
            return AUDIO_VCM_UH_GRAB;
        }
    }

    // Horse spurs / dash kick
    if (strncmp(name, "Pl_HorseSpurs", 13) == 0 ||
        strncmp(name, "Pl_HorseWldSpurs", 16) == 0 ||
        strncmp(name, "Horse_SpursWeak", 15) == 0) {
        return AUDIO_VCM_HORSE_SPUR;
    }

    // Fast/steep dive wind (check Wind_Glide_BaseDiveAttack before Wind_Glide_Base)
    if (strncmp(name, "Wind_Glide_BaseDiveAttack", 25) == 0 ||
        strncmp(name, "Pl_FallFlap_Fast", 16) == 0) {
        return AUDIO_VCM_DIVE_WIND;
    }

    // Player paraglider deploy/stow pops & active wind glide (excludes Event_Npc_*_Parashawl_*)
    if (strncmp(name, "Pl_Parashawl_Equip", 18) == 0 ||
        strncmp(name, "Pl_Parashawl_UnEquip", 20) == 0 ||
        strncmp(name, "Pl_Parashawl_FlapFast", 21) == 0) {
        return AUDIO_VCM_GLIDE_POP;
    }
    if (strncmp(name, "Wind_Glide_Base", 15) == 0 ||
        strncmp(name, "Wind_Glide_Move", 15) == 0 ||
        strncmp(name, "Pl_Parashawl_SqueakEquip", 24) == 0) {
        return AUDIO_VCM_GLIDE_WIND;
    }

    // Player locomotion & horse mount locomotion (excludes NPCs)
    if (strncmp(name, "Mt_", 3) == 0) {
        const char *pl = strstr(name, "_Pl_");
        if (pl) {
            if (strstr(pl, "SurfFast")) return AUDIO_VCM_SURF_FAST;
            if (strstr(pl, "SurfEdge")) return AUDIO_VCM_SURF_EDGE;
            if (strstr(pl, "SurfLand")) return AUDIO_VCM_LAND;
            if (strstr(pl, "SurfJump")) return AUDIO_VCM_NONE;
            if (strstr(pl, "MoveFast")) return AUDIO_VCM_STEP_FAST;
            if (strstr(pl, "MoveNaked")) return AUDIO_VCM_STEP_NAKED;
            if (strstr(pl, "MoveSlow")) return AUDIO_VCM_STEP_SLOW;
            if (strstr(pl, "Land")) return AUDIO_VCM_LAND;
            if (strstr(pl, "Climb") || strstr(pl, "DragSlip")) return AUDIO_VCM_CLIMB_GRAB;
        }
        const char *hrs = strstr(name, "_HrsPl_");
        if (hrs) {
            if (strstr(hrs, "Move") || strstr(hrs, "Land") || strstr(hrs, "Jump")) return AUDIO_VCM_HORSE_STEP;
        }
    }

    return AUDIO_VCM_NONE;
}

int audio_cat_material_from_name(const char *name) {
    if (!name) return AUDIO_MAT_DEFAULT;
    if (strncmp(name, "Fol_Pl_Water", 12) == 0 || strncmp(name, "Fol_Cmn_Water", 13) == 0 ||
        strncmp(name, "Water_Pl_", 9) == 0 || strncmp(name, "WaterLava_Pl_", 13) == 0 ||
        strncmp(name, "Water_Out_", 10) == 0 || strncmp(name, "Pl_WaterTrackBog", 16) == 0 ||
        strncmp(name, "Cmn_Water_In_Move", 17) == 0 || strncmp(name, "Cmn_Water_HarfWater", 19) == 0) {
        return AUDIO_MAT_WATER;
    }
    if (strncmp(name, "Mt_", 3) != 0) return AUDIO_MAT_DEFAULT;
    const char *p = name + 3;
    const char *sep = strchr(p, '_');
    char mat[48];
    size_t len = sep ? (size_t)(sep - p) : strlen(p);
    if (len == 0) return AUDIO_MAT_DEFAULT;
    if (len >= sizeof mat) len = sizeof mat - 1;
    memcpy(mat, p, len);
    mat[len] = '\0';

    static const char *const water_tokens[] = {"Water", "Puddle", "Mud", "Tar", "Bog", "Sludge"};
    static const char *const hard_tokens[] = {"Stone", "Rock", "Metal", "Iron", "Ice", "Bone", "Marble", "Dgn", "Mineral"};
    static const char *const soft_tokens[] = {"Snow", "Sand", "Grass", "Cloth", "Leaf", "Moss", "Straw", "Thatch"};
    if (has_any_token(mat, water_tokens, sizeof water_tokens / sizeof *water_tokens)) return AUDIO_MAT_WATER;
    if (has_any_token(mat, hard_tokens, sizeof hard_tokens / sizeof *hard_tokens)) return AUDIO_MAT_HARD;
    if (has_any_token(mat, soft_tokens, sizeof soft_tokens / sizeof *soft_tokens)) return AUDIO_MAT_SOFT;
    return AUDIO_MAT_MED;
}

int audio_cat_material_from_path(const char *path) {
    if (!path || strncmp(path, "Sound/Resource/Stream/", 22)) return AUDIO_MAT_DEFAULT;
    return audio_cat_material_from_name(path + 22);
}

int audio_cat_vcm_gate(int kind, const char *name, int bow_recent, float near) {
    if (kind == AUDIO_VCM_NONE) return 0;
    if (kind == AUDIO_VCM_EXPLOSION || kind == AUDIO_VCM_SURF_FAST ||
        kind == AUDIO_VCM_SURF_EDGE || kind == AUDIO_VCM_RAIN) {
        return near >= 0.15f ? 1 : 0;
    }
    if (kind == AUDIO_VCM_LAND) {
        return near >= 0.12f ? 1 : 0;
    }
    if (kind == AUDIO_VCM_STEP_FAST || kind == AUDIO_VCM_STEP_SLOW || kind == AUDIO_VCM_STEP_NAKED) {
        return near >= 0.28f ? 1 : 0;
    }
    if (kind == AUDIO_VCM_WATER || kind == AUDIO_VCM_WATER_DEEP) {
        return near >= 0.15f ? 1 : 0;
    }
    if (kind == AUDIO_VCM_UH_GRAB || kind == AUDIO_VCM_UH_HUM || kind == AUDIO_VCM_UH_GLUE ||
        kind == AUDIO_VCM_HORSE_SPUR || kind == AUDIO_VCM_GLIDE_POP || kind == AUDIO_VCM_GLIDE_WIND ||
        kind == AUDIO_VCM_DIVE_WIND) {
        return near >= 0.12f ? 1 : 0;
    }
    if (kind == AUDIO_VCM_HORSE_STEP) {
        return near >= 0.18f ? 1 : 0;
    }
    if (kind == AUDIO_VCM_CLIMB_GRAB) {
        return near >= 0.15f ? 1 : 0;
    }
    if (name && (!strncmp(name, "Hit_Player_", 11) || !strncmp(name, "Weapon_Broken", 13) ||
                 !strncmp(name, "Pl_SpinAttack", 13) || !strncmp(name, "PlayerBeam_", 11))) {
        return 1;
    }
    if (name && (!strncmp(name, "Arrow_Hit_", 10) || !strncmp(name, "ArrowBounceCommon", 17) ||
                 !strncmp(name, "Fol_Obj_Arrow_Land_", 19) || !strncmp(name, "BombArrow_Shoot", 15))) {
        return (bow_recent || near >= RH_NEAR_GAIN) ? 1 : 0;
    }
    return near >= RH_NEAR_GAIN ? 1 : 0;
}

static int all_zero32(const uint8_t *p) {
    for (int i = 0; i < 32; i++)
        if (p[i]) return 0;
    return 1;
}

static uint64_t fnv1a32(const uint8_t *p) {
    uint64_t h = 14695981039346656037ULL;
    for (int i = 0; i < 32; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

// A table seen under several categories keeps music or voice over effects: one sample shared by a voice line and an
// effect bank follows the voice setting.
static void register_coef32(const uint8_t *coef, int cat, int rh, int vcm, int mat, uint32_t crc) {
    int valid_cat = (cat > AUDIO_CAT_UNKNOWN && cat <= AUDIO_CAT_VOICE);
    if ((!valid_cat && rh <= 0 && vcm <= 0 && mat <= 0 && crc == 0) || all_zero32(coef)) return;
    uint64_t h = fnv1a32(coef);
    for (uint32_t step = 0; step < COEF_PROBES; step++) {
        Coef *e = &coefs[((uint32_t)h + step) & (COEF_CAP - 1)];
        uint64_t cur = atomic_load_explicit(&e->hash, memory_order_acquire);
        if (cur == 0 && atomic_compare_exchange_strong_explicit(&e->hash, &cur, h, memory_order_acq_rel,
                                                                memory_order_acquire)) {
            if (rh > 0) atomic_store_explicit(&e->rh, (uint8_t)rh, memory_order_relaxed);
            if (vcm > 0) atomic_store_explicit(&e->vcm, (uint8_t)vcm, memory_order_relaxed);
            if (mat > 0) atomic_store_explicit(&e->mat, (uint8_t)mat, memory_order_relaxed);
            if (crc != 0) atomic_store_explicit(&e->rh_crc, crc, memory_order_relaxed);
            atomic_store_explicit(&e->cat, (uint8_t)(valid_cat ? cat : AUDIO_CAT_UNKNOWN), memory_order_release);
            if (valid_cat) atomic_fetch_add_explicit(&coef_count[cat], 1, memory_order_relaxed);
            return;
        }
        if (cur == h) {
            if (valid_cat && (cat != AUDIO_CAT_SFX || atomic_load_explicit(&e->cat, memory_order_relaxed) == 0)) {
                uint8_t prev = atomic_exchange_explicit(&e->cat, (uint8_t)cat, memory_order_release);
                if (prev == 0) atomic_fetch_add_explicit(&coef_count[cat], 1, memory_order_relaxed);
            }
            if (rh > 0) atomic_store_explicit(&e->rh, (uint8_t)rh, memory_order_release);
            if (vcm > 0) atomic_store_explicit(&e->vcm, (uint8_t)vcm, memory_order_release);
            if (mat > 0) atomic_store_explicit(&e->mat, (uint8_t)mat, memory_order_release);
            if (crc != 0) atomic_store_explicit(&e->rh_crc, crc, memory_order_release);
            return;
        }
    }
}

static const Coef *find_coef_entry(uint64_t extra_addr, uint64_t extra_size) {
    if (!extra_addr || extra_size < 32 || extra_addr >= RT_ADDRESS_LIMIT || !mem_guest_readable(extra_addr, 32))
        return NULL;
    const uint8_t *p = (const uint8_t *)(uintptr_t)extra_addr;
    if (all_zero32(p)) return NULL;
    uint64_t h = fnv1a32(p);
    for (uint32_t step = 0; step < COEF_PROBES; step++) {
        Coef *e = &coefs[((uint32_t)h + step) & (COEF_CAP - 1)];
        uint64_t cur = atomic_load_explicit(&e->hash, memory_order_acquire);
        if (cur == h) return e;
        if (cur == 0) break;
    }
    return NULL;
}

int audio_cat_lookup_coef(uint64_t extra_addr, uint64_t extra_size) {
    const Coef *e = find_coef_entry(extra_addr, extra_size);
    return e ? atomic_load_explicit(&e->cat, memory_order_acquire) : AUDIO_CAT_UNKNOWN;
}

// BWAV: "BWAV", channel count at 0x0E, then 0x4C-byte channel infos from 0x10: codec u16 (1 = DSP-ADPCM) and the 16
// ADPCM coefficients at +0x10.
static void scan_bwav_ex(const void *data, uint64_t size, int cat, int rh, int vcm, int mat, uint32_t crc) {
    if (!data || size < 0x40) return;
    if (cat <= AUDIO_CAT_UNKNOWN && rh <= 0 && vcm <= 0 && mat <= 0 && crc == 0) return;
    const uint8_t *b = data;
    uint32_t magic;
    uint16_t nch;
    memcpy(&magic, b, 4);
    memcpy(&nch, b + 0x0E, 2);
    if (magic != 0x56415742u || nch == 0 || nch > 16) return;
    for (uint16_t ch = 0; ch < nch; ch++) {
        uint64_t at = 0x10ull + ch * 0x4Cull;
        if (at + 0x30 > size) break;
        uint16_t codec;
        memcpy(&codec, b + at, 2);
        if (codec == 1) register_coef32(b + at + 0x10, cat, rh, vcm, mat, crc);
    }
}

void audio_cat_scan_bwav(const void *data, uint64_t size, int cat) {
    if (cat <= AUDIO_CAT_UNKNOWN) return;
    scan_bwav_ex(data, size, cat, 0, 0, 0, 0);
}

void audio_cat_scan_bwav_rh(const void *data, uint64_t size, int cat, int rh) {
    audio_cat_scan_bwav_vcm(data, size, cat, rh, 0, 0);
}

void audio_cat_scan_bwav_ex(const void *data, uint64_t size, int cat, int rh, int vcm) {
    audio_cat_scan_bwav_vcm(data, size, cat, rh, vcm, 0);
}

void audio_cat_scan_bwav_vcm(const void *data, uint64_t size, int cat, int rh, int vcm, int mat) {
    if (cat <= AUDIO_CAT_UNKNOWN && rh <= 0 && vcm <= 0 && mat <= 0) return;
    uint32_t crc = 0;
    if ((rh > 0 || vcm > 0) && data && size >= 0x40) {
        uint32_t magic = 0;
        memcpy(&magic, data, 4);
        if (magic == 0x56415742u) memcpy(&crc, (const uint8_t *)data + 0x08, 4);
    }
    scan_bwav_ex(data, size, cat, rh, vcm, mat, crc);
}

int audio_cat_vcm_from_path(const char *path) {
    if (!path || strncmp(path, "Sound/Resource/Stream/", 22)) return AUDIO_VCM_NONE;
    const char *name = path + 22;
    char stem[192];
    size_t len = strlen(name);
    if (len > 5 && strcasecmp(name + len - 5, ".bwav") == 0) len -= 5;
    if (len == 0 || len >= sizeof stem) return AUDIO_VCM_NONE;
    memcpy(stem, name, len);
    stem[len] = '\0';
    int vcm = audio_cat_vcm_kind_from_name(stem);
    if (vcm != AUDIO_VCM_NONE) {
        /* TEMP_RH_VCM_DBG: remove before final build/commit */
        static _Atomic int dbg_stream_logged;
        if (atomic_fetch_add_explicit(&dbg_stream_logged, 1, memory_order_relaxed) < 24) {
            rt_log("[rh vcm dbg] cat stream '%s' -> vcm=%d", stem, vcm);
        }
    }
    return vcm;
}

int audio_cat_rh_from_path(const char *path) {
    static const char *const device_prefixes[] = {
        "PuruaPad_Open_", "PuruaPad_Close_", "PuruaPad_AppOpenDemoWindow_", "PuruaPad_SubWIndowOpen",
        "PuruaPad_MapMarker", "PuruaPad_Map_", "PuruaPad_MapZoom", "PuruaPad_MapChange",
        "PuruaPad_PuruaSensorOn_", "PuruaPad_CameraPointer_", "PuruaPad_AppPictureBook_",
        "PuruaPad_FootPrintMode_", "PuruaPad_Instanttips_", "Map_Stamp",
        "Sys_Camera_", "Sys_Map_PointerActive", "Sys_Map_SensorOnEvent", "Sys_Item_PuruaSensor",
        "Sys_WarpMarker_", "DmF_SY_MapOpen_Pad_",
    };
    if (!path || strncmp(path, "Sound/Resource/Stream/", 22)) return 0;
    const char *name = path + 22;
    for (size_t i = 0; i < sizeof device_prefixes / sizeof *device_prefixes; i++) {
        size_t len = strlen(device_prefixes[i]);
        if (!strncmp(name, device_prefixes[i], len)) return RENHDRUM_SND_DEVICE;
    }
    return 0;
}

// Every sound bank and stream of the game is under Sound/Resource/ (Sound/Resource/*.bars.zs, Sound/Resource/Stream/
// *.bwav); everything else is not audio. Creature and player vocal banks (Bokoblin_Voice0, Player_Voice, *_Vo_*)
// count as voices, as do the NV_* character voice lines.
int audio_cat_from_path(const char *path) {
    if (!path || strncmp(path, "Sound/Resource/", 15)) return AUDIO_CAT_UNKNOWN;
    const char *name = strrchr(path, '/') + 1;
    if (!strncasecmp(name, "nv_", 3) || !strncasecmp(name, "vo_", 3)) return AUDIO_CAT_VOICE;
    if (ci_str_has(name, "bgm_")) return AUDIO_CAT_MUSIC;
    if (ci_str_has(name, "_voice") || ci_str_has(name, "voice_") || ci_str_has(name, "_vo_") ||
        ci_str_has(name, "shoutvoice") || ci_str_has(name, "shoutmsg"))
        return AUDIO_CAT_VOICE;
    return AUDIO_CAT_SFX;
}

static void tag_range_ex(uint64_t addr, uint64_t size, int cat, int rh, int vcm, int mat, uint32_t rh_crc) {
    int valid_cat = (cat > AUDIO_CAT_UNKNOWN && cat <= AUDIO_CAT_VOICE);
    if (!addr || !size || (!valid_cat && rh <= 0 && vcm <= 0 && mat <= 0 && rh_crc == 0)) return;
    plat_mutex_lock(&range_lock);
    // A stream refills the same buffers: the same range read again only changes its category.
    uint32_t depth = range_head < 64 ? range_head : 64;
    for (uint32_t k = 0; k < depth; k++) {
        Range *r = &ranges[(range_head - 1 - k) & (RANGE_CAP - 1)];
        if (r->start == addr && r->end == addr + size && (!valid_cat || r->cat != AUDIO_CAT_UNKNOWN)) {
            if (valid_cat) r->cat = (uint8_t)cat;
            if (rh > 0) r->rh = (uint8_t)rh;
            if (vcm > 0) r->vcm = (uint8_t)vcm;
            if (mat > 0) r->mat = (uint8_t)mat;
            if (rh_crc != 0) r->rh_crc = rh_crc;
            plat_mutex_unlock(&range_lock);
            return;
        }
    }
    Range *r = &ranges[range_head & (RANGE_CAP - 1)];
    r->start = addr;
    r->end = addr + size;
    r->cat = (uint8_t)(valid_cat ? cat : AUDIO_CAT_UNKNOWN);
    r->rh = (uint8_t)(rh > 0 ? rh : 0);
    r->vcm = (uint8_t)(vcm > 0 ? vcm : 0);
    r->mat = (uint8_t)(mat > 0 ? mat : 0);
    r->rh_crc = rh_crc;
    range_head++;
    plat_mutex_unlock(&range_lock);
    atomic_fetch_add_explicit(&range_count, 1, memory_order_relaxed);
}

void audio_cat_tag_range(uint64_t addr, uint64_t size, int cat) {
    if (cat <= AUDIO_CAT_UNKNOWN || cat > AUDIO_CAT_VOICE) return;
    tag_range_ex(addr, size, cat, 0, 0, 0, 0);
}

void audio_cat_tag_range_rh(uint64_t addr, uint64_t size, int cat, int rh) {
    audio_cat_tag_range_vcm(addr, size, cat, rh, 0, 0);
}

void audio_cat_tag_range_ex(uint64_t addr, uint64_t size, int cat, int rh, int vcm) {
    audio_cat_tag_range_vcm(addr, size, cat, rh, vcm, 0);
}

void audio_cat_tag_range_vcm(uint64_t addr, uint64_t size, int cat, int rh, int vcm, int mat) {
    if ((cat <= AUDIO_CAT_UNKNOWN || cat > AUDIO_CAT_VOICE) && rh <= 0 && vcm <= 0 && mat <= 0) return;
    tag_range_ex(addr, size, cat, rh, vcm, mat, 0);
}

// The newest range holding addr; newer loads into reused memory win over older ones.
int audio_cat_lookup(uint64_t addr) {
    if (!addr) return AUDIO_CAT_UNKNOWN;
    int cat = AUDIO_CAT_UNKNOWN;
    plat_mutex_lock_shared(&range_lock);
    uint32_t n = range_head < RANGE_CAP ? range_head : RANGE_CAP;
    for (uint32_t k = 0; k < n; k++) {
        const Range *r = &ranges[(range_head - 1 - k) & (RANGE_CAP - 1)];
        if (r->cat && addr >= r->start && addr < r->end) {
            cat = r->cat;
            break;
        }
    }
    plat_mutex_unlock_shared(&range_lock);
    return cat;
}

int audio_cat_lookup_rh(uint64_t extra_addr, uint64_t extra_size, uint64_t addr, uint32_t *crc_out) {
    if (crc_out) *crc_out = 0;
    const Coef *e = find_coef_entry(extra_addr, extra_size);
    if (e) {
        if (crc_out) *crc_out = atomic_load_explicit(&e->rh_crc, memory_order_acquire);
        return (int)atomic_load_explicit(&e->rh, memory_order_acquire);
    }
    if (!addr) return 0;
    int rh = 0;
    plat_mutex_lock_shared(&range_lock);
    uint32_t n = range_head < RANGE_CAP ? range_head : RANGE_CAP;
    for (uint32_t k = 0; k < n; k++) {
        const Range *r = &ranges[(range_head - 1 - k) & (RANGE_CAP - 1)];
        if ((r->rh || r->rh_crc) && addr >= r->start && addr < r->end) {
            rh = r->rh;
            if (crc_out) *crc_out = r->rh_crc;
            break;
        }
    }
    plat_mutex_unlock_shared(&range_lock);
    return rh;
}

int audio_cat_lookup_vcm_ex(uint64_t extra_addr, uint64_t extra_size, uint64_t addr, int *mat_out) {
    if (mat_out) *mat_out = AUDIO_MAT_DEFAULT;
    const Coef *e = find_coef_entry(extra_addr, extra_size);
    if (e) {
        int v = (int)atomic_load_explicit(&e->vcm, memory_order_acquire);
        if (v != AUDIO_VCM_NONE) {
            if (mat_out) *mat_out = (int)atomic_load_explicit(&e->mat, memory_order_acquire);
            return v;
        }
    }
    if (!addr) return AUDIO_VCM_NONE;
    int vcm = AUDIO_VCM_NONE;
    plat_mutex_lock_shared(&range_lock);
    uint32_t n = range_head < RANGE_CAP ? range_head : RANGE_CAP;
    for (uint32_t k = 0; k < n; k++) {
        const Range *r = &ranges[(range_head - 1 - k) & (RANGE_CAP - 1)];
        if (r->vcm && addr >= r->start && addr < r->end) {
            vcm = r->vcm;
            if (mat_out) *mat_out = r->mat;
            break;
        }
    }
    plat_mutex_unlock_shared(&range_lock);
    return vcm;
}

int audio_cat_lookup_vcm(uint64_t extra_addr, uint64_t extra_size, uint64_t addr) {
    return audio_cat_lookup_vcm_ex(extra_addr, extra_size, addr, NULL);
}

static int bars_amta_name(const uint8_t *base, uint64_t size, uint32_t amta_off, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return 0;
    out[0] = '\0';
    if (!base || (uint64_t)amta_off + 0x28ull > size) return 0;
    const uint8_t *a = base + amta_off;
    if (memcmp(a, "AMTA", 4) != 0) return 0;
    uint16_t ver = 0;
    uint32_t amta_sz = 0, rel = 0;
    memcpy(&ver, a + 6, 2);
    memcpy(&amta_sz, a + 8, 4);
    if (ver < 0x0500u || amta_sz < 0x28u || (uint64_t)amta_off + amta_sz > size) return 0;
    memcpy(&rel, a + 0x24, 4);
    uint64_t pos = 0x24ull + (uint64_t)rel;
    if (pos >= amta_sz) return 0;
    size_t n = 0;
    while (pos < amta_sz) {
        uint8_t ch = a[pos++];
        if (ch == 0) {
            if (n == 0) return 0;
            out[n] = '\0';
            return (int)n;
        }
        if (ch < 0x20u || ch > 0x7eu || n + 1 >= out_cap) break;
        out[n++] = (char)ch;
    }
    out[0] = '\0';
    return 0;
}

// BARS: "BARS", entry count at 0x0C, then count CRC32 name hashes and count (AMTA offset, BWAV offset) pairs. The AMTA
// block holds the entry's name; music and voice names inside an effects bank (a boss bank with its BGM) get their own
// category. ADPCM entries register their coefficients; other entries tag their bytes.
void audio_cat_scan_bars(uint64_t dst, uint64_t size, int fallback_cat) {
    if (!dst || size < 16) return;
    int cat_on = audio_cat_active();
    int rh_on = audio_cat_rh_on();
    if (!cat_on && !rh_on) return;
    atomic_fetch_add_explicit(&bars_count, 1, memory_order_relaxed);
    if (cat_on && fallback_cat != AUDIO_CAT_UNKNOWN) audio_cat_tag_range(dst, size, fallback_cat);
    const uint8_t *base = (const uint8_t *)(uintptr_t)dst;
    if (memcmp(base, "BARS", 4) != 0) return;
    uint32_t count;
    memcpy(&count, base + 0x0C, 4);
    if (count > 16384 || 0x10ull + (uint64_t)count * 12ull > size) return;
#ifdef _WIN32
    if (rh_on) rh_sound_table_add_bars(base, (size_t)size);
#endif
    const uint8_t *pairs = base + 0x10 + (uint64_t)count * 4;
    for (uint32_t k = 0; k < count; k++) {
        uint32_t amta_off, bwav_off;
        memcpy(&amta_off, pairs + k * 8ull, 4);
        memcpy(&bwav_off, pairs + k * 8ull + 4, 4);
        if (bwav_off >= size) continue;
        int cat = AUDIO_CAT_UNKNOWN;
        if (cat_on) {
            cat = fallback_cat != AUDIO_CAT_UNKNOWN ? fallback_cat : AUDIO_CAT_SFX;
            if (amta_off < size) {
                uint64_t limit = size - amta_off < 512 ? size - amta_off : 512;
                const char *a = (const char *)(base + amta_off);
                for (uint64_t s = 0; s + 4 <= limit; s++) {
                    if (!memcmp(a + s, "BGM_", 4)) { cat = AUDIO_CAT_MUSIC; break; }
                    if (!memcmp(a + s, "Vo_", 3) || !memcmp(a + s, "NV_", 3)) { cat = AUDIO_CAT_VOICE; break; }
                    if (s + 5 <= limit && !memcmp(a + s, "Voice", 5)) { cat = AUDIO_CAT_VOICE; break; }
                }
            }
        }
        const uint8_t *w = base + bwav_off;
        uint32_t magic = 0;
        uint16_t codec = 0;
        if (bwav_off + 0x40 <= size) {
            memcpy(&magic, w, 4);
            memcpy(&codec, w + 0x10, 2);
        }
        int rh = 0, vcm = AUDIO_VCM_NONE, mat = AUDIO_MAT_DEFAULT;
        uint32_t rh_crc = 0;
        int valid_bwav = (magic == 0x56415742u);
        if (rh_on) {
            char amta_name[192];
            if (bars_amta_name(base, size, amta_off, amta_name, sizeof amta_name) > 0) {
                vcm = audio_cat_vcm_kind_from_name(amta_name);
                if (vcm != AUDIO_VCM_NONE) mat = audio_cat_material_from_name(amta_name);
            }
        }
#ifdef _WIN32
        if (rh_on && valid_bwav) {
            memcpy(&rh_crc, w + 0x08, 4);
            rh = rh_sound_classify(w, (size_t)(size - bwav_off));
        }
#endif
        if (valid_bwav) scan_bwav_ex(w, size - bwav_off, cat, rh, rh_on ? vcm : 0, rh_on ? mat : 0, rh_crc);
        int need_cat_range = cat_on && cat != fallback_cat;
        int need_rh_range = rh_on && (rh != 0 || rh_crc != 0 || vcm != 0);
        if ((!need_cat_range && !need_rh_range) || (valid_bwav && codec == 1)) continue;
        // The entry ends where the next BWAV starts: one pass over the offsets, only for the few entries tagged here.
        uint64_t next = size;
        for (uint32_t j = 0; j < count; j++) {
            uint32_t o;
            memcpy(&o, pairs + j * 8ull + 4, 4);
            if (o > bwav_off && o < next) next = o;
        }
        tag_range_ex(dst + bwav_off, next - bwav_off, need_cat_range ? cat : AUDIO_CAT_UNKNOWN,
                     rh_on ? rh : 0, rh_on ? vcm : 0, rh_on ? mat : 0, rh_on ? rh_crc : 0);
    }
}

int audio_cat_scan_bars_vcm(const void *data, uint64_t size) {
    if (!data || size < 16) return 0;
    const uint8_t *base = (const uint8_t *)data;
    if (memcmp(base, "BARS", 4) != 0) return 0;
    uint32_t count = 0;
    memcpy(&count, base + 0x0C, 4);
    if (count > 16384 || 0x10ull + (uint64_t)count * 12ull > size) return 0;
    const uint8_t *pairs = base + 0x10 + (uint64_t)count * 4;
    int registered = 0;
    for (uint32_t k = 0; k < count; k++) {
        uint32_t amta_off = 0, bwav_off = 0;
        memcpy(&amta_off, pairs + k * 8ull, 4);
        memcpy(&bwav_off, pairs + k * 8ull + 4, 4);
        if ((uint64_t)bwav_off + 0x40ull > size) continue;
        char amta_name[192];
        if (bars_amta_name(base, size, amta_off, amta_name, sizeof amta_name) <= 0) continue;
        int vcm = audio_cat_vcm_kind_from_name(amta_name);
        if (vcm == AUDIO_VCM_NONE) continue;
        int mat = audio_cat_material_from_name(amta_name);
        const uint8_t *w = base + bwav_off;
        uint32_t magic = 0, crc = 0;
        memcpy(&magic, w, 4);
        if (magic != 0x56415742u) continue;
        memcpy(&crc, w + 0x08, 4);
        scan_bwav_ex(w, size - bwav_off, AUDIO_CAT_UNKNOWN, 0, vcm, mat, crc);
        registered++;
    }
    return registered;
}

// The PCM out of one Opus packet takes the packet's category, else the decoder's last one, else effects. Consecutive
// packets of one decoder fill one buffer, so the output grows the newest matching range instead of adding one each.
void audio_cat_on_opus_decode(uint64_t decoder_guest, uint64_t in_addr, uint64_t out_addr, uint64_t out_size) {
    if (!out_addr || !out_size) return;
    int cat = audio_cat_lookup(in_addr);
    plat_mutex_lock(&decoder_lock);
    int slot = -1;
    for (int i = 0; i < 64 && decoder_guest; i++)
        if (decoders[i].guest == decoder_guest) slot = i;
    if (cat == AUDIO_CAT_UNKNOWN && slot >= 0) cat = decoders[slot].cat;
    if (cat == AUDIO_CAT_UNKNOWN) cat = AUDIO_CAT_SFX;
    if (decoder_guest) {
        if (slot < 0) {
            slot = (int)(decoder_next++ & 63);
            decoders[slot].guest = decoder_guest;
        }
        decoders[slot].cat = (uint8_t)cat;
    }
    plat_mutex_unlock(&decoder_lock);

    plat_mutex_lock(&range_lock);
    uint32_t depth = range_head < 32 ? range_head : 32;
    for (uint32_t k = 0; k < depth; k++) {
        Range *r = &ranges[(range_head - 1 - k) & (RANGE_CAP - 1)];
        if (r->cat != (uint8_t)cat) continue;
        uint64_t lo = r->start > 65536 ? r->start - 65536 : 0, hi = r->end + 65536;
        if (out_addr >= lo && out_addr + out_size <= hi) {
            if (out_addr < r->start) r->start = out_addr;
            if (out_addr + out_size > r->end) r->end = out_addr + out_size;
            plat_mutex_unlock(&range_lock);
            return;
        }
    }
    plat_mutex_unlock(&range_lock);
    audio_cat_tag_range(out_addr, out_size, cat);
}

void audio_cat_log_tables(void) {
    rt_log("audio: categories known: coefficient tables music %llu, sfx %llu, voice %llu; address ranges %llu "
           "(ring %d); BARS banks scanned %llu",
           (unsigned long long)atomic_load(&coef_count[AUDIO_CAT_MUSIC]),
           (unsigned long long)atomic_load(&coef_count[AUDIO_CAT_SFX]),
           (unsigned long long)atomic_load(&coef_count[AUDIO_CAT_VOICE]), (unsigned long long)atomic_load(&range_count),
           RANGE_CAP, (unsigned long long)atomic_load(&bars_count));
}
