# TotK Recomp — HD Rumble & DualSense Haptics (Experimental)

An experimental fork of [TotK Recomp](https://github.com/valentderah/totk-pc-recomp) adding native [RenHDrum](https://github.com/trzz1214/RenHDrum) v0.7.1 HD Rumble, audio-driven DualSense VCM haptics, game-reactive adaptive triggers, and controller speaker routing.

> [!NOTE]
> **Work in progress / AI-assisted.** These changes are pending and under active testing. Please do not report issues from this fork to upstream TotK Recomp or RenHDrum.
>
> **No game files are included.** You need your own legally obtained copy of *The Legend of Zelda: Tears of the Kingdom*.

## What this fork adds

### Authentic HD Rumble (RenHDrum v0.7.1)
Integrates `renhdrum.dll` / `librenhdrum.so` for native Switch HD Rumble translation and controller-specific haptics (`hd_rumble = 1` by default, with live fallback to built-in two-motor rumble):
- **Nintendo Switch Pro Controller** (USB and Bluetooth)
- **Nintendo Switch 2 Pro Controller** (USB, experimental HD Rumble 2)
- **Sony DualSense** (VCM HD Haptics, adaptive triggers, and controller speaker)
- **Xbox One S** (impulse triggers)
- **Steam Controller (2026)** (experimental grip HD Rumble)

### DualSense Enhanced Haptics (`haptics_mode`)
Switchable live in the in-game Controls menu (F1) or `totk.ini`:
- **`extended` (default):** Enables custom adaptive trigger profiles, audio-driven VCM haptic overlays, and controller speaker routing.
- **`vanilla`:** Uses only the game's native Switch HD Rumble packets, with no custom adaptive triggers or VCM overlays.

### Game-Reactive Adaptive Triggers
Reads Link's action state and Zonai shield device audio cues to drive DualSense L2/R2 resistance and feedback:
- **Bow draw (R2)** and **Shield / Guard (L2)*
- Automatically relaxes triggers during **menus** and **dialogue**

### Audio-Driven VCM Haptics & Sound Classification
Classifies TotK's in-game sound effects (`WEAPON`, `HIT`, `PICKUP`, `UI`, `DEVICE`, `ALERT`) in the audio mixer to drive DualSense VCM haptics alongside native Switch HD Rumble packets.

### Controller Speaker Routing (`speaker_routing`)
Available when HD Rumble and Extended Haptics are active (switchable live):
- **`both` (Game + Controller, default):** Plays routed effects—such as Purah Pad, Zonai abilities (Ultrahand, Fuse, Recall, Ascend, Autobuild), and low-battery alerts—on both game audio and the controller speaker.
- **`controller` (Controller Only):** Sends routed effects exclusively to the controller speaker, automatically falling back to game audio if headphones are connected or speaker volume is `0`.
- **`game` (Game Only):** Keeps all audio on the main game output.

### In-Game Controls Menu
The F1 Controls menu adds live controls for HD Rumble, Haptics Mode, Speaker Routing, Rumble Type (Standard / HD / HD+), DualSense trigger and VCM options, and a live haptic test. Controller tuning is stored in `renhdrum.ini` and `totk.ini`.

## Credits & Licenses

- **[TotK Recomp](https://github.com/valentderah/totk-pc-recomp)** — upstream static recompilation project (MIT)
- **DualSense adaptive triggers** — originally contributed by [@Midzer00](https://github.com/Midzer00) ([tmateus7/totk-pc-recomp#1](https://github.com/tmateus7/totk-pc-recomp/pull/1)), who established the DualSense adaptive trigger support, configuration integration, and `cfg_probe.c` test foundation later expanded to RenHDrum's game-reactive presets
- **[RenHDrum](https://github.com/trzz1214/RenHDrum)** v0.7.1 by Three-Dola ([@trzz1214](https://github.com/trzz1214)) — HD Rumble and DualSense haptics library (`renhdrum.dll` / `librenhdrum.so`, `runtime/renhdrum.h`), dual-licensed under MIT OR Apache-2.0 (`Copyright (c) 2026 Three-Dola`)
- **RenHDrum TotK integration** by Three-Dola ([@trzz1214](https://github.com/trzz1214)) — game-side bridge (`runtime/renhdrum_recomp_bridge.c` / `.h`), `RenHdcOption` schema driving the F1 **HD Rumble** menu layout, controller speaker sound routing (**HD Haptics+** / `dualsense_game_sounds` and `totk_sound_rules.h`), and reference gameplay trigger hooks (`totk_trigger.c`, including shield impact edges and Zonai Flame Emitter / Cannon feedback)

See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and [LICENSE](LICENSE) for full license details. TotK Recomp is an independent, non-commercial fan project, not affiliated with or endorsed by Nintendo.
