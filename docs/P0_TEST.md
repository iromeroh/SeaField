# P0 in-game test: dive prototype + diagnostics

## Install (game closed)

```
cmd.exe /d /c C:\shared\Starfield\player_diving\build_windows.cmd     (already built)
python C:\shared\Starfield\player_diving\tools\deploy.py
```

This copies `PlayerDiving.dll` and, only if it doesn't exist yet, `PlayerDiving.ini` to `Data\SFSE\Plugins`. Log:
`Documents\My Games\Starfield\SFSE\Logs\PlayerDiving.log`. At start it must say `Swim hooks installed` and
`PlayerDiving loaded (dive control on, diagnostics on)`.

## Test

Any deep water works (an ocean coast, or a deep lake). Swim out until your feet don't touch the bottom.

1. **Vanilla baseline (10 s)**: just float. The log shows one `[swim]` line per second. This records the float
   line (depth about 1.2), the flags and the state id without any input.
2. **Dive**: hold `C`. You should sink at about 2 m/s. Release: slow drift up (0.15 m/s).
3. **Rise**: hold `Space` underwater: up at 2.5 m/s, then back to normal surface swimming.
4. **Pitch**: swim forward while looking down past ~25 degrees, then look up.
5. **Bottom**: dive to the bottom and walk/swim along it. Note any snapping, rubber-banding, being thrown out of
   the water, or the swim animation stopping.
6. **Camera**: when your head goes under, does the screen get the underwater look (fog/tint), or does it stay as
   if above water?

Report: what happened in 2-6, roughly how deep you got, and the log (or just its `[swim]` lines).

If something misbehaves, set `enabled = false` in `PlayerDiving.ini` (vanilla swimming, logging stays) and send
that log too.
