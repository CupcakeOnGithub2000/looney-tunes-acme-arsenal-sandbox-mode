# Controls

The game sees every input device as an Xbox 360 controller, so menus, button
prompts and split-screen work as they do on the console.

## Controllers

Plug in and play, before or while the game runs. Supported through SDL2:
Xbox 360, Xbox One/Series, PlayStation 3/4/5, Switch Pro, Joy-Con pairs,
8BitDo, Steam Controller and most other pads (SDL's controller database
maps their buttons onto the Xbox layout).

- Controllers take **players 1–4** in the order they connect. A controller
  that is unplugged frees its slot; the other players keep theirs.
- **Rumble** works on every pad that has motors.
- PlayStation and Switch pads use the Xbox layout by position: Cross/B = A,
  Circle/A = B, Square/Y = X, Triangle/X = Y.

## Keyboard & mouse

Keyboard & mouse act as player 1's controller (change `user_index` in
`config/input.toml` for another player). They can be used together with a
controller in the same slot: buttons from both count, and each stick follows
whichever device moves it further.

| Action (Xbox button) | Default |
|---|---|
| Move (left stick) | W A S D |
| Walk (half-speed stick) | hold Left Alt |
| Camera / aim (right stick) | mouse, or I J K L |
| Jump (A) | Space |
| B | Left Ctrl or C |
| X | E |
| Y | R |
| Fire (RT) | left mouse button |
| Aim / secondary (LT) | right mouse button |
| LB / RB (cycle weapons) | Q / F, or mouse wheel up / down |
| Left stick click | Left Shift |
| Right stick click | middle mouse button or V |
| D-pad | arrow keys, or 1 2 3 4 (up, down, left, right) |
| Start (pause) | Esc or Enter |
| Back | Tab |

Which in-game action each Xbox button performs is up to the game; the table
shows the usual ones for a third-person shooter.

Window keys (not rebindable):

| Key | Does |
|---|---|
| F1 | release the mouse cursor / capture it again |
| click in the window | capture the mouse (the click itself is not sent to the game) |
| F11 or Alt+Enter | toggle fullscreen |

The mouse is released automatically when the window loses focus. While the
window is unfocused, keyboard & mouse send nothing, but player 1 stays
connected so the game does not pause with "controller disconnected".

## Rebinding

Edit `config/input.toml`. Each control takes one input or a list:

```toml
[bindings]
a  = ["Space", "Mouse X1"]
rb = "Wheel Down"
ls_up = ["W", "Up"]
```

- Keys use SDL key names: `"A"`–`"Z"`, `"0"`–`"9"`, `"Space"`, `"Return"`,
  `"Escape"`, `"Tab"`, `"Backspace"`, `"Left Shift"`, `"Right Shift"`,
  `"Left Ctrl"`, `"Right Ctrl"`, `"Left Alt"`, `"Right Alt"`, `"Up"`, `"Down"`,
  `"Left"`, `"Right"`, `"F2"`–`"F12"`, `"Keypad 0"`–`"Keypad 9"`, `"Keypad Enter"`.
- Mouse: `"Mouse Left"`, `"Mouse Right"`, `"Mouse Middle"`, `"Mouse X1"`,
  `"Mouse X2"`, `"Wheel Up"`, `"Wheel Down"`.
- Controls: `a b x y lb rb lt rt start back lthumb rthumb dpad_up dpad_down
  dpad_left dpad_right ls_up ls_down ls_left ls_right rs_up rs_down rs_left
  rs_right`.
- A control you leave out keeps its default. Unknown names are reported in
  the log at start-up and ignored.

Mouse settings, in `[keyboard_mouse]`:

| Setting | Default | |
|---|---|---|
| `enabled` | `true` | `false` turns keyboard & mouse off |
| `user_index` | `0` | player slot (0–3) |
| `mouse_look` | `true` | mouse motion drives the right stick |
| `mouse_sensitivity` | `1.0` | at 1.0, about 1200 px/s of motion is a full stick push |
| `invert_y` | `false` | |
| `capture_mouse` | `true` | hide and lock the cursor while playing |
| `walk_keys`, `walk_scale` | `["Left Alt"]`, `0.5` | hold to move at partial speed |

Use another bindings file with `--input-config <path>`.

## Good to know

- Mouse look goes through the game's right-stick handling, so the game's own
  stick acceleration and aim assist apply. If aiming feels sluggish, raise
  `mouse_sensitivity`.
- `--headless` runs with no window. Only controllers work then.
