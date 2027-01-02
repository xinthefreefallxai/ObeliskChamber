# Play settings in `controls.ini`

Part of the [configuration reference](../CONFIG.md), which has the lookup order, the ini and environment variable rules, and what the Kind column means. A key keeps its ini section whatever topic it is listed under.

These keys are in `controls.ini` (the play settings file), not in ObeliskChamber.ini.

## Menu keys and aliases in `controls.ini`

The menus write some choices to `controls.ini` under another name; at start the runtime turns each into the ini key. A key set in `ObeliskChamber.ini` or the environment wins over its alias.

| `controls.ini` key | Same as |
|---|---|
| `[display] fast_gpu_memory` | `[nvn] pool_mirror` |
| `[display] fewer_gpu_waits` | `[nvn] pass_barriers` |
| `[display] shader_prewarm` | `[nvn] prewarm` |
| `[display] astc_bc` | `[gfx] astc_bc` |
| `[display] astc_quality` | `[gfx] astc_quality` |
| `[dlss] preset` (`ObeliskChamber.ini`) | `[upscale] dlss_preset` |

## Fortune's Weave keyboard keys (`controls.ini`, `[bindings.*]`)

The factory keys (`games/ObeliskChamber/ObeliskChamber_game.cpp`, `kFactoryKeys`). Each one drives a Switch button or stick through the `[switch]` table; the stick keys push it all the way (two at once give a full diagonal). All of them are in `[bindings.all]`: the fefw module has no menu or play detection, so play mode's context stays `menu` and `[bindings.all]` is what applies everywhere.

| Input | Action | Switch |
|---|---|---|
| `W` `S` `A` `D` | `move_forward` `move_back` `move_left` `move_right` | Left stick |
| `Up` `Down` `Left` `Right`, `I` `K` `J` `L` | `look_up` `look_down` `look_left` `look_right` | Right stick |
| `Return`, `Space`, `Keypad Enter` | `btn_a` | A |
| `Escape`, `Backspace` | `btn_b` | B |
| `R` | `btn_x` | X |
| `F` | `btn_y` | Y |
| `Q` / `E` | `btn_l` / `btn_r` | L / R |
| `Z` / `C` | `btn_zl` / `btn_zr` | ZL / ZR |
| `Tab` | `btn_plus` | + |
| `M` | `btn_minus` | - |
| `1` `2` `3` `4`, `Keypad 8` `Keypad 2` `Keypad 4` `Keypad 6` | `dpad_up` `dpad_down` `dpad_left` `dpad_right` | D-pad |
| `V` / `B` | `btn_lstick` / `btn_rstick` | Stick clicks |

None of them is a runtime key: `F1` (the settings overlay, `[gfx] overlay_key`), `F8` (the Mods window, `[gfx] mods_key`), `F2` (`[fps] key`), `F12` (`[screenshot] key`) and `Alt+Enter` (full screen) are handled before the bindings. The keyboard prompts (`[prompts] style` `keyboard`, or `auto` after a key press) show the first key listed for a button: Enter for A, Esc for B, Tab for +. **F1 > Controls > Keyboard** lists the keys in use.

While the game's on-screen keyboard is open, it takes every key with either 3D renderer. The frame counter (`F2`), screenshot (`F12`) and RenderDoc capture shortcuts do nothing until it closes.

Defaults revision 1 added these keys. Before it the fefw module had no factory keys, and the `controls.ini` it wrote has empty `[bindings.*]` sections at `defaults_rev = 0`, so at the next start every key above that the file does not bind in `[bindings.all]` is added (see `[meta] defaults_rev` below), the old file is kept as `controls.ini.bak`, and the log says `controls.ini updated to defaults revision 1 (added: ...)`. A key a player bound themselves keeps their action. A file with no `[bindings.*]` section at all uses the factory keys as they are.

## Controller sticks (`controls.ini`, `[pad]`)

`[pad] deadzone`, default `0.10`, range `0` to `0.5`: the dead zone of the left stick (movement). Before the right stick got its own key, this was the only stick dead zone.

`[pad] stick_max`, default `1.0`, range `0.5` to `1.0`: how far the left stick must be pushed to count as fully pushed, as a fraction of its travel. At `1.0` nothing changes. Some pads (a worn DualSense, for one) top out at 0.9 to 0.97 of the range, so the game never sees a full push and the character moves slower than with the keyboard; lowering this to about `0.9` fixes that. The travel between `deadzone` and `stick_max` is rescaled to 0..1.

