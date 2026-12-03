// Sound categories for the music / effects / voice volume settings (audio_cat.c).
#ifndef TOTK_AUDIO_CAT_H
#define TOTK_AUDIO_CAT_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum {
    AUDIO_CAT_UNKNOWN = 0,
    AUDIO_CAT_MUSIC   = 1,
    AUDIO_CAT_SFX     = 2,
    AUDIO_CAT_VOICE   = 3,
};

enum {
    AUDIO_VCM_NONE      = 0,
    AUDIO_VCM_EXPLOSION = 1,
    AUDIO_VCM_SWING     = 2,
    AUDIO_VCM_HIT       = 3,
    AUDIO_VCM_GUARD     = 4,
    AUDIO_VCM_BREAK     = 5,
    AUDIO_VCM_HIT_LIGHT = 6,
    AUDIO_VCM_SURF_FAST = 7,   // Mt_<Mat>_Pl_SurfFast_*
    AUDIO_VCM_SURF_EDGE = 8,   // Mt_<Mat>_Pl_SurfEdge_*
    AUDIO_VCM_STEP_FAST = 9,   // Mt_<Mat>_Pl_MoveFast_*
    AUDIO_VCM_STEP_SLOW = 10,  // Mt_<Mat>_Pl_MoveSlow_*
    AUDIO_VCM_LAND      = 11,  // Mt_<Mat>_Pl_Land* / SurfLand*
    AUDIO_VCM_RAIN      = 12,  // Env_Rain_Near*
    AUDIO_VCM_WATER      = 13,  // Fol_Pl_WaterIn_* / shallow WaterMove* wading
    AUDIO_VCM_STEP_NAKED = 14,  // Mt_<Mat>_Pl_MoveNaked_* (bare-foot footsteps)
    AUDIO_VCM_WATER_DEEP = 15,  // Fol_Pl_WaterIn_Deep* / WaterMove_Knee_* / WaterMove_Bog_*
    AUDIO_VCM_UH_GRAB    = 16,  // UltraHand_Start / Shot / Hit / End / Obj_Off / ScraBuild_Start / Cancel
    AUDIO_VCM_UH_HUM     = 17,  // UltraHand_Grab_lp / Base_lp / ScraBuild_*_lp
    AUDIO_VCM_UH_GLUE    = 18,  // UltraHand_Cling / Bond_Start / Bond_End / Before_Remove / ScraBuild_Cling
    AUDIO_VCM_HORSE_STEP = 19,  // Mt_<Mat>_HrsPl_Move* / Land* / Jump*
    AUDIO_VCM_HORSE_SPUR = 20,  // Pl_HorseSpurs* / Pl_HorseWldSpurs* / Horse_SpursWeak*
    AUDIO_VCM_GLIDE_POP  = 21,  // Pl_Parashawl_Equip* / UnEquip* / FlapFast*
    AUDIO_VCM_GLIDE_WIND = 22,  // Wind_Glide_Base* / Wind_Glide_Move* / Pl_Parashawl_SqueakEquip*
    AUDIO_VCM_CLIMB_GRAB = 23,  // Mt_<Mat>_Pl_Climb* / Mt_<Mat>_Pl_DragSlip*
    AUDIO_VCM_DIVE_WIND  = 24,  // Wind_Glide_BaseDiveAttack* / Pl_FallFlap_Fast*
};

enum {
    AUDIO_MAT_DEFAULT = 0,
    AUDIO_MAT_SOFT    = 1,     // Snow, Sand, Grass, Cloth, Leaf, Moss, Straw, Thatch
    AUDIO_MAT_MED     = 2,     // Soil, Wood, Dirt, Gravel
    AUDIO_MAT_HARD    = 3,     // Stone, Rock, Metal, Iron, Ice, Bone, Marble, Dgn, Mineral
    AUDIO_MAT_WATER   = 4,     // Water, Puddle, Shallow, Mud, Tar, Bog, Sludge
};

int audio_cat_vcm_kind_from_name(const char *name);
int audio_cat_material_from_name(const char *name);
int audio_cat_material_from_path(const char *path);
int audio_cat_vcm_gate(int kind, const char *name, int bow_recent, float near);

int audio_cat_active(void);                    // one of volume_music / volume_sfx / volume_voice is below 100
int audio_cat_rh_on(void);                     // RenHDrum sound table ready and TOTK_HD_RUMBLE enabled
int audio_cat_from_path(const char *path);     // a RomFS-relative path; UNKNOWN outside Sound/Resource/
int audio_cat_rh_from_path(const char *path);  // RenHDrum class for streamed Sound/Resource/Stream/*.bwav paths
int audio_cat_vcm_from_path(const char *path); // AUDIO_VCM_* kind for streamed Sound/Resource/Stream/*.bwav paths
void audio_cat_tag_range(uint64_t addr, uint64_t size, int cat);
void audio_cat_tag_range_rh(uint64_t addr, uint64_t size, int cat, int rh);
void audio_cat_tag_range_ex(uint64_t addr, uint64_t size, int cat, int rh, int vcm);
void audio_cat_tag_range_vcm(uint64_t addr, uint64_t size, int cat, int rh, int vcm, int mat);
void audio_cat_scan_bars(uint64_t dst, uint64_t size, int fallback_cat);
int audio_cat_scan_bars_vcm(const void *data, uint64_t size);
void audio_cat_scan_bwav(const void *data, uint64_t size, int cat);
void audio_cat_scan_bwav_rh(const void *data, uint64_t size, int cat, int rh);
void audio_cat_scan_bwav_ex(const void *data, uint64_t size, int cat, int rh, int vcm);
void audio_cat_scan_bwav_vcm(const void *data, uint64_t size, int cat, int rh, int vcm, int mat);
void audio_cat_on_opus_decode(uint64_t decoder_guest, uint64_t in_addr, uint64_t out_addr, uint64_t out_size);
int audio_cat_lookup(uint64_t addr);
int audio_cat_lookup_coef(uint64_t extra_addr, uint64_t extra_size);
int audio_cat_lookup_rh(uint64_t extra_addr, uint64_t extra_size, uint64_t addr, uint32_t *crc_out);
int audio_cat_lookup_vcm(uint64_t extra_addr, uint64_t extra_size, uint64_t addr);
int audio_cat_lookup_vcm_ex(uint64_t extra_addr, uint64_t extra_size, uint64_t addr, int *mat_out);
int rh_pad_gate(int cls, int is_bow_name, int bow_recent, int is_player_hit, float near);
void audio_cat_log_tables(void);

#ifdef __cplusplus
}
#endif
#endif
