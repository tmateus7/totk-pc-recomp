#include "totk_trigger.h"

#include <stddef.h>

#ifdef _WIN32
#include "host.h"
#include "input.h"
#include "platform/platform.h"
#include "renhdrum_recomp_bridge.h"
#endif

#define K_BLOCK 0.6f
#define K_BLOCK_HEAVY 1.0f
#define K_FLAME 0.4f
#define K_CANNON_FIRE 1.0f
#define SHIELD_FLAME_WINDOW_MS 150u
#define SHIELD_CANNON_WINDOW_MS 400u
#define SHIELD_LAUNCH_WINDOW_MS 200u
#define SHIELD_FIRE_COOLDOWN_MS 1000u

_Atomic uint64_t g_rh_flame_ns;
_Atomic uint64_t g_rh_cannon_charge_ns;
_Atomic uint64_t g_rh_cannon_launch_ns;

enum {
    VERB_SCOPE = 52,
    VERB_TAKING_PHOTO = 53,
    VERB_BOW_FULL = 58,
    VERB_USE_BOW = 59,
    VERB_DRAWN_BOW = 205,
    VERB_TALK = 88,
    VERB_LISTEN = 89,
    VERB_GUARD_57 = 57,
    VERB_BLOCK_HIT_160 = 160,
    VERB_BLOCK_HIT_151 = 151,
    VERB_BLOCK_HIT_162 = 162,
};

static int has_verb(const int v[5], int verb) {
    if (!v) return 0;
    for (int i = 0; i < 5; i++) {
        if (v[i] == verb) return 1;
    }
    return 0;
}

static int is_block_hit_verb(int verb) {
    return verb == VERB_BLOCK_HIT_160 || verb == VERB_BLOCK_HIT_151 || verb == VERB_BLOCK_HIT_162;
}

int totk_block_edge(int prev_v0, int v0) {
    return is_block_hit_verb(v0) && !is_block_hit_verb(prev_v0);
}

int totk_shield_mode(int guard, uint32_t flame_age_ms, uint32_t charge_age_ms) {
    if (!guard) return SHIELD_PLAIN;
    if (flame_age_ms < SHIELD_FLAME_WINDOW_MS) return SHIELD_FLAME;
    if (charge_age_ms < SHIELD_CANNON_WINDOW_MS) return SHIELD_CANNON;
    return SHIELD_PLAIN;
}

int totk_cannon_fire_ok(uint64_t launch_ns, uint64_t last_fire_ns) {
    if (!launch_ns) return 0;
    if (!last_fire_ns) return 1;
    if (launch_ns <= last_fire_ns) return 0;
    return (launch_ns - last_fire_ns) >= (uint64_t)SHIELD_FIRE_COOLDOWN_MS * 1000000ull;
}

int totk_trigger_pick(const int v[5], int found, int menu, int talk) {
    if (menu || (found && (has_verb(v, VERB_SCOPE) || has_verb(v, VERB_TAKING_PHOTO))))
        return TOTK_TRIG_MENU;
    if (talk || (found && (has_verb(v, VERB_TALK) || has_verb(v, VERB_LISTEN))))
        return TOTK_TRIG_TALK;
    if (!found || !v)
        return TOTK_TRIG_NONE;
    if (has_verb(v, VERB_BOW_FULL) || has_verb(v, VERB_USE_BOW) || has_verb(v, VERB_DRAWN_BOW))
        return TOTK_TRIG_BOW;
    if (v[1] == VERB_GUARD_57)
        return TOTK_TRIG_BLOCK;
    return TOTK_TRIG_NONE;
}

#ifdef _WIN32
static int prev_action = TOTK_TRIG_NONE;
static int prev_shield_mode = SHIELD_PLAIN;
static int prev_v0 = -1;
static uint64_t last_cannon_launch_ns;
static uint64_t last_cannon_fire_ns;
static int log_lines;

static uint32_t age_ms_since(uint64_t now_ns, uint64_t stamp_ns) {
    if (!stamp_ns || now_ns < stamp_ns) return UINT32_MAX;
    uint64_t diff_ms = (now_ns - stamp_ns) / 1000000ull;
    return diff_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)diff_ms;
}

static const char *shield_name(int mode) {
    switch (mode) {
    case SHIELD_FLAME: return "FLAME";
    case SHIELD_CANNON: return "CANNON";
    default: return "PLAIN";
    }
}

static float clamp01(float x) {
    if (!(x > 0.0f)) return 0.0f;
    return x > 1.0f ? 1.0f : x;
}

static const char *action_name(int action) {
    switch (action) {
    case TOTK_TRIG_MENU: return "MENU";
    case TOTK_TRIG_TALK: return "TALK";
    case TOTK_TRIG_BOW: return "BOW";
    case TOTK_TRIG_BLOCK: return "BLOCK";
    default: return "NONE";
    }
}

void totk_trigger_reset(void) {
    int released_quiet = (prev_action == TOTK_TRIG_MENU || prev_action == TOTK_TRIG_TALK);
    if (released_quiet) {
        rh_trigger_intent(0, RENHDRUM_INTENT_NONE, 0.0f);
        rh_trigger_intent(1, RENHDRUM_INTENT_NONE, 0.0f);
    } else if (prev_shield_mode == SHIELD_FLAME) {
        rh_trigger_intent(0, RENHDRUM_INTENT_NONE, 0.0f);
    }
    prev_action = TOTK_TRIG_NONE;
    prev_shield_mode = SHIELD_PLAIN;
    prev_v0 = -1;
    last_cannon_launch_ns = atomic_load_explicit(&g_rh_cannon_launch_ns, memory_order_acquire);
    last_cannon_fire_ns = 0;
}

