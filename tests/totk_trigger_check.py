"""Check TotK adaptive trigger state picking and transitions without game data.

Usage: python tests/totk_trigger_check.py --cc <clang.exe>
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
#include "totk_trigger.h"

#ifdef _WIN32
static int stub_found, stub_verbs[5] = {-1, -1, -1, -1, -1};
static int stub_host_menu, stub_menu, stub_map, stub_strip, stub_cam, stub_shortcut, stub_talk;
static int intent_calls, item_calls, pull_calls, ammo_calls;
static int last_intent[2], last_item[2], last_ammo[2];
static float last_intent_lvl[2], last_pull[2];
static uint64_t stub_now_ns = 1000000000ull;

uint64_t plat_now_ns(void) { return stub_now_ns; }

int input_player_verbs(int v[5]) {
    memcpy(v, stub_verbs, sizeof stub_verbs);
    return stub_found;
}
int input_host_menu_open(void) { return stub_host_menu; }
int menu_cursor_menu(void) { return stub_menu; }
int menu_cursor_map(void) { return stub_map; }
int menu_cursor_strip(void) { return stub_strip; }
int menu_cursor_camera(void) { return stub_cam; }
int menu_cursor_shortcut(void) { return stub_shortcut; }
int menu_cursor_dialogue(void) { return stub_talk; }
void rt_log(const char *fmt, ...) { (void)fmt; }

void rh_trigger_intent(int side, int intent, float level) {
    intent_calls++;
    if (side == 0 || side == 1) {
        last_intent[side] = intent;
        last_intent_lvl[side] = level;
    }
}
void rh_trigger_item(int side, int kind) {
    item_calls++;
    if (side == 0 || side == 1) last_item[side] = kind;
}
void rh_trigger_pull(int side, float depth01) {
    pull_calls++;
    if (side == 0 || side == 1) last_pull[side] = depth01;
}
void rh_trigger_ammo(int side, int32_t n) {
    ammo_calls++;
    if (side == 0 || side == 1) last_ammo[side] = n;
}
#endif

int main(void) {
    const int empty[5] = {-1, -1, -1, -1, -1};

    // 1. Menu: host/cursor or verb 52/53
    assert(totk_trigger_pick(empty, 1, 1, 0) == TOTK_TRIG_MENU);
    assert(totk_trigger_pick((const int[5]){52, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_MENU);
    assert(totk_trigger_pick((const int[5]){-1, -1, 53, -1, -1}, 1, 0, 0) == TOTK_TRIG_MENU);

    // 2. Talk: talk flag or verb 88/89
    assert(totk_trigger_pick(empty, 1, 0, 1) == TOTK_TRIG_TALK);
    assert(totk_trigger_pick((const int[5]){88, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_TALK);
    assert(totk_trigger_pick((const int[5]){-1, 89, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_TALK);

    // 4. Bow: verb 58 / 59 / 205 in any slot
    assert(totk_trigger_pick((const int[5]){1, 58, 0, -1, -1}, 1, 0, 0) == TOTK_TRIG_BOW);
    assert(totk_trigger_pick((const int[5]){58, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_BOW);
    assert(totk_trigger_pick((const int[5]){59, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_BOW);
    assert(totk_trigger_pick((const int[5]){-1, -1, -1, 205, -1}, 1, 0, 0) == TOTK_TRIG_BOW);

    // 5. Former Zonai verbs fall through to NONE (ENGINE removed)
    assert(totk_trigger_pick((const int[5]){25, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_NONE);
    assert(totk_trigger_pick((const int[5]){199, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_NONE);
    assert(totk_trigger_pick((const int[5]){48, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_NONE);

    // 6. Shield block: slot 1 == 57 only
    assert(totk_trigger_pick((const int[5]){65, 57, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_BLOCK);
    assert(totk_trigger_pick((const int[5]){66, 57, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_BLOCK);
    assert(totk_trigger_pick((const int[5]){160, 57, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_BLOCK);
    assert(totk_trigger_pick((const int[5]){-1, 57, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_BLOCK);
    assert(totk_trigger_pick((const int[5]){57, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_NONE);
    assert(totk_trigger_pick((const int[5]){248, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_NONE);
    assert(totk_trigger_pick((const int[5]){65, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_NONE);

    // Shield block rising-edge helper
    assert(totk_block_edge(65, 160) == 1);
    assert(totk_block_edge(66, 151) == 1);
    assert(totk_block_edge(-1, 162) == 1);
    assert(totk_block_edge(160, 160) == 0);
    assert(totk_block_edge(160, 151) == 0);
    assert(totk_block_edge(65, 66) == 0);
    assert(totk_block_edge(160, 65) == 0);

    // Shield device mode pure decision
    assert(totk_shield_mode(1, 0, 500) == SHIELD_FLAME);
    assert(totk_shield_mode(1, 149, 500) == SHIELD_FLAME);
    assert(totk_shield_mode(1, 150, 500) == SHIELD_PLAIN);
    assert(totk_shield_mode(1, 500, 0) == SHIELD_CANNON);
    assert(totk_shield_mode(1, 500, 399) == SHIELD_CANNON);
    assert(totk_shield_mode(1, 500, 400) == SHIELD_PLAIN);
    assert(totk_shield_mode(1, 100, 100) == SHIELD_FLAME); // flame beats cannon
    assert(totk_shield_mode(0, 10, 10) == SHIELD_PLAIN);   // guard=0 -> PLAIN

    // Cannon fire cooldown (1000 ms) pure decision
    assert(totk_cannon_fire_ok(0, 0) == 0);
    assert(totk_cannon_fire_ok(1000000000ull, 0) == 1);
    assert(totk_cannon_fire_ok(1300000000ull, 1000000000ull) == 0); // 300 ms apart -> only one FIRE
    assert(totk_cannon_fire_ok(1999999999ull, 1000000000ull) == 0);
    assert(totk_cannon_fire_ok(2000000000ull, 1000000000ull) == 1);
    assert(totk_cannon_fire_ok(1000000000ull, 1000000000ull) == 0);
    assert(totk_cannon_fire_ok(900000000ull, 1000000000ull) == 0);

    // 7. Rest: swim / ability / empty -> NONE
    assert(totk_trigger_pick((const int[5]){97, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_NONE);
    assert(totk_trigger_pick((const int[5]){18, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_NONE);
    assert(totk_trigger_pick((const int[5]){191, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_NONE);
    assert(totk_trigger_pick((const int[5]){61, -1, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_NONE);
    assert(totk_trigger_pick(empty, 1, 0, 0) == TOTK_TRIG_NONE);

    // Priority: menu > talk > bow > block
    assert(totk_trigger_pick((const int[5]){59, 57, -1, -1, -1}, 1, 1, 0) == TOTK_TRIG_MENU);
    assert(totk_trigger_pick((const int[5]){52, 57, -1, -1, -1}, 1, 0, 1) == TOTK_TRIG_MENU);
    assert(totk_trigger_pick((const int[5]){88, 57, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_TALK);
    assert(totk_trigger_pick((const int[5]){58, 57, -1, -1, -1}, 1, 0, 1) == TOTK_TRIG_TALK);
    assert(totk_trigger_pick((const int[5]){58, 57, -1, -1, -1}, 1, 0, 0) == TOTK_TRIG_BOW);

    // found = 0 ignores verbs -> NONE when menu = 0, talk = 0
    assert(totk_trigger_pick((const int[5]){52, 57, 58, 59, 88}, 0, 0, 0) == TOTK_TRIG_NONE);
    assert(totk_trigger_pick((const int[5]){59, -1, -1, -1, -1}, 0, 1, 0) == TOTK_TRIG_MENU);

#ifdef _WIN32
    // Verify stateful transitions & rising-edge shield impact
    totk_trigger_reset();
    stub_found = 1;

    // Menu -> NONE sends INTENT_NONE once on both sides
    stub_menu = 1;
    totk_trigger_step(0.0f, 0.0f);
    assert(last_intent[0] == 10 && last_intent[1] == 10);
    stub_menu = 0;
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 2 && last_intent[0] == 0 && last_intent[1] == 0);
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 0);

    // totk_trigger_reset() clears MENU / TALK quiet intent once
    stub_menu = 1;
    totk_trigger_step(0.0f, 0.0f);
    intent_calls = 0;
    totk_trigger_reset();
    assert(intent_calls == 2 && last_intent[0] == 0 && last_intent[1] == 0);
    intent_calls = 0;
    totk_trigger_reset();
    assert(intent_calls == 0);

    stub_menu = 0;
    stub_talk = 1;
    totk_trigger_step(0.0f, 0.0f);
    assert(last_intent[0] == 11 && last_intent[1] == 11);
    intent_calls = 0;
    totk_trigger_reset();
    assert(intent_calls == 2 && last_intent[0] == 0 && last_intent[1] == 0);
    stub_talk = 0;

    // Bow (58) sends item=NONE(L2), item=BOW(R2), pull(R2), ammo(-1)
    stub_verbs[0] = 1;
    stub_verbs[1] = 58;
    item_calls = pull_calls = ammo_calls = 0;
    totk_trigger_step(0.1f, 0.75f);
    assert(item_calls == 2 && last_item[0] == 0 && last_item[1] == 1);
    assert(pull_calls == 1 && last_pull[1] > 0.74f && last_pull[1] < 0.76f);
    assert(ammo_calls == 1 && last_ammo[1] == -1);

    // Shield block rising-edge on slot 0 transitioning into {160, 151, 162}
    stub_verbs[0] = 65;
    stub_verbs[1] = 57;
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 0);

    stub_verbs[0] = 160;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 1 && last_intent[0] == 12 && last_intent_lvl[0] > 0.59f && last_intent_lvl[0] < 0.61f);

    // Holding 160 does not re-trigger
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 1);

    // Return to 65 then another impact 151 triggers again with K_BLOCK_HEAVY (1.0f)
    stub_verbs[0] = 65;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 1);
    stub_verbs[0] = 151;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 2 && last_intent[0] == 12 && last_intent_lvl[0] > 0.99f && last_intent_lvl[0] < 1.01f);

    // Return to 65 then 162 triggers with K_BLOCK_HEAVY (1.0f)
    stub_verbs[0] = 65;
    totk_trigger_step(0.0f, 0.0f);
    stub_verbs[0] = 162;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 3 && last_intent[0] == 12 && last_intent_lvl[0] > 0.99f && last_intent_lvl[0] < 1.01f);

    // Zonai shield devices: Flamethrower -> ENGINE(0.4), leave -> INTENT_NONE
    stub_verbs[0] = 65;
    stub_verbs[1] = 57;
    atomic_store(&g_rh_flame_ns, stub_now_ns);
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 1 && last_intent[0] == 4 && last_intent_lvl[0] > 0.39f && last_intent_lvl[0] < 0.41f);

    // Block knock still works during FLAME
    stub_verbs[0] = 160;
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 2 && last_intent[0] == 12 && last_intent_lvl[0] > 0.59f && last_intent_lvl[0] < 0.61f);
    stub_verbs[0] = 65;

    // Flame expires after 150 ms -> INTENT_NONE once
    stub_now_ns += 150000000ull;
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 1 && last_intent[0] == 0);
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 0);

    // Zonai Cannon: charge does not send CHARGE, and 400 ms expiry sends no INTENT_NONE
    atomic_store(&g_rh_cannon_charge_ns, stub_now_ns);
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 0);

    stub_now_ns += 400000000ull;
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 0);

    // Zonai Cannon shot: charge does not send CHARGE -> Launch sends KNOCK(1.0) -> charge tail stays PLAIN
    // -> duplicate Launch +300 ms ignored -> new Charge + Launch after 1000 ms fires KNOCK(1.0) again
    atomic_store(&g_rh_cannon_charge_ns, stub_now_ns);
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 0);

    stub_now_ns += 100000000ull;
    atomic_store(&g_rh_cannon_launch_ns, stub_now_ns);
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 1 && last_intent[0] == 12 && last_intent_lvl[0] > 0.99f && last_intent_lvl[0] < 1.01f);

    // Charge tail (still < 400 ms old, but older than fire) keeps no intent
    stub_now_ns += 50000000ull;
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 0);

    // Second Launch voice 300 ms after first Launch is ignored by 1000 ms cooldown
    stub_now_ns += 250000000ull;
    atomic_store(&g_rh_cannon_launch_ns, stub_now_ns);
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 0);

    // New ChargeFirst (> last_fire_ns) after cooldown sends no CHARGE, and Launch fires KNOCK(1.0) again
    stub_now_ns += 800000000ull;
    atomic_store(&g_rh_cannon_charge_ns, stub_now_ns);
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 0);

    stub_now_ns += 100000000ull;
    atomic_store(&g_rh_cannon_launch_ns, stub_now_ns);
    intent_calls = 0;
    totk_trigger_step(0.0f, 0.0f);
    assert(intent_calls == 1 && last_intent[0] == 12 && last_intent_lvl[0] > 0.99f && last_intent_lvl[0] < 1.01f);
#endif

    puts("totk_trigger_check: passed");
    return 0;
}
'''


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--cc', required=True)
    args = ap.parse_args()
    with tempfile.TemporaryDirectory(prefix='totk-trig-') as tmp:
        folder = Path(tmp)
        harness = folder / 'check.c'
        harness.write_text(HARNESS)
        exe = folder / ('check.exe' if os.name == 'nt' else 'check')
        subprocess.run(
            [
                args.cc, '-O2', '-Wall', '-Wextra', '-Werror',
                '-I', str(ROOT / 'runtime'),
                str(harness), str(ROOT / 'runtime' / 'totk_trigger.c'),
                '-o', str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    main()