`[pad] right_deadzone`, default `0.10`, range `0` to `0.5`: the dead zone of the right stick (looking). A file with `deadzone` but no `right_deadzone` gives the right stick the value of `deadzone` when read. The next save writes both keys.

`[pad] invert_y`, default `0`: flips the right stick's vertical axis in play, so pushing up looks down. Menus and the map keep the stick as it is. It adds to the game's own invert option in its controls menu, so with both on, looking is back to normal.

`[pad] look_sens`, default `1`, range `0.25` to `3`: multiplies the right stick's deflection in play. Below 1, the top turn speed is lower. Above 1, it is reached sooner. Like `invert_y`, it applies in play only.

## Window modes and the picture (`controls.ini`, `[display]`)

`window_mode` is `windowed`, `borderless` or `exclusive`. Borderless covers the display at its desktop mode. Exclusive asks Windows for the desktop mode. If the display refuses (a remote or locked session, some drivers), the game logs "window mode 'exclusive' was refused" and uses borderless instead. The setting in the file stays as it was. Alt+Enter and the F1 page switch modes while playing.

`keep_aspect`, default `1`, preserves the output aspect ratio, including ultrawide, and adds black bars where needed. Set it to `0` to stretch the picture to fill the window. The picture and mouse coordinates update together without a restart.

The game's picture size (internal resolution) is fixed when the game starts. It is the size of the window or screen at that moment, unless `render_width` and `render_height`, or `render_scale`, are set. Start in `borderless` on a 4K screen and the game renders at 3840x2160. Start windowed and press Alt+Enter, and the picture keeps the window's size and is scaled up, with bars when `keep_aspect = 1`. For a sharp full-screen picture, set the window mode before starting (the launcher does this), or set `render_width` and `render_height`.

`aspect`, default `auto`: the shape of the 3D view and the HUD. `auto` takes the window's shape at start (or the shape of `render_width` x `render_height` when both are set); `16:9`, `21:9`, `32:9`, `16:10` (any `W:H`) or a number from 1.0 to 5.0 forces one. Pokopia: on any shape but 16:9 the game's targets get that shape (1080 high when wider, 1920 wide when narrower, then `render_scale` on top), the 3D view is Hor+ (the game's vertical FOV, a wider horizontal one; narrower shapes keep the 16:9 width and show more above and below) and the menus and HUD stay 16:9, centred. `aspect = 16:9` keeps the 16:9 picture with bars. The log line `pkp: aspect ...` gives the size used, and the first widened camera logs its vertical and horizontal FOV.

On a picture narrower than 16:9 (16:10, 3:2, 4:3), the HUD and the menus keep their full 16:9 width and show more above and below. Wider pictures keep the HUD at 16:9 in the middle, as before.

The frame rate counter (`[fps] corner`) defaults to `top_left`. The bottom corners overlap the menu prompts and the title screen's copyright line.

## Screenshot key (`controls.ini`, `[screenshot]`)

`[screenshot] key`, default `F12`: a keyboard key (an SDL key name such as `F12` or `F11`), or `none` for no key. The next frame shown is saved as a PNG in the `screenshots` folder next to the exe, named `ObeliskChamber_<date>_<time>.png`, and a notice says so once the file is written (the runtime's own notices are left out of screenshots, so it is in neither that picture nor the next). With HDR output the PNG is the picture clipped to SDR, with no HDR map or PFM beside it. The key never reaches the game. It is ignored while it is also the menu's, the Mods window's, RenderDoc's or the frame rate counter's key (`[gfx] overlay_key`, `mods_key`, `renderdoc_key`, `[fps] key`), which keep it. A game action bound to the same key in `[bindings.*]` no longer fires; the log warns about both at start. The PNG is written after the frame, so presses can follow each other; while another screenshot (a test script's, a mod's or a developer capture) waits to be taken, or four of the key's files are still being written, a press takes none and the log says so. The frame rate counter follows `[fps] in_screenshots` (off: not in the picture); the F1 menu and notices on screen are in it. **F1 > Display > Screenshots** turns the key on (F12) or off, live; another key is set here in `controls.ini`. Steam's overlay also uses F12 for screenshots: pick another key, or none, to get one picture per press.
