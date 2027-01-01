Looney Tunes: Acme Arsenal - PC (static recompilation, Windows x64)
===================================================================

This package does NOT include the game. You need your own copy of
Looney Tunes: Acme Arsenal for Xbox 360 (title ID 575207D2), dumped from
your disc as an .iso image or extracted to a folder.

1. Install the game: drag your .iso (or the extracted disc folder) onto
   install-game.bat. It checks that the disc really is Acme Arsenal before
   copying anything.

2. Play: double-click play.bat.
       play.bat --fullscreen    fullscreen (F11 or Alt+Enter toggles)
       play.bat --sandbox       sandbox mode: pick a stage and a character

Needs Windows 10 or 11, 64-bit, and a CPU with AVX (2011 or newer).
Nothing else needs installing: the C++ runtime and SDL2 are built in.

Controls
--------
Controllers: plug in and play. Xbox, PlayStation, Switch Pro and most other
pads work, with rumble, and take players 1-4 in the order they connect.

Keyboard & mouse (player 1):
    Move        W A S D           Walk        hold Left Alt
    Camera/aim  mouse             Jump (A)    Space
    Fire (RT)   left click        Aim (LT)    right click
    B           Left Ctrl or C    X / Y       E / R
    LB / RB     Q / F, or the mouse wheel to cycle
    D-pad       arrow keys or 1 2 3 4
    Start       Esc or Enter      Back        Tab
    F1          release / capture the mouse

Rebind anything in config\input.toml. Full details: docs\CONTROLS.md.

Your saves and settings go in userdata\. The game files stay in game\.

Windows SmartScreen may warn about an unrecognised app the first time,
because the executable is not signed: choose "More info" then "Run anyway".
