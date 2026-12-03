// Host input sampling (runtime/input.c, with input_win.c or input_sdl.c): SDL3 gamepad and the keyboard as one Switch npad.
#pragma once
#include <stdint.h>

// Bits of libnx HidNpadButton (A=0 B=1 X=2 Y=3 StickL=4 StickR=5 L=6 R=7 ZL=8 ZR=9 Plus=10 Minus=11 Left=12 Up=13 Right=14
// Down=15) and the stick directions (StickLLeft..Down 16-19, StickRLeft..Down 20-23, derived from the sticks).
// Sticks are -32767..32767, up is +y. TOTK_INPUT=none reports no input. Callable from any thread.
void input_poll(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
// 1 when keyboard and mouse are the device the player used last, 0 when the gamepad is: what is shown for pointing
// (menu_cursor.c shows the pointer in the game's menus only for the keyboard and mouse)
int input_kbm_last(void);
// Finalize held recording segments and close the file before normal shutdown; safe to call more than once.
void input_record_save(void);
// Direct mouse input is consumed by the game's camera-input update, after its stick response. While that update
// accepts camera input, the HID right stick contains only the controller and keyboard. Selectors route mouse input
// separately: a persistent radial cursor for the ability wheel, discrete steps for horizontal quick lists.
int input_direct_mouse_active(void);
int input_direct_mouse_enabled(void);
// A radial selector uses a persistent virtual cursor while its opening button is held.
void input_direct_mouse_radial(int32_t dx, int32_t dy, float sensitivity, float cursor[2], int32_t out[2]);
// Horizontal quick selectors receive short, separated steps instead of a latched radial-cursor direction.
typedef struct { float distance; uint64_t pulse_until, neutral_until; int direction; } InputMouseRow;
void input_direct_mouse_row(int32_t dx, float sensitivity, uint64_t now, InputMouseRow *row, int32_t out[2]);
int input_direct_mouse_selector_active(void);
// Consume direct mouse counts, including one-shot MOUSE events from an input script. enabled=0 discards scripted
// counts while leaving the real mouse for menu input. Live counts require cursor capture and foreground focus.
void input_direct_mouse_sample(int enabled, int32_t *dx, int32_t *dy);
// The buttons (B_* bits) of the last poll, keys and gamepad merged; any thread (mouse_direct.c: ZR for the bow's scale)
uint64_t input_buttons_last(void);
// mouse_direct.c: the right stick's side a mouse shake gives while Ultrahand holds an object (-1 / +1), 0 while the
// mouse does not shake; input.c puts it on the stick
int input_direct_mouse_shake(void);
enum {
    INPUT_CAM_UNCLASSIFIED = 0,
    INPUT_CAM_FREE_ROAM,
    INPUT_CAM_AIM,
    INPUT_CAM_SCOPE,
    INPUT_CAM_LOCK_ON,
    INPUT_CAM_MENU_WHEEL,
    INPUT_CAM_ABILITY,
    INPUT_CAM_ULTRAHAND_OBJECT,
    INPUT_CAM_VEHICLE,
    INPUT_CAM_DISABLED,
};
int input_camera_context(void);
int input_gameplay_active(void);
int input_camera_playable(void);
enum {
    INPUT_PLAYER_FOUND           = 1u << 0,
    INPUT_PLAYER_ABILITY         = 1u << 1,   // VERB_USE_SPECIAL_POWER (61)
    INPUT_PLAYER_BOW_HAND        = 1u << 2,   // Bow actively in Link's hand (slot 3 Drawn & unhidden, or UseBow/DrawnBow)
    INPUT_PLAYER_BOW_DRAWN       = 1u << 3,   // VERB_DRAWN_BOW (205): bowstring at full draw
    INPUT_PLAYER_SHIELD_SURF     = 1u << 4,   // VERB_SURF / VERB_WAKEBOARDING / MODE_SHIELD camera active
    INPUT_PLAYER_BOW_EQUIPPED    = 1u << 5,   // Bow slot (slot 3) has a live equipped bow
    INPUT_PLAYER_SHIELD_EQUIPPED = 1u << 6,   // Shield slot (slot 4) has a live equipped shield
    INPUT_PLAYER_SHIELD_DRAWN    = 1u << 7,   // Shield slot (slot 4) is drawn in hand
    INPUT_PLAYER_SHIELD_GUARD    = 1u << 8,   // Shield equipped & actively guarding
    INPUT_PLAYER_SHIELD_IMPACT   = 1u << 9,   // Shield block / parry impact verb active
    INPUT_PLAYER_SHIELD_PARRY    = 1u << 10,  // VERB_PARRY (120) active
    INPUT_PLAYER_NON_BOW_ACTION  = 1u << 11,  // Swimming, climbing, diving, carrying, throwing, etc. (cannot draw bow)
    INPUT_PLAYER_IN_EVENT        = 1u << 12,  // Cutscene / event / dialogue verb active (Talk, Listen, WaitForEvent)
    INPUT_PLAYER_WEAPON_DRAWN      = 1u << 13,  // Melee weapon in slot 0 is drawn in hand
    INPUT_PLAYER_LOCK_ON           = 1u << 14,  // Lock-on verb active (LockOnWait / LockOnMove / LockOnFrontMove / LockOnBackMove)
    INPUT_PLAYER_BOW_USING         = 1u << 15,  // VERB_USE_BOW (59) active while bow equipped
    INPUT_PLAYER_BOW_CHARGING      = 1u << 16,  // EquipmentUserComponent +0x965 / +0x960 bit 5: bowstring actively drawing
    INPUT_PLAYER_NON_SHIELD_ACTION = 1u << 17,  // Swimming, gliding, climbing, diving, carrying, etc. (never weapon-drawn)
    INPUT_PLAYER_AIRBORNE_BOW      = 1u << 18,  // Airborne / bullet-time bow aiming (Jump, Fall, Hover*)
    INPUT_PLAYER_TWO_HAND_WEAPON   = 1u << 19,  // Two-handed melee weapon (Lsword/Spear) drawn in Link's hands
    INPUT_PLAYER_AIRBORNE          = 1u << 20,  // Link is mid-air (Jump, Fall, Hover*, FallAttack)
    INPUT_PLAYER_FUSE_AIM          = 1u << 21,  // Fuse (OneTouchBond / ScraBuild) targeting active
    INPUT_PLAYER_SURF_AIRBORNE     = 1u << 22,  // Link is mid-air during shield surfing
    INPUT_PLAYER_SPRINTING         = 1u << 23,  // Link is actively sprinting/dashing (sprint button held & consuming stamina)
    INPUT_PLAYER_SWIMMING          = 1u << 24,  // Link is swimming/diving in deep water (VERB_SWIM / WATER_DIVE / WATER_JUMP)
    INPUT_PLAYER_LANDING           = 1u << 25,  // Link just touched down from a jump/fall (VERB_LAND / VERB_SLIDE_LAND)
    INPUT_PLAYER_RIDING            = 1u << 26,  // Link is riding a horse (VERB_RIDE)
    INPUT_PLAYER_GLIDING           = 1u << 27,  // Link is actively paragliding (VERB_GLIDE / VERB_PARASAIL_GLIDE / VERB_HANGING_FLIGHT)
    INPUT_PLAYER_CLIMBING          = 1u << 28,  // Link is climbing a surface/wall (VERB_CLIMB / VERB_CLAMBER / VERB_DASH_UP, excl ladder)
    INPUT_PLAYER_LADDER            = 1u << 29,  // Link is climbing a ladder (VERB_CLIMB_LADDER)
    INPUT_PLAYER_FAST_DIVE         = 1u << 30,  // Link is actively diving mid-air (VERB_AIR_DIVE / VERB_GUIDE_DIVE / VERB_FALL_ATTACK)
};
enum {
    INPUT_EVENT_SHIELD_IMPACT  = 1u << 0,  // Block / parry hit detected
    INPUT_EVENT_SHIELD_BREAK   = 1u << 1,  // Equipped shield shattered
    INPUT_EVENT_BOW_BREAK      = 1u << 2,  // Equipped bow shattered
    INPUT_EVENT_BOW_FIRE       = 1u << 3,  // Equipped bow fired / released arrow(s)
    INPUT_EVENT_FUSE_ATTACH    = 1u << 4,  // Object fused to weapon, shield, or arrow
    INPUT_EVENT_SURF_COLLISION = 1u << 5,  // Wall / obstacle collision bump while shield surfing
};
enum {
    INPUT_FUSE_TARGET_WEAPON = 0,
    INPUT_FUSE_TARGET_SHIELD = 1,
    INPUT_FUSE_TARGET_ARROW  = 2,
};
typedef struct {
    uint32_t flags;
    int32_t bow_hp;
    int32_t bow_hp_max;
    int32_t bow_arrows;
    int32_t shield_hp;
    int32_t shield_hp_max;
    int32_t fuse_heavy;
    int32_t fuse_target;
    float surf_speed;
    float surf_collision_intensity;
    uint32_t surf_wear_ms;
    float fall_speed;
    uint32_t air_fall_ms;
} InputGameplayState;
uint32_t input_player_state(void);
void input_gameplay_state(InputGameplayState *out);
uint32_t input_take_gameplay_events(void);
int input_has_gameplay_events(void);
// Player action verbs (1.4.3 only; returns 1 when Link is found, 0 with v filled to -1 otherwise). Cached; any thread.
int input_player_verbs(int v[5]);
// 1 when Link had a bow verb (58/59/205) within the last 500 ms (1.4.3 only; 0 otherwise). Any thread.
int input_player_bow_recent(void);
// menu_cursor.c: the L ability wheel or a D-pad strip has the focus: 1 / 0, -1 with the menu cursor off (not read)
int menu_cursor_shortcut(void);
// menu_cursor.c: the pointer in the game's menus (1.4.3). poll: once per pad read, adds a click's A or B; pointer: a
// menu has the pointer, so the mouse camera's capture is released
void menu_cursor_poll(uint64_t *buttons);
int menu_cursor_pointer(void);
int menu_cursor_map(void);   // the Purah Pad's map is open: the mouse's stick is the left one (its cursor)
// a dialogue box is on screen and TOTK_DIALOGUE_CLICK is on: left click is B, right click A (input.c poll_merged)
int menu_cursor_dialogue(void);
// A menu screen (not the ability wheel, a D-pad strip or the map) has the game's focus box, whichever device was used
// last: input.c turns the scroll wheel into steps of its focus. 0 with the menu cursor off.
int menu_cursor_menu(void);
// A D-pad strip's screen (ShortCut_00) is open; it has no focus box while held. 0 with the menu cursor off.
int menu_cursor_strip(void);
// The Purah Pad's camera is open: its frame and pointer without the map the Scope has. 0 with the menu cursor off.
int menu_cursor_camera(void);
// Cutscene / fade / dialogue / menu / hidden-HUD non-playable state detected from 1.4.3 ScreenMgr (0 on older builds).
int menu_cursor_nonplay(void);
// menu_cursor.c, the game's menus by name for quicksave.c (game thread, 1.4.3): a screen of that layout is open; the
// screen with the focus box (its layout name) and the focused node, 0 with none; the focused screen's shown button of
// parts layout parts with root pane root (usable_out: it can be pressed), 0 none; the load list's first entry with a
// save; the focus to node (1 once it is there)
int menu_ui_open(const char *layout);
int menu_ui_focus(char *screen, size_t n, uint64_t *node);
uint64_t menu_ui_button(const char *parts, const char *root, int *usable_out);
uint64_t menu_ui_first_save(void);
int menu_ui_focus_to(uint64_t node);
// quicksave.c (TOTK_QUICKSAVE): keys: the keys held now, its two keys (TOTK_QUICKSAVE_KEY, TOTK_QUICKLOAD_KEY) start
// it when pressed and act is set, and are cleared from down either way; request: save (0) or load (1), as the keys
// and the script lines QUICKSAVE / QUICKLOAD do; guest: once per game pad read on the game thread, where quick save
// calls into the game; poll: once per game pad read, 1 while quick load drives the game's load menu with its own
// presses in place of the input; busy: quick load runs
struct Cpu;
int quicksave_on(void);   // TOTK_QUICKSAVE is on and the game is 1.4.3
void quicksave_keys(uint8_t *down, int act);
void quicksave_request(int load);
void quicksave_guest(struct Cpu *c);
int quicksave_poll(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
int quicksave_busy(void);
// The same for host UI (the text entry): never blocked. input_block(1) while a text entry is open: input_poll then
// reports nothing; input_block(0) when it closes: nothing until all buttons and stick directions are released.
void input_poll_ui(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
void input_block(int on);
// The in-game menu (ui/menu.h): input_menu(1) when it opens (input_poll reports nothing, the cursor is released), (0) when
// it closes (nothing until every button and stick direction is released). Independent of input_block.
void input_menu(int open);
int input_host_menu_open(void);
int input_is_blocked(void);
// The gamepad alone, for the menu: Switch button bits and the left stick (up +y). 0 without a connected gamepad.
// Minus+Plus combo and the neutral pad while the menu is open (input_map.c, window-system free): *held is the caller's memory
// of the combo, sticks are lx, ly, rx, ry. Returns 1 in the poll where the combo goes down (toggle the menu once).
int input_menu_gate(int *held, int menu_open, uint64_t *buttons, int32_t sticks[4]);
int input_overlay_gate(int *held, uint64_t *buttons);   // L3+R3: 1 in the poll both go down
// A gamepad combo setting: buttons by position joined with '+' (guide+south: Home and the bottom face button, the
// pad: names of the bind_ lines plus guide or home). Bit p is PAD_* p, bit PAD_COUNT the Home button; 0 for an empty
// value or one with a name that is no button, which logs a line naming env.
uint32_t input_pad_combo(const char *env, const char *s);
int input_pad_read(uint64_t *buttons, int32_t *lx, int32_t *ly);
// The gamepad layout in effect (PAD_LAYOUT_*, input_map.h; TOTK_PAD_LAYOUT, live); -1 without a gamepad. Any thread.
int input_pad_layout(void);

// Free camera (freecam.c). input.c steps it with TOTK_FREECAM_PAD and, while it moves, hands it the gamepad and gives
// the game none: sticks -1..1 with up +y after the dead zone, triggers 0..1; each L or R press is one speed click.
// Locked, the view stays and the game gets the input.
typedef struct { float lx, ly, rx, ry, lt, rt; } FreecamPad;
enum { FREECAM_OFF, FREECAM_MOVE, FREECAM_LOCK };
int freecam_available(void);   // game 1.4.3 with the freecam patch set on
int freecam_state(void);       // FREECAM_*
void freecam_cycle(void);      // off, move, lock, off; logs; input thread
void freecam_pad(const FreecamPad *p);
void freecam_speed_click(int faster);   // R (1) doubles the speed, L (0) halves it
void freecam_mouse(double right_deg, double down_deg);   // a turn from the mouse, added at the next step
// How far the open gamepad's left (pct[0]) and right (pct[1]) sticks are from the centre now, in percent of full
// deflection, before the dead zone: the menu shows it on the dead zone rows, so a drifting stick's resting value can be
// read off. 0 (and both 0) without a connected gamepad. Any thread.
int input_pad_stick_percent(double pct[2]);
// The label on a face button of the open gamepad (input_map.h PAD_SOUTH..PAD_NORTH, as SDL reports it); PAD_LABEL_NONE for another
// button, an unknown label or no gamepad. Any thread.
enum { PAD_LABEL_NONE, PAD_LABEL_A, PAD_LABEL_B, PAD_LABEL_X, PAD_LABEL_Y, PAD_LABEL_CROSS, PAD_LABEL_CIRCLE,
       PAD_LABEL_SQUARE, PAD_LABEL_TRIANGLE };
int input_pad_label(int pad);
// The menu's remapping rows (Controls tab). input_map_snapshot copies the tables in effect (after any changed TOTK_BIND_* line).
// input_capture polls the keys, the mouse buttons and the gamepad for a press: reset 1 takes what is held now as the
// start (a held key counts once released and pressed again) and returns NONE; then it returns KEY or PAD with *id the
// key or pad id (input_map.h) pressed since the last call, or CANCEL for Esc. Keys count only while the game window is in front.
enum { INPUT_CAPTURE_NONE, INPUT_CAPTURE_KEY, INPUT_CAPTURE_PAD, INPUT_CAPTURE_CANCEL };
struct InputMap;   // input_map.h (not included here: swkbd_win.c has button names of its own)
void input_map_snapshot(struct InputMap *m);
int input_capture(int reset, int *id);
// The character on a punctuation key (KEY_MINUS..KEY_GRAVE) in the keyboard layout in use, 0 for another key.
uint32_t input_key_char(int key);
// F8, the flight recorder's key (no KEY_ id), held while the game window is in front.
int input_flight_key(void);

// Mouse camera and cursor (input_win.c, Win32 window thread). The window procedure calls input_window_msg first for raw
// mouse input, cursor hiding and confinement; it returns 1 with *res set when the message is handled. input_cursor_suspend(1)
// releases the cursor around an F11 window change, (0) captures it again once the client area has its new size.
void input_cursor_suspend(int on);
int input_cursor_released(void);   // Esc or a non-client activation released the cursor (probe)

// Rumble: SDL_RumbleGamepad on the open gamepad, low (heavy, left) and high (light, right) motor 0..65535 for ms
// milliseconds. 1 if a gamepad with rumble took it. Callable from any thread.
int input_rumble(uint16_t low, uint16_t high, uint32_t ms);
// Motor value for a normalised amplitude: pow(a, curve) * strength, saturated to 0..65535. Pure.
uint16_t rumble_motor(float a, float curve, float strength);
// 1 when TOTK_HD_RUMBLE is enabled and TOTK_HAPTICS_MODE is "extended" (default); 0 otherwise. Any thread.
int input_haptics_extended(void);
enum {
    INPUT_SPEAKER_BOTH       = 0,
    INPUT_SPEAKER_CONTROLLER = 1,
    INPUT_SPEAKER_GAME       = 2,
};
// Live TOTK_SPEAKER_ROUTING setting (INPUT_SPEAKER_*). Any thread.
int input_speaker_routing(void);
// Synchronize TOTK_SPEAKER_ROUTING & TOTK_HAPTICS_MODE to RenHDrum dualsense_game_sounds. Main/UI thread.
void input_sync_speaker_routing(void);
// 1 when cutscenes, Blood Moon, non-playable UI/menus, or Vanilla mode should suppress custom audio-VCM. Any thread.
int input_haptics_suppressed(void);
// Combined 0..1 gain for audio-driven VCM (0 during cutscenes/Vanilla/active Switch HD Rumble, smooth release after).
float input_audio_vcm_gain(void);
// Shut down input and release controllers cleanly before plat_exit (ExitProcess skips atexit). Idempotent.
void input_shutdown(void);

// RenHDrum 0.5.0 bridge helpers (no-ops / 0 on non-Windows).
enum {
    INPUT_HD_DEV_SWITCH = 1,
    INPUT_HD_DEV_DUALSENSE = 2,
    INPUT_HD_DEV_XBOX = 4,
    INPUT_HD_DEV_STEAM = 8,
    INPUT_HD_LINK_NONE = 0,
    INPUT_HD_LINK_USB = 1,
    INPUT_HD_LINK_BT = 2,
};
int input_hd_vibration(int side, float al, float fl, float ah, float fh);
void input_hd_permit(int on);
void input_hd_set_enabled(int on);
int input_hd_active(void);
const char *input_hd_status(void);
void input_hd_pad_info(uint32_t *dev_mask, int *link, char *name, size_t name_cap);
void input_hd_test_rumble(void);

// Motion (TOTK_MOTION=0 turns it off, live). input_motion_start starts the sensor thread once: every 4 ms it reads the
// gamepad's gyro and accelerometer (when it has them) and feeds motion_global(). Callable from any thread.
void input_motion_start(void);
// TOTK_MOTION is not "0" (a live setting: read again when cfg_version changes). Off: the sensor reads at rest.
int input_motion_enabled(void);
// The Controls tab's Calibrate gyro row: start a bias measurement on the open gamepad (starts the sensor thread when
// the game has not yet). Callable from any thread.
void input_motion_calibrate(void);
// What the Calibrate gyro row shows (MOTION_CALIB_*): NONE no bias for this controller, COLLECTING, DONE a bias in
// effect (measured in this run or loaded from totk.ini), FAILED the last attempt got no samples and no bias is in
// effect, MOVED the last attempt was rejected because the controller moved. pad receives the name of the controller the
// bias belongs to (empty when none), copied so the caller does not read a buffer another thread may be rewriting.
enum { MOTION_CALIB_NONE, MOTION_CALIB_COLLECTING, MOTION_CALIB_DONE, MOTION_CALIB_FAILED, MOTION_CALIB_MOVED };
int input_motion_calib_state(char *pad, size_t cap);
// The bias's own switch (gyro_calibration, live). Off: no collection, the fusion takes the raw gyro, and the row's
// state reads as before any calibration while the saved keys stay in totk.ini.
int input_gyro_calibration_enabled(void);
// The fusion's own read of the same switch (motion_fusion.c); input.c reaches it for the row's state.
int motion_calibration_enabled(void);
// The drift tracker's switch (gyro_auto_bias, live): the drift left after calibration, learned while the controller
// lies still, is subtracted too.
int motion_auto_bias_enabled(void);
// SDL sensor values (accelerometer m/s^2, gyro rad/s, SDL gamepad axes) to the Switch controller frame motion_feed
// takes (acceleration in G as gravity reads, rotation rad/s). The mapping is documented in input_win.c.
void input_motion_axes(const float sdl_acc[3], const float sdl_gyro[3], double acc_g[3], double gyro[3]);

// motion_fusion.c: nn::hid::SixAxisSensorState and the sensor fusion that produces it.
typedef struct {
    int64_t delta_ns, sampling;
    float acc[3], gyro[3], angle[3], dir[9];   // G, revolutions/s, revolutions, controller axes in the reference frame
    uint32_t attributes, reserved;             // bit 0 connected
} MotionState;
_Static_assert(sizeof(MotionState) == 0x60, "SixAxisSensorState ABI");
typedef struct MotionFusion MotionFusion;
MotionFusion *motion_new(void);
MotionFusion *motion_global(void);   // the gamepad's, fed by input_win.c
void motion_feed(MotionFusion *m, const double acc_g[3], const double gyro_rad_s[3], uint64_t now_ns);
int motion_read(MotionFusion *m, MotionState *out, int max, uint64_t now_ns);   // newest first; 0 = none in 200 ms
void motion_restart(MotionFusion *m);   // angle and direction start over at the next sample
// Start a bias measurement at now_ns: samples while the controller rests, then the bias or a rejection (MOTION_CALIB_*).
// pad is the controller's identity, written to totk.ini with the bias.
void motion_calibrate_start(MotionFusion *m, const char *pad, uint64_t now_ns);
int motion_calib_poll(MotionFusion *m, uint64_t now_ns);   // MOTION_CALIB_*; ends an attempt whose samples stopped
void motion_bias_load(MotionFusion *m);    // take the bias from totk.ini (TOTK_GYRO_BIAS_*)
void motion_bias_reset(MotionFusion *m);   // no bias and no attempt (another controller)
