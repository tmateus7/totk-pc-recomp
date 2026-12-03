#pragma once

#include <stdatomic.h>
#include <stdint.h>

enum {
    TOTK_TRIG_NONE = 0,
    TOTK_TRIG_MENU,
    TOTK_TRIG_TALK,
    TOTK_TRIG_BOW,
    TOTK_TRIG_BLOCK,
};

enum {
    SHIELD_PLAIN = 0,
    SHIELD_FLAME,
    SHIELD_CANNON,
};

// Audio-thread -> input-thread timestamps (kern_now_ns / plat_now_ns) for Zonai shield devices.
extern _Atomic uint64_t g_rh_flame_ns;
extern _Atomic uint64_t g_rh_cannon_charge_ns;
extern _Atomic uint64_t g_rh_cannon_launch_ns;

// Pure decision from Link's 5 action verbs, found flag, menu flag, and dialogue flag.
int totk_trigger_pick(const int v[5], int found, int menu, int talk);

// Pure rising-edge check for shield impact verbs {160, 151, 162} in slot 0.
int totk_block_edge(int prev_v0, int v0);

// Pure shield device mode decision from guard state and signal ages (ms).
int totk_shield_mode(int guard, uint32_t flame_age_ms, uint32_t charge_age_ms);

// Pure cooldown check for cannon launch timestamps (ns).
int totk_cannon_fire_ok(uint64_t launch_ns, uint64_t last_fire_ns);

// Updates DualSense adaptive triggers via the RenHDrum trigger director.
void totk_trigger_step(float l2, float r2);

// Resets local transition/edge state (clears MENU/TALK quiet intent on the core).
void totk_trigger_reset(void);
