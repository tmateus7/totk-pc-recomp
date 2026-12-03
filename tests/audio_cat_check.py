"""Check RenHDrum sound-class lookup in audio_cat.c using a synthetic 2-entry BARS archive.

Usage: python tests/audio_cat_check.py --cc <clang.exe>
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "host.h"
#include "platform/platform.h"
#undef RT_ADDRESS_LIMIT
#define RT_ADDRESS_LIMIT (~0ull)
#include "audio_cat.h"

static int stub_hd_rumble = 1;
static double stub_vol_music = 100.0, stub_vol_sfx = 100.0, stub_vol_voice = 100.0;
static unsigned stub_cfg_ver = 1;

unsigned cfg_version(void) { return stub_cfg_ver; }
int cfg_bool(const char *k) {
    if (!strcmp(k, "TOTK_HD_RUMBLE")) return stub_hd_rumble;
    return 0;
}
double cfg_double(const char *k) {
    if (!strcmp(k, "TOTK_VOLUME_MUSIC")) return stub_vol_music;
    if (!strcmp(k, "TOTK_VOLUME_SFX")) return stub_vol_sfx;
    if (!strcmp(k, "TOTK_VOLUME_VOICE")) return stub_vol_voice;
    return 100.0;
}
int mem_guest_readable(uint64_t a, uint64_t n) { (void)a; (void)n; return 1; }
void plat_mutex_lock(PlatMutex *m) { (void)m; }
void plat_mutex_unlock(PlatMutex *m) { (void)m; }
void plat_mutex_lock_shared(PlatMutex *m) { (void)m; }
void plat_mutex_unlock_shared(PlatMutex *m) { (void)m; }
void rt_log(const char *fmt, ...) { (void)fmt; }

#ifdef _WIN32
static int add_bars_calls, rules_calls;
static const uint8_t *last_bars;
static size_t last_bars_len;

int rh_sound_table_add_bars(const uint8_t *bytes, size_t len) {
    if (len < 16) return -3;
    add_bars_calls++;
    last_bars = bytes;
    last_bars_len = len;
    return 2;
}
int rh_sound_table_rules(const char *rules) {
    (void)rules;
    rules_calls++;
    return 0;
}
int rh_sound_classify(const uint8_t *wave_head, size_t len) {
    if (!wave_head || len < 16) return 0;
    uint32_t crc = 0;
    memcpy(&crc, wave_head + 0x08, 4);
    if (crc == 0x11223344u) return 2;   // RENHDRUM_SND_WEAPON
    if (crc == 0x55667788u) return 4;   // RENHDRUM_SND_PICKUP
    return 0;
}
#endif

#include "audio_cat.c"

static void write_u16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void write_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

int main(void) {
    // Build a minimal 3-entry BARS archive:
    // Header: 0x10 bytes ("BARS", count=3 at 0x0C)
    // CRCs:   3 * 4 = 12 bytes (at 0x10)
    // Pairs:  3 * 8 = 24 bytes (at 0x1C) -> data starts at 0x34
    // AMTA0 (at 0x34): "AMTAWpn_Sword"
    // BWAV0 (at 0x54): ADPCM (codec=1), CRC=0x11223344, 32-byte coefs at +0x20
    // AMTA1 (at 0x280, > 512 bytes past AMTA0): "AMTABGM_Test"
    // BWAV1 (at 0x2A0): PCM (codec=0), CRC=0x55667788
    // AMTA2 (at 0x340): "AMTAEnv_Wind"
    // BWAV2 (at 0x360): PCM (codec=0), CRC=0x99AABBCC (class 0, CRC still preserved)
    uint8_t bars[0x420];
    memset(bars, 0, sizeof bars);
    memcpy(bars + 0x00, "BARS", 4);
    write_u32(bars + 0x0C, 3);
    write_u32(bars + 0x10, 0x11223344u);
    write_u32(bars + 0x14, 0x55667788u);
    write_u32(bars + 0x18, 0x99AABBCu);

    const uint32_t amta0 = 0x34, bwav0 = 0x54, amta1 = 0x280, bwav1 = 0x2A0, amta2 = 0x340, bwav2 = 0x360;
    write_u32(bars + 0x1C, amta0); write_u32(bars + 0x20, bwav0);
    write_u32(bars + 0x24, amta1); write_u32(bars + 0x28, bwav1);
    write_u32(bars + 0x2C, amta2); write_u32(bars + 0x30, bwav2);

    memcpy(bars + amta0, "AMTAWpn_Sword", 13);
    memcpy(bars + bwav0, "BWAV", 4);
    write_u32(bars + bwav0 + 0x08, 0x11223344u);
    write_u16(bars + bwav0 + 0x0E, 1);
    write_u16(bars + bwav0 + 0x10, 1);   // DSP-ADPCM
    uint8_t adpcm_coef[32];
    for (int i = 0; i < 32; i++) adpcm_coef[i] = (uint8_t)(i + 1);
    memcpy(bars + bwav0 + 0x20, adpcm_coef, 32);

    memcpy(bars + amta1, "AMTABGM_Test", 12);
    memcpy(bars + bwav1, "BWAV", 4);
    write_u32(bars + bwav1 + 0x08, 0x55667788u);
    write_u16(bars + bwav1 + 0x0E, 1);
    write_u16(bars + bwav1 + 0x10, 0);   // PCM

    memcpy(bars + amta2, "AMTAEnv_Wind", 12);
    memcpy(bars + bwav2, "BWAV", 4);
    write_u32(bars + bwav2 + 0x08, 0x99AABBCu);
    write_u16(bars + bwav2 + 0x0E, 1);
    write_u16(bars + bwav2 + 0x10, 0);   // PCM (class 0)

#ifdef _WIN32
    assert(audio_cat_active() == 0);
    assert(audio_cat_rh_on() == 1);
    assert(rules_calls == 1);

    audio_cat_scan_bars((uintptr_t)bars, sizeof bars, AUDIO_CAT_UNKNOWN);
    assert(add_bars_calls == 1);
    assert(last_bars == bars && last_bars_len == sizeof bars);

    uint32_t crc = 0;
    assert(audio_cat_lookup_rh((uintptr_t)adpcm_coef, 32, 0, &crc) == 2);
    assert(crc == 0x11223344u);

    crc = 0;
    assert(audio_cat_lookup_rh(0, 0, (uintptr_t)(bars + bwav1 + 0x20), &crc) == 4);
    assert(crc == 0x55667788u);

    // Class-0 PCM sound still returns its BWAV CRC (needed for Zonai shield signals)
    crc = 0;
    assert(audio_cat_lookup_rh(0, 0, (uintptr_t)(bars + bwav2 + 0x20), &crc) == 0);
    assert(crc == 0x99AABBCu);

    // Three volume sliders remain off / untouched when audio_cat_active() == 0
    assert(audio_cat_lookup_coef((uintptr_t)adpcm_coef, 32) == AUDIO_CAT_UNKNOWN);
    assert(audio_cat_lookup((uintptr_t)(bars + bwav1 + 0x20)) == AUDIO_CAT_UNKNOWN);

    // When volume slider < 100, cat classifies normally without breaking rh
    stub_vol_sfx = 50.0;
    stub_cfg_ver++;
    assert(audio_cat_active() == 1);
    audio_cat_scan_bars((uintptr_t)bars, sizeof bars, AUDIO_CAT_SFX);
    assert(audio_cat_lookup_coef((uintptr_t)adpcm_coef, 32) == AUDIO_CAT_SFX);
    assert(audio_cat_lookup((uintptr_t)(bars + bwav1 + 0x20)) == AUDIO_CAT_MUSIC);
    assert(audio_cat_lookup_rh((uintptr_t)adpcm_coef, 32, 0, &crc) == 2);
    assert(audio_cat_lookup_rh(0, 0, (uintptr_t)(bars + bwav1 + 0x20), &crc) == 4);
#endif

    // rh_pad_gate: Link sound filtering for WEAPON (2) and HIT (3)
    assert(rh_pad_gate(2, 1, 1, 0, 0.10f) == 2);   // Bow_ / *Arrow_ with bow_recent=1 passes even if low gain
    assert(rh_pad_gate(2, 1, 0, 0, 0.90f) == 0);   // Bow_ / *Arrow_ with bow_recent=0 blocked even if near
    assert(rh_pad_gate(2, 0, 0, 0, 0.35f) == 2);   // WEAPON near >= 0.35 passes
    assert(rh_pad_gate(2, 0, 0, 0, 0.34f) == 0);   // WEAPON far < 0.35 blocked
    assert(rh_pad_gate(3, 0, 0, 0, 0.50f) == 3);   // HIT near >= 0.35 passes
    assert(rh_pad_gate(3, 0, 0, 0, 0.20f) == 0);   // HIT far < 0.35 blocked
    assert(rh_pad_gate(3, 0, 0, 1, 0.05f) == 3);   // Hit_Player_ far still passes
    for (int cls = 0; cls <= 6; cls++) {
        if (cls == 2 || cls == 3) continue;
        assert(rh_pad_gate(cls, 0, 0, 0, 0.01f) == cls); // NONE / DEVICE / PICKUP / UI / ALERT unaffected
    }

    // Combat & explosion VCM classification + gating (Stage 2B)
    assert(audio_cat_vcm_kind_from_name("SpObj_TimerBomb_Explode") == AUDIO_VCM_EXPLOSION);
    assert(audio_cat_vcm_kind_from_name("TimerBarrelBomb_Explosion") == AUDIO_VCM_EXPLOSION);
    assert(audio_cat_vcm_kind_from_name("PhysicsKinematicsCollision_Bomb") == AUDIO_VCM_EXPLOSION);
    assert(audio_cat_vcm_kind_from_name("SE_ENEMY_DEAD_BOMB") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("SE_ENEMY_DEAD_BOMB_L") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("BombArrow_Explode") == AUDIO_VCM_EXPLOSION);
    assert(audio_cat_vcm_kind_from_name("SpObj_TimerBomb_SignExplode_First") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("SpObj_TimerBomb_SwitchOn") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("TimerBarrelBomb_ExplosionSign_First") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("BombArrow_Charge") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("BombArrow_Shoot") == AUDIO_VCM_HIT);

    assert(audio_cat_vcm_kind_from_name("LSword_Whoosh_00") == AUDIO_VCM_SWING);
    assert(audio_cat_vcm_kind_from_name("SE_SW_KAITENGIRI_00") == AUDIO_VCM_SWING);
    assert(audio_cat_vcm_kind_from_name("Pl_SpinAttack_00") == AUDIO_VCM_SWING);
    assert(audio_cat_vcm_kind_from_name("PlayerBeam_00") == AUDIO_VCM_SWING);
    assert(audio_cat_vcm_kind_from_name("NSword_Whoosh_Blunt_Ganondorf_00") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("SE_SW_HIT_00") == AUDIO_VCM_HIT);
    assert(audio_cat_vcm_kind_from_name("Hit_Enemy_00") == AUDIO_VCM_HIT);
    assert(audio_cat_vcm_kind_from_name("Hit_Player_00") == AUDIO_VCM_HIT);
    assert(audio_cat_vcm_kind_from_name("Arrow_Hit_Enemy") == AUDIO_VCM_HIT);
    assert(audio_cat_vcm_kind_from_name("ArrowBounceCommon") == AUDIO_VCM_HIT);
    assert(audio_cat_vcm_kind_from_name("Fol_Obj_Arrow_Land_00") == AUDIO_VCM_HIT);
    assert(audio_cat_vcm_kind_from_name("Guard_Shield") == AUDIO_VCM_GUARD);
    assert(audio_cat_vcm_kind_from_name("Weapon_Broken") == AUDIO_VCM_BREAK);
    assert(audio_cat_vcm_kind_from_name("Armor_Stone_Break") == AUDIO_VCM_BREAK);
    assert(audio_cat_vcm_kind_from_name("IceBreak_EnemyHit") == AUDIO_VCM_BREAK);

    assert(audio_cat_vcm_kind_from_name("Hit_Obj_Grass_Cut") == AUDIO_VCM_HIT_LIGHT);
    assert(audio_cat_vcm_kind_from_name("SE_SW_HIT_Grass") == AUDIO_VCM_HIT_LIGHT);
    assert(audio_cat_vcm_kind_from_name("GrassCut_00") == AUDIO_VCM_HIT_LIGHT);
    assert(audio_cat_vcm_kind_from_name("Fol_Grass_Cut") == AUDIO_VCM_HIT_LIGHT);
    assert(audio_cat_vcm_kind_from_name("Hit_Obj_Stone_00") == AUDIO_VCM_HIT);
    assert(audio_cat_vcm_kind_from_name("Hit_Obj_Wood_00") == AUDIO_VCM_HIT);
    assert(audio_cat_vcm_kind_from_name("Mineral_ObjDamage") == AUDIO_VCM_HIT);
    assert(audio_cat_vcm_gate(AUDIO_VCM_HIT_LIGHT, "Hit_Obj_Grass_Cut", 0, 0.20f) == 0);
    assert(audio_cat_vcm_gate(AUDIO_VCM_HIT_LIGHT, "Hit_Obj_Grass_Cut", 0, 0.35f) == 1);

    assert(audio_cat_vcm_gate(AUDIO_VCM_SWING, "LSword_Whoosh_00", 0, 0.20f) == 0);
    assert(audio_cat_vcm_gate(AUDIO_VCM_SWING, "LSword_Whoosh_00", 0, 0.35f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_HIT, "Hit_Enemy_00", 0, 0.20f) == 0);
    assert(audio_cat_vcm_gate(AUDIO_VCM_HIT, "Hit_Enemy_00", 0, 0.35f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_GUARD, "Guard_Shield", 0, 0.20f) == 0);
    assert(audio_cat_vcm_gate(AUDIO_VCM_GUARD, "Guard_Shield", 0, 0.35f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_HIT, "Hit_Player_00", 0, 0.05f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_BREAK, "Weapon_Broken", 0, 0.05f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_HIT, "Arrow_Hit_Enemy", 1, 0.15f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_HIT, "Arrow_Hit_Enemy", 0, 0.15f) == 0);
    assert(audio_cat_vcm_gate(AUDIO_VCM_EXPLOSION, "SpObj_TimerBomb_Explode", 0, 0.15f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_EXPLOSION, "SpObj_TimerBomb_Explode", 0, 0.14f) == 0);
    assert(audio_cat_vcm_gate(AUDIO_VCM_EXPLOSION, "SpObj_TimerBomb_Explode", 0, 0.05f) == 0);

    // Streamed path classification & voice-line exclusions
    assert(audio_cat_vcm_from_path("Sound/Resource/Stream/SE_BM_EXPLODE.bwav") == AUDIO_VCM_EXPLOSION);
    assert(audio_cat_vcm_from_path("Sound/Resource/Stream/SE_SW_HIT_GRASS_02.bwav") == AUDIO_VCM_HIT_LIGHT);
    assert(audio_cat_vcm_kind_from_name("Drake_Vo_Explo") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("Dm_Enemy_DungeonBoss_Gerudo_Vo_Explosion") == AUDIO_VCM_NONE);

    // Streamed BWAV scan + lookup_vcm round-trip
    audio_cat_scan_bwav_ex(bars + bwav2, 0x60, AUDIO_CAT_SFX, 0, AUDIO_VCM_EXPLOSION);
    audio_cat_tag_range_ex((uintptr_t)(bars + bwav2 + 0x20), 0x40, AUDIO_CAT_SFX, 0, AUDIO_VCM_EXPLOSION);
    assert(audio_cat_lookup_vcm(0, 0, (uintptr_t)(bars + bwav2 + 0x20)) == AUDIO_VCM_EXPLOSION);

    // Stage 2C classification: shield surfing, player footsteps/landings, rain, terrain materials
    assert(audio_cat_vcm_kind_from_name("Mt_Snow_Pl_SurfFast_00") == AUDIO_VCM_SURF_FAST);
    assert(audio_cat_vcm_kind_from_name("Mt_Stone_Pl_SurfEdge_00") == AUDIO_VCM_SURF_EDGE);
    assert(audio_cat_vcm_kind_from_name("Mt_Sand_Pl_SurfJump_00") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("Mt_Grass_Pl_SurfLand_01") == AUDIO_VCM_LAND);
    assert(audio_cat_vcm_kind_from_name("Mt_Grass_Pl_MoveFast_HeelAccent00") == AUDIO_VCM_STEP_FAST);
    assert(audio_cat_vcm_kind_from_name("Mt_Wood_Pl_MoveSlow_ToeL00") == AUDIO_VCM_STEP_SLOW);
    assert(audio_cat_vcm_kind_from_name("Mt_Cloth_Pl_MoveNaked_R00") == AUDIO_VCM_STEP_NAKED);
    assert(audio_cat_vcm_kind_from_name("Mt_StoneLight_Pl_MoveNaked_L01") == AUDIO_VCM_STEP_NAKED);
    assert(audio_cat_material_from_name("Mt_StoneLight_Pl_MoveNaked_L01") == AUDIO_MAT_HARD);
    assert(audio_cat_vcm_kind_from_name("Mt_BonePile_HrsPl_MoveSlow_Front00") == AUDIO_VCM_HORSE_STEP);
    assert(audio_cat_vcm_kind_from_name("Mt_Stone_Npc_MoveSlow_00") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("Mt_StoneHeavy_Pl_LandStrong_00") == AUDIO_VCM_LAND);
    assert(audio_cat_vcm_kind_from_name("Env_Rain_Near_03") == AUDIO_VCM_RAIN);
    assert(audio_cat_vcm_kind_from_name("Env_Rain_Far_03") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("Env_Rain_Cave_01") == AUDIO_VCM_NONE);

    assert(audio_cat_material_from_name("Mt_Snow_Pl_SurfFast_00") == AUDIO_MAT_SOFT);
    assert(audio_cat_material_from_name("Mt_SandShallow_Pl_SurfFast_00") == AUDIO_MAT_SOFT);
    assert(audio_cat_material_from_name("Mt_Wood_Pl_MoveSlow_ToeL00") == AUDIO_MAT_MED);
    assert(audio_cat_material_from_name("Mt_StoneDgnHeavy_Pl_LandStrong_00") == AUDIO_MAT_HARD);
    assert(audio_cat_material_from_name("Mt_Tar_Pl_SurfFast_00") == AUDIO_MAT_WATER);
    assert(audio_cat_material_from_name("Mt_GrassWithMud_Pl_MoveSlow_ToeR01") == AUDIO_MAT_WATER);
    assert(audio_cat_material_from_name("Fol_Pl_WaterMove_Ankle_Slow_00") == AUDIO_MAT_WATER);
    assert(audio_cat_material_from_path("Sound/Resource/Stream/Mt_Metal_Pl_SurfFast_00.bwav") == AUDIO_MAT_HARD);

    assert(audio_cat_vcm_gate(AUDIO_VCM_SURF_FAST, NULL, 0, 0.15f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_SURF_FAST, NULL, 0, 0.14f) == 0);
    assert(audio_cat_vcm_gate(AUDIO_VCM_RAIN, NULL, 0, 0.15f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_STEP_FAST, NULL, 0, 0.28f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_STEP_FAST, NULL, 0, 0.27f) == 0);
    assert(audio_cat_vcm_gate(AUDIO_VCM_STEP_NAKED, NULL, 0, 0.28f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_STEP_NAKED, NULL, 0, 0.27f) == 0);
    assert(audio_cat_vcm_gate(AUDIO_VCM_LAND, NULL, 0, 0.12f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_LAND, NULL, 0, 0.11f) == 0);

    int out_mat = AUDIO_MAT_DEFAULT;
    audio_cat_tag_range_vcm((uintptr_t)(bars + bwav2 + 0x20), 0x40, AUDIO_CAT_SFX, 0, AUDIO_VCM_SURF_FAST,
                            AUDIO_MAT_HARD);
    assert(audio_cat_lookup_vcm_ex(0, 0, (uintptr_t)(bars + bwav2 + 0x20), &out_mat) == AUDIO_VCM_SURF_FAST);
    assert(out_mat == AUDIO_MAT_HARD);

    // Stage 2C water tuning: alternating shallow vs deep wading & splashes, loops & swimming excluded
    assert(audio_cat_vcm_kind_from_name("Fol_Pl_WaterIn_Deep00") == AUDIO_VCM_WATER_DEEP);
    assert(audio_cat_vcm_kind_from_name("Water_Out_Deep_00") == AUDIO_VCM_WATER_DEEP);
    assert(audio_cat_vcm_kind_from_name("Fol_Pl_WaterIn_Shallow01") == AUDIO_VCM_WATER);
    assert(audio_cat_vcm_kind_from_name("Water_Out_Shallow_00") == AUDIO_VCM_WATER);
    assert(audio_cat_vcm_kind_from_name("Fol_Pl_WaterMove_Ankle_Fast_00") == AUDIO_VCM_WATER);
    assert(audio_cat_vcm_kind_from_name("Fol_Pl_WaterMove_Ankle_Slow_00") == AUDIO_VCM_WATER);
    assert(audio_cat_vcm_kind_from_name("Fol_Cmn_WaterMove_Ankle_Fast_01") == AUDIO_VCM_WATER);
    assert(audio_cat_vcm_kind_from_name("Water_Pl_MoveShallowFast00") == AUDIO_VCM_WATER);
    assert(audio_cat_vcm_kind_from_name("Water_Pl_MoveShallowSlow02") == AUDIO_VCM_WATER);
    assert(audio_cat_vcm_kind_from_name("Fol_Pl_WaterMove_Knee_Fast_00") == AUDIO_VCM_WATER_DEEP);
    assert(audio_cat_vcm_kind_from_name("Fol_Pl_WaterMove_Knee_Slow_00") == AUDIO_VCM_WATER_DEEP);
    assert(audio_cat_vcm_kind_from_name("Fol_Pl_WaterMove_Waist_Slow_00") == AUDIO_VCM_WATER_DEEP);
    assert(audio_cat_vcm_kind_from_name("Fol_Cmn_WaterMove_Bog_00") == AUDIO_VCM_WATER_DEEP);
    assert(audio_cat_vcm_kind_from_name("Pl_WaterTrackBogGround00") == AUDIO_VCM_WATER_DEEP);
    assert(audio_cat_vcm_kind_from_name("Cmn_Water_In_Move_M_00") == AUDIO_VCM_WATER_DEEP);
    assert(audio_cat_vcm_kind_from_name("Cmn_Water_In_Move_Bog_M_01") == AUDIO_VCM_WATER_DEEP);
    assert(audio_cat_vcm_kind_from_name("Cmn_Water_HarfWater_Up_M_00") == AUDIO_VCM_WATER_DEEP);
    assert(audio_cat_vcm_kind_from_name("Cmn_Water_HarfWater_Down_L_00") == AUDIO_VCM_WATER_DEEP);
    assert(audio_cat_material_from_name("Cmn_Water_In_Move_M_00") == AUDIO_MAT_WATER);
    assert(audio_cat_material_from_name("Cmn_Water_HarfWater_Up_M_00") == AUDIO_MAT_WATER);
    assert(audio_cat_vcm_kind_from_name("Cmn_Water_FloatMove_M_lp") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("Fol_Cmn_WaterMove_lp_00") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("Fol_Pl_WaterMove_lp_00") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("Fol_Cmn_WaterMove_Bog_lp_00") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("Water_Pl_SwimHand_MdlSizeFast00") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("Water_Pl_SwimKick_Hand00") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("Pl_Water_Swim_Start_00") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("PL_Water_SwimDash_00") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_gate(AUDIO_VCM_WATER, NULL, 0, 0.15f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_WATER, NULL, 0, 0.14f) == 0);
    assert(audio_cat_vcm_gate(AUDIO_VCM_WATER_DEEP, NULL, 0, 0.15f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_WATER_DEEP, NULL, 0, 0.14f) == 0);

    // Resident AMTA v5 BARS VCM scan + lookup (e.g. Fol_Pl_WaterMove_Knee_Fast_01 in Player.bars.zs)
    uint8_t vcm_bars[0x140];
    memset(vcm_bars, 0, sizeof vcm_bars);
    memcpy(vcm_bars + 0x00, "BARS", 4);
    write_u32(vcm_bars + 0x0C, 1);
    write_u32(vcm_bars + 0x10, 0xA55547E3u);
    const uint32_t v_amta = 0x1C, v_bwav = 0x90;
    write_u32(vcm_bars + 0x14, v_amta);
    write_u32(vcm_bars + 0x18, v_bwav);
    memcpy(vcm_bars + v_amta, "AMTA", 4);
    write_u16(vcm_bars + v_amta + 0x06, 0x0500u);
    write_u32(vcm_bars + v_amta + 0x08, 0x70u);
    write_u32(vcm_bars + v_amta + 0x24, 0x28u);
    const char *v_name = "Fol_Pl_WaterMove_Knee_Fast_01";
    memcpy(vcm_bars + v_amta + 0x24 + 0x28, v_name, strlen(v_name) + 1);
    memcpy(vcm_bars + v_bwav, "BWAV", 4);
    write_u32(vcm_bars + v_bwav + 0x08, 0xA55547E3u);
    write_u16(vcm_bars + v_bwav + 0x0E, 1);
    write_u16(vcm_bars + v_bwav + 0x10, 1);
    uint8_t knee_coef[32];
    for (int i = 0; i < 32; i++) knee_coef[i] = (uint8_t)(0x80 + i);
    memcpy(vcm_bars + v_bwav + 0x20, knee_coef, 32);
    assert(audio_cat_scan_bars_vcm(vcm_bars, sizeof vcm_bars) == 1);
    out_mat = AUDIO_MAT_DEFAULT;
    assert(audio_cat_lookup_vcm_ex((uintptr_t)knee_coef, 32, 0, &out_mat) == AUDIO_VCM_WATER_DEEP);
    assert(out_mat == AUDIO_MAT_WATER);

    // Stage 2D: Ultrahand / Glue, Horse Riding / Spurs, Paraglider, Wall Climbing
    assert(audio_cat_vcm_kind_from_name("UltraHand_Start_00") == AUDIO_VCM_UH_GRAB);
    assert(audio_cat_vcm_kind_from_name("UltraHand_Shot_00") == AUDIO_VCM_UH_GRAB);
    assert(audio_cat_vcm_kind_from_name("UltraHand_End_00") == AUDIO_VCM_UH_GRAB);
    assert(audio_cat_vcm_kind_from_name("ScraBuild_Start_00") == AUDIO_VCM_UH_GRAB);
    assert(audio_cat_vcm_kind_from_name("UltraHand_Grab_lp_00") == AUDIO_VCM_UH_HUM);
    assert(audio_cat_vcm_kind_from_name("UltraHand_Base_lp_00") == AUDIO_VCM_UH_HUM);
    assert(audio_cat_vcm_kind_from_name("UltraHand_Cling_00") == AUDIO_VCM_UH_GLUE);
    assert(audio_cat_vcm_kind_from_name("UltraHand_Bond_Start_00") == AUDIO_VCM_UH_GLUE);
    assert(audio_cat_vcm_kind_from_name("UltraHand_Before_Remove") == AUDIO_VCM_UH_GLUE);
    assert(audio_cat_vcm_kind_from_name("ScraBuild_Cling_00") == AUDIO_VCM_UH_GLUE);
    assert(audio_cat_vcm_kind_from_name("Npc_Sage_Soul_Zonau_ScraBuildMode_End") == AUDIO_VCM_NONE);
    assert(audio_cat_vcm_kind_from_name("ZonauBoss_Vo_Scrabuild") == AUDIO_VCM_NONE);

    assert(audio_cat_vcm_kind_from_name("Mt_Stone_HrsPl_MoveFast_Front00") == AUDIO_VCM_HORSE_STEP);
    assert(audio_cat_vcm_kind_from_name("Mt_Grass_HrsPl_LandMiddle_Front00") == AUDIO_VCM_HORSE_STEP);
    assert(audio_cat_vcm_kind_from_name("Mt_Snow_HrsPl_MoveNormal_Rear00") == AUDIO_VCM_HORSE_STEP);
    assert(audio_cat_vcm_kind_from_name("Pl_HorseSpurs00") == AUDIO_VCM_HORSE_SPUR);
    assert(audio_cat_vcm_kind_from_name("Pl_HorseWldSpurs00") == AUDIO_VCM_HORSE_SPUR);
    assert(audio_cat_vcm_kind_from_name("Horse_SpursWeak02") == AUDIO_VCM_HORSE_SPUR);
    assert(audio_cat_vcm_kind_from_name("Dm_OP_0027_Obj_ZonauSpurGear_MoveStart") == AUDIO_VCM_NONE);

    assert(audio_cat_vcm_kind_from_name("Pl_Parashawl_Equip00") == AUDIO_VCM_GLIDE_POP);
    assert(audio_cat_vcm_kind_from_name("Pl_Parashawl_UnEquip00") == AUDIO_VCM_GLIDE_POP);
    assert(audio_cat_vcm_kind_from_name("Pl_Parashawl_FlapFast00") == AUDIO_VCM_GLIDE_POP);
    assert(audio_cat_vcm_kind_from_name("Wind_Glide_Base_01") == AUDIO_VCM_GLIDE_WIND);
    assert(audio_cat_vcm_kind_from_name("Wind_Glide_Move_01") == AUDIO_VCM_GLIDE_WIND);
    assert(audio_cat_vcm_kind_from_name("Wind_Glide_BaseDiveAttack_00") == AUDIO_VCM_DIVE_WIND);
    assert(audio_cat_vcm_kind_from_name("Pl_FallFlap_Fast00") == AUDIO_VCM_DIVE_WIND);
    assert(audio_cat_vcm_kind_from_name("Pl_FallFlap_Fast_DiveAttack_02") == AUDIO_VCM_DIVE_WIND);
    assert(audio_cat_vcm_kind_from_name("Event_Npc_King_Parashawl_UnEquip") == AUDIO_VCM_NONE);

    assert(audio_cat_vcm_kind_from_name("Mt_Stone_Pl_ClimbHard_HandL00") == AUDIO_VCM_CLIMB_GRAB);
    assert(audio_cat_material_from_name("Mt_Stone_Pl_ClimbHard_HandL00") == AUDIO_MAT_HARD);
    assert(audio_cat_vcm_kind_from_name("Mt_Wood_Pl_ClimbWeak_FootR00") == AUDIO_VCM_CLIMB_GRAB);
    assert(audio_cat_material_from_name("Mt_Wood_Pl_ClimbWeak_FootR00") == AUDIO_MAT_MED);
    assert(audio_cat_vcm_kind_from_name("Mt_IceHard_Pl_DragSlipStrong_00") == AUDIO_VCM_CLIMB_GRAB);
    assert(audio_cat_material_from_name("Mt_IceHard_Pl_DragSlipStrong_00") == AUDIO_MAT_HARD);

    assert(audio_cat_vcm_gate(AUDIO_VCM_UH_GRAB, NULL, 0, 0.12f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_UH_GRAB, NULL, 0, 0.11f) == 0);
    assert(audio_cat_vcm_gate(AUDIO_VCM_DIVE_WIND, NULL, 0, 0.12f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_DIVE_WIND, NULL, 0, 0.11f) == 0);
    assert(audio_cat_vcm_gate(AUDIO_VCM_HORSE_STEP, NULL, 0, 0.18f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_HORSE_STEP, NULL, 0, 0.17f) == 0);
    assert(audio_cat_vcm_gate(AUDIO_VCM_CLIMB_GRAB, NULL, 0, 0.15f) == 1);
    assert(audio_cat_vcm_gate(AUDIO_VCM_CLIMB_GRAB, NULL, 0, 0.14f) == 0);

    puts("audio_cat_check: passed");
    return 0;
}
'''


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--cc', required=True)
    args = ap.parse_args()
    with tempfile.TemporaryDirectory(prefix='totk-audiocat-') as tmp:
        folder = Path(tmp)
        harness = folder / 'check.c'
        harness.write_text(HARNESS)
        exe = folder / ('check.exe' if os.name == 'nt' else 'check')
        subprocess.run(
            [
                args.cc, '-O2', '-Wall', '-Wextra', '-Werror',
                '-I', str(ROOT / 'runtime'),
                str(harness),
                '-o', str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    main()