void totk_trigger_step(float l2, float r2) {
    l2 = clamp01(l2);
    r2 = clamp01(r2);

    int v[5];
    int found = input_player_verbs(v);
    int menu = input_host_menu_open() || menu_cursor_menu() || menu_cursor_map() ||
               menu_cursor_strip() || menu_cursor_camera() || menu_cursor_shortcut() == 1;
    int talk = menu_cursor_dialogue();
    int action = totk_trigger_pick(v, found, menu, talk);

    uint64_t now_ns = plat_now_ns();
    uint64_t flame_ns = atomic_load_explicit(&g_rh_flame_ns, memory_order_acquire);
    uint64_t charge_ns = atomic_load_explicit(&g_rh_cannon_charge_ns, memory_order_acquire);
    uint64_t launch_ns = atomic_load_explicit(&g_rh_cannon_launch_ns, memory_order_acquire);
    uint32_t flame_age = age_ms_since(now_ns, flame_ns);
    int fire_now = 0;
    if (action == TOTK_TRIG_BLOCK && launch_ns && launch_ns != last_cannon_launch_ns) {
        last_cannon_launch_ns = launch_ns;
        if (flame_age >= SHIELD_FLAME_WINDOW_MS &&
            age_ms_since(now_ns, launch_ns) < SHIELD_LAUNCH_WINDOW_MS &&
            totk_cannon_fire_ok(launch_ns, last_cannon_fire_ns)) {
            fire_now = 1;
            last_cannon_fire_ns = launch_ns;
        }
    }
    uint32_t charge_age = (charge_ns > last_cannon_fire_ns) ? age_ms_since(now_ns, charge_ns) : UINT32_MAX;
    int shield_mode = totk_shield_mode(action == TOTK_TRIG_BLOCK, flame_age, charge_age);

    int leaving_quiet = (prev_action == TOTK_TRIG_MENU || prev_action == TOTK_TRIG_TALK) &&
                        action != TOTK_TRIG_MENU && action != TOTK_TRIG_TALK;
    if (leaving_quiet) {
        rh_trigger_intent(0, RENHDRUM_INTENT_NONE, 0.0f);
        rh_trigger_intent(1, RENHDRUM_INTENT_NONE, 0.0f);
    } else if (prev_shield_mode == SHIELD_FLAME && shield_mode != SHIELD_FLAME &&
               action != TOTK_TRIG_MENU && action != TOTK_TRIG_TALK) {
        rh_trigger_intent(0, RENHDRUM_INTENT_NONE, 0.0f);
    }

    switch (action) {
    case TOTK_TRIG_MENU:
        rh_trigger_intent(0, RENHDRUM_INTENT_MENU, 0.0f);
        rh_trigger_intent(1, RENHDRUM_INTENT_MENU, 0.0f);
        break;
    case TOTK_TRIG_TALK:
        rh_trigger_intent(0, RENHDRUM_INTENT_QUIET, 0.0f);
        rh_trigger_intent(1, RENHDRUM_INTENT_QUIET, 0.0f);
        break;
    case TOTK_TRIG_BOW:
        rh_trigger_item(0, RENHDRUM_ITEM_NONE);
        rh_trigger_item(1, RENHDRUM_ITEM_BOW);
        rh_trigger_pull(1, r2);
        rh_trigger_ammo(1, -1);
        break;
    case TOTK_TRIG_BLOCK:
        if (shield_mode == SHIELD_FLAME) {
            rh_trigger_intent(0, RENHDRUM_INTENT_ENGINE, K_FLAME);
        }
        if (fire_now) {
            rh_trigger_intent(0, RENHDRUM_INTENT_KNOCK, K_CANNON_FIRE);
        }
        if (totk_block_edge(prev_v0, v[0])) {
            float lvl = (v[0] == VERB_BLOCK_HIT_160) ? K_BLOCK : K_BLOCK_HEAVY;
            rh_trigger_intent(0, RENHDRUM_INTENT_KNOCK, lvl);
        }
        rh_trigger_item(1, RENHDRUM_ITEM_NONE);
        break;
    default:
        rh_trigger_item(0, RENHDRUM_ITEM_NONE);
        rh_trigger_item(1, RENHDRUM_ITEM_NONE);
        break;
    }

    if ((action != prev_action || shield_mode != prev_shield_mode) && log_lines < 5000) {
        log_lines++;
        rt_log("trigger: verbs=%d,%d,%d,%d,%d action=%s shield=%s l2=%.2f r2=%.2f",
               v[0], v[1], v[2], v[3], v[4], action_name(action), shield_name(shield_mode), l2, r2);
    }
    prev_action = action;
    prev_shield_mode = shield_mode;
    prev_v0 = found ? v[0] : -1;
}
#else
void totk_trigger_reset(void) {}
void totk_trigger_step(float l2, float r2) { (void)l2; (void)r2; }
#endif
