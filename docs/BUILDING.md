# Building it yourself

These are notes, not a one-click script. The build scripts were made for one Windows computer, so change the paths at the top first.

Not in this repository, because it is generated from the game and is not ours to share:

- the converted game code (`source/ps2xRuntime/src/runner/`, `ps2_recompiled_functions.h`, `ps2_recompiled_stubs.h`)
- its Android function table (`source/ps2xRuntime/src/android/fnr3_function_runs.cpp`)
- the converted graphics programs (`source/ps2xRuntime/src/lib/vu/ps2_vu1_fnr3_tables.inc` and `ps2_vu1_fnr3_units.inc`)

Steps:

1. Copy `SLUS_213.83` from your own USA disc.
2. Build the recompiler in `source/` (see `source/README.md`).
3. Set the paths in `tools/fnr3.toml` and run `ps2_recomp fnr3.toml`. Put the result in `source/ps2xRuntime/src/runner/`, next to `fnr3_cdvd_overrides.cpp`.
4. Create the function table and the graphics programs listed above. The generator for the graphics programs is in `tools/vu1/` (adapted from Gitaroo Man Native). It needs dumps of the programs, made by running with `PS2X_VU1_CENSUS` set. These steps are not cleaned up for release yet.
5. Run `tools/build_native.bat`, then `tools/build_apk.bat` with your own signing key.
