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
