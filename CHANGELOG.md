# Changelog

Test builds (0.x) were made in an interactive session with in-game testing after each step.

## 1.6 (2026-12-22)
Summary of the 1.6 betas (changes since 1.5-beta2):
- Body display: clothes and horse manes are drawn every frame on the body's current pose plus their blended offset
  from it. Fixes the steppy winter coat opening, coats stepping where they touch the holster, bandana clipping and
  mane bases trailing the neck. Normals are rebuilt from the shown shape, so lighting no longer pops at each step.
- Gun strap ends stay on the gun; the rest of the strap is still smoothed.
- Wagon covers are simulated on every frame and no longer clip through the hoops and rails on bumps.
- Safer state handling around F8, Dead Eye and cloth that leaves use; all 2048 blend buffers usable.
- Code cleanup: unused modes, probes, test keys and the owner lookup removed. `PinFollow` and `PinLineShape` are gone
  from the INI, `BlendLead` applies to world cloth only, `LogStats` is off by default.
- README: the "not compatible with Saint Denis Police Uniform and John's Coat Physics Fix" note is removed. The stiff
  coats it described also happen rarely in the unmodded game (reloading the outfit fixes them), so they were not
  caused by that mod together with ClothFix.

## 1.6-beta5 (2026-12-22)
- Horse manes are drawn like clothes (body display): the base of the mane stays on the neck when the horse turns or
  moves its head. With the plain blend it trailed the neck by up to a physics step, stretched and then snapped back.
  The shimmer that body display once caused on manes was the lighting pop fixed in 1.6-beta1 (normals rebuild).
- The owner lookup (player, NPC, horse) is removed: with manes drawn like clothes it no longer decided anything.
  Five fewer code patterns and no reads of the game's ped tables. `BlendLead` now applies to world cloth only.

## 1.6-beta4 (2026-12-22)
- Cleanup of the wagon cover code and its comments, INI and README; cloth motion is the same as in beta3. Whether a
  cover gets its extra simulations is now decided per piece instead of by a flag shared by all cloth.

## 1.6-beta3 (2026-12-22)
- Wagon covers no longer clip through the wooden hoops and rails on bumps. The cover hangs on hoop bones that wobble
  on every frame, but the game simulates it only about 60 times a second, so above 60 fps it trailed them by a frame.
  It is now simulated on every frame, as at 30 fps. Gun straps keep the game's rate plus smoothing.

## 1.6-beta2 (2026-12-22)
- Fix: after Dead Eye, F8 off and on, or cloth that was out of use for a moment, horse manes and straps no longer
  blend in their old shape for one physics step.
- Fix: turning the fix off (F8) or entering slow motion hands the game the real physics state instead of the shown
  shape, so the cloth no longer gets a small jolt.
- Fix: `Interpolation` and `InterpolateCharacter` work for people's clothes again. `BlendLead` is documented as what
  it is: for horse manes and world cloth.
- Fix: all 2048 blend buffers can be used (only 575 were reachable), for busy towns.
- If game code is missing (other game versions), clothes that can't be smoothed run at the game's rate instead of in
  visible steps, and a failed install undoes its patches.
- Cleanup: about 400 lines of unused modes, probes and test keys removed. `-DCLOTHFIX_DEV` now only adds per-piece
  statistics. The render copy hook is gone. With default settings the cloth motion is the same as in beta1.

## 1.6-beta1 (2026-12-21)
- Gun straps: the game re-attaches a strap's ends to the weapon on every frame, also on frames where it skips the
  strap simulation. Those points are now left exactly where the game puts them (they were blended like loose
  cloth, which pulled the ends off the gun); the rest of the strap is still smoothed.
- `PinFollow` and `PinLineShape` are gone from the INI: body display and the owner lookup replace them.
- Body display for people's cloth (coats, bandanas): the 30 Hz simulation is never changed. Each frame the cloth
  is drawn as the body's current pose plus the blended offset between the last two physics steps, and the real
  simulation state is put back before the game simulates again. Fixes the steppy winter coat opening, coat parts
  pressed on the holster stepping at 30 Hz when turning, and bandana clipping.
