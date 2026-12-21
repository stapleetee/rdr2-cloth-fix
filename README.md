# RDR2 High-FPS Cloth Fix

In Red Dead Redemption 2 (PC), cloth physics depends on the frame rate. Above 30 FPS, coats, straps and
horse manes hang limp and move less. This mod makes cloth behave at any frame rate the way it
does at 30 FPS, and keeps its motion smooth.

Tested with RDR2 1.0.1491.50 (Steam), story mode. Do not use it in Red Dead Online.

## Install
1. You need an ASI loader (for example Ultimate ASI Loader as `dinput8.dll`, or ScriptHookRDR2's loader).
2. Download the zip from the Releases page and copy `ClothFix.asi` and `ClothFix.ini` into the game folder (next to `RDR2.exe`).
3. Start the game. `ClothFix.log` in the game folder should say `installed`. The log is overwritten at every game start.

**F8** toggles the fix in game: a high beep means on, a low beep means off (vanilla). If F8 clashes with a trainer or another mod, set `ToggleModifier=ctrl` (Ctrl+F8) or `alt` (Alt+F8), or pick another key, in the INI.

## Uninstall
Delete `ClothFix.asi`, `ClothFix.ini` and `ClothFix.log` from the game folder.

## Compatibility
- **Not compatible with "Saint Denis Police Uniform and John's Coat Physics Fix"** (LML mod). Its replacement
  cloth file (1.00) makes Arthur's winter and Montana coats very stiff together with ClothFix. Use ClothFix without it.
- Other mods that replace clothing or cloth files (`.yld`) change how that cloth behaves. ClothFix only changes how
  often cloth is simulated, so such mods can look different than their authors intended.
- Used during development together with ScriptHookRDR2, Lenny's Mod Loader (vfs.asi), OptiScaler (FSR upscaling only),
  TPU Shader Loader and Catalogue Improvements without problems.
- Tested only on the Steam version 1.0.1491.50 with an AMD GPU on DirectX 12. The mod changes no graphics code, but
  Vulkan, NVIDIA and the Rockstar Launcher / Epic versions have not been tested.
- **Other game versions:** the mod does not refuse to run, but `ClothFix.log` warns when the game version is not the
  tested one. If its game code patterns are missing or ambiguous it stays off (`not installed`). If they still match
  but the game changed its internal data layout, the game can crash: then remove `ClothFix.asi`. Your call.
- Below 30 FPS the game already behaves like vanilla at that frame rate; the mod cannot add physics steps.

## Settings (`ClothFix.ini`)
| Key | Default | Meaning |
|---|---|---|
| Enabled | 1 | Fix on at startup |
| RefHz | 30 | Cloth physics steps per second (30 = the game's look at 30 FPS) |
| Interpolation | 1 | Blend smoothly between physics steps. 0 = cloth moves in RefHz steps |
| InterpolateCharacter | 1 | Blend character cloth (clothes, horse manes). With 0, clothes still follow the body on every frame, only their swing moves in steps |
| SmoothWorldCloth | 1 | Blend world cloth (gun straps, gear, tents) on the frames where the game skips its simulation |
| BlendLead | 0.5 | Horse manes and world cloth only: 0 = one step behind, 1 = predicts ahead. Clothes always blend one step behind |
| HoldCorrection | 1 | Run the game's per-frame cloth correction only with physics steps (prevents jitter) |
| HoldOther | 0 | World cloth (tents, flags, gun straps, gear): 0 = game's own rate, wagon covers on every frame; 1 = all held to RefHz; 2 = all but static cloth held. Horse manes are character cloth and always get the fix |
| ToggleKey | 119 (F8) | In-game toggle key, 0 = none |
| ToggleModifier | none | Optional key held with ToggleKey: none, alt, ctrl or shift |
| LogStats | 0 (1 in the beta INI) | Write statistics to the log every 10 s |

## How it works
The game simulates every cloth piece once per rendered frame with a fixed step, so at 120 FPS
cloth gets four times as many steps per second as at 30 FPS. The mod lets each cloth piece
simulate only 30 times per second. On the frames in between, the game's cloth job still runs
(so the two render copies stay in sync), but the simulation and its per-frame correction are skipped.
Clothes of people (coats, bandanas, dresses) are drawn every frame as the body's current pose plus the cloth's
offset from the body, blended between the last two physics steps, so they follow the body smoothly and never
clip in steps. The light normals are rebuilt from the shown shape with the game's own function. Physics never works
with the shown shape: the real state is put back before the game's next cloth job, also when the fix is turned off or
slow motion starts. Each piece's owner (player, NPC, horse, other animal) is read from the game; horse manes and other
animal cloth get a plain blend of the last two shapes instead, which does not shimmer.
World cloth (gun straps, gear, tents, flags) keeps the game's own rate, which is already only
every few frames; on the frames in between the mod blends it. The ends of a gun strap, which the game attaches
to the weapon on every frame, are left exactly where the game puts them. Wagon covers are simulated on every frame
instead, so they keep up with the wagon's wobbling hoops and do not clip through the wood.
Slow motion (Dead Eye etc.) is left to the game.
The game code locations are found by byte patterns that must match exactly once. If one of the seven required ones is
missing or ambiguous, the log says `not installed` and the game runs unmodified. The optional ones (strap smoothing and
wagon covers, body display, normals, owner lookup) only switch off their own part, which the log also says.

## Building
Release: `x86_64-w64-mingw32-gcc -O2 -shared -s -static-libgcc -o ClothFix.asi src/clothfix.c -lversion`, ship it with `src/ClothFix.ini`.

Test build (per-piece statistics in the log): add `-DCLOTHFIX_DEV`. Hot-load plugin for DiagLoader (test builds only):
add `-DCLOTHFIX_DEV -DCLOTHFIX_HOT -Itools/diagloader`, output `ClothFixHot.dll`.

`tools/` has the developer tools (GfxDiag diagnostics, DiagLoader hot-load), see `tools/README.md`. Changes: CHANGELOG.md.

## Credits
Thanks to the people behind these projects. ClothFix uses no code from them, but making it would have been much harder without:
- [x64dbg](https://github.com/x64dbg/x64dbg): the game exe is encrypted on disk, so the cloth code could only be read from a memory dump made with x64dbg.
- [rage-parser-dumps](https://github.com/alexguirre/rage-parser-dumps) by alexguirre: names and layout of the game's cloth structures for the exact game build, which pointed the way to the cloth code.