- Owner lookup: each character cloth piece is matched to its owner (player, NPC, horse or other animal) from the
  game's own data. Horse and animal cloth (manes) keep the plain blending, which does not shimmer.
- Blend progress comes from the scheduler's step credit (exact phase to the next step); the old formula stopped
  short or overshot when the step interval changed, so the cloth jumped at the step.
- Normals are rebuilt from the shown cloth with the game's own function, so lighting no longer pops at each
  30 Hz step (winter coat shimmer against the leg).

## 1.5-beta2 (2026-12-16)
- Pin follow: cloth parts pinned to the body (collars, bandanas, coat shoulders) follow the body every frame and only
  the free swing runs at 30 Hz, so bandanas no longer clip into the face. The pinned vertices are read from the game's
  cloth data (new `PinFollow`, default 1). Horse manes, whose pins lie on a line, keep the 1.4 blending (`PinLineShape`).
- Safety for other game versions: the log warns when the game version is not the tested 1.0.1491.50 (the mod still
  runs); every code pattern must match exactly once, otherwise the mod stays off; the two hand-written entry hooks
  realign the stack themselves; the startup wait for the game's code is a cheap probe and ends after 2 minutes.
- Log for bug reports: game exe version, size, PE time and store files at startup, and where each code pattern
  matched (or that it was missing or ambiguous). The version warning is in the log only: nothing on screen.
- README: compatibility section (not compatible with "Saint Denis Police Uniform and John's Coat Physics Fix"),
  fresh INI with all keys, no F11 anywhere.

## 1.4 (2026-12-14)
- World cloth smoothing: the game simulates gun straps, gear and tents only every few frames; on the frames
  in between the cloth is now blended toward its newest state (new `SmoothWorldCloth`, default 1,
  replaces `InterpolateOther`).
- Housekeeping: one source for release and test builds (`-DCLOTHFIX_DEV`), removed unused leftovers
  (frame-time pattern, dead fields), blend buffer table 512 -> 2048 (towns have ~300 cloth pieces),
  the toggle key only reacts while the game window is in front, more log counters.

## 1.3 (2026-12-09)
- World cloth (gun straps, gear, tents, flags) now runs at the game's own rate by default (`HoldOther=0`).
  Testing showed horse manes are character cloth, so they stay on the fix (30 Hz with smoothing) together
  with the player's coat.

## 1.2 (2026-12-09)
- Fix: world cloth the game simulates only every few frames (gun straps etc.) updated at 2-4 FPS, because the
  mod's 30 Hz steps and the game's own frame skipping beat against each other. A step the game skips is now
  carried over to the next frame where the game really simulates.

## 1.1 (2026-12-09)
- World cloth split by the game's cloth type: horse manes and other cloth on moving things are held to
  30 Hz, tents, flags and awnings run at the game's own rate (new `HoldOther`, default 2).
- Safety: smoothing buffers are recycled, and offsets are only written when the cloth data still matches
  what the mod last wrote (fixes possible memory corruption when the game reuses cloth memory).
- Scheduler gives each piece 30 steps/s from real elapsed time, so cloth the game updates less often
  keeps its own rate.

## 1.0 (2026-12-08)
- Cleanup release: FixedRate holding of the cloth simulation at 30 Hz, interpolation between steps,
  per-frame body correction held to physics steps, F8 toggle with optional modifier, INI, README.

## Test builds
- 0.1–0.5: scaling the step/damping/solver constants by frame time. Changed the look but never matched 30 FPS.
- 0.6–0.7: skipping whole cloth jobs per instance at 30 Hz. Exact timing but ghosting (render double buffer).
- 0.8–0.10: holding only the simulation call on both cloth paths. 0.10 = first build that looked like 30 FPS.
- 0.11–0.14: interpolation. 0.14 applies the blend as an offset over the game's per-frame changes.
- 0.15–0.19: jitter hunt with a write watcher. 0.19 holds the per-frame correction too: jitter gone.
- 0.20–0.25: tent/camp cloth regression. 0.25 leaves world cloth at the game's rate.
- 0.26–0.28: cloth type detection (manes held again), Valentine crash hardening.
