# Director Mode: Recorder

SKSE plugin that records camera, actors, bones, faces and scene events to compact `.dmz` files (one folder per recording) for Director Mode: Viewer and Director Mode: Editor. Recording only; runs standalone.

## Existing features (as of build 37)
- Practical Defeat watcher (build 37): logs when Practical Defeat is stuck and can run the recovery commands itself.
- Settings menu in five pages (build 37; four before);  a copy of the PPA and BJ Physics settings is saved next to each recording (build 35).
- Per-actor attached parts (ovipositors, tentacles, tails, worn meshes) with hidden flag and scale, re-checked every 4 s (build 36).
- Never records while the Editor plays back (shared signal with Director Mode: Editor 0.23+).
- Records camera, actors (position, bones, face data), scene (SexLab) events, hits, deaths and environment events; marker zones with overlay.
- Hotkeys with per-key Shift/Ctrl/Alt: record on/off, place marker, clear markers, scene-move key log, skin dump.
- Skin change watcher and skin dump reports; still corpses stop writing bones; scene sex log.
- Debug equipment report (build 24): buttons in the settings panel list slot, item name and form id of what the player (or the actor under the crosshair) is wearing.
- Settings panel in the SKSE Menu Framework.
- Writes `.dmz` directly (about 80x smaller than `.jsonl`), saved in blocks about every 10 s so a crash loses at most 10 s.
- One folder per recording under `SKSE\DirectorModeRecordings`, holding all parts and a `.log` with only that recording's log lines. Renaming the folder is the easy way to rename a recording; NamePrevRec renames folder, parts and log together.

## Version history
### Build 37
- New Practical Defeat watcher (menu page "Practical Defeat"). Once a second it checks the player's defeated state, combat, whether the PD_DefeatHandler and PD_EventLoop quests are running and at which stage, the PD_Surrendered flag and whether a SexLab scene is running. Every change is written to the log and into the recording as a `pd` event (`state`, `stuck`, `cmd`, `clear`).
- Stuck means: defeated, not in combat, no scene, and either the handler quest is not running (kind 1), or it has sat at an early stage for three times the wait with no event loop (kind 2), or the surrender flag is left set while not defeated (kind 3).
- Automatic fix (on by default, can be switched off): after the wait (default 20 s) it runs `set PD_Surrendered to 0` and `StopCombat`; if still stuck 10 s later it runs `stopquest`, `resetquest`, `startquest` on PD_DefeatHandler, two seconds apart. At most three recoveries every ten minutes. A "Run recovery now" button runs the whole sequence by hand.
- RaceMenu overlay slots (names containing `[Ovl`) are left out of the attached parts list, so it no longer fills up with them. Recordings are named Recorder_build_37.

### Build 36
- Attached parts are now tracked per actor: every "look" line carries an `att` list of meshes and named nodes that are not plain skeleton (ovipositors, tentacles, tails, worn meshes), each with its hidden flag and scale. Scripts show, hide and scale these without any equip event, so the list is re-checked every 4 seconds and a new look line is written when it changes. The Editor 0.30.0 uses it to show and scale the same parts on its stand-ins.

### Build 35
- The settings menu is split into four pages: Recording and names, Hotkeys, Capture detail, Debug and skin.
- Each recording folder now gets a settings_snapshot folder with BJPhysics.json, accurate-penetration.toml and the ppa-override-configs, so a recording keeps the physics settings it was made with.

### Build 34
- Invisible X-marker objects are no longer recorded as props (they produced about a thousand useless lines per recording). Recordings are named Recorder_build_34.

### Build 33
- Fix: starting a recording crashed the game inside interiors (the prop search used the world-wide reference search). It now searches the player's own cell.

### Build 32
- Scene props: objects near you that are not actors (anything spawned, plus furniture and activators within about 4 m) are written as `propdef` (once: base form, name, node names) and `prop` (about 10 times a second: position, rotation, scale; node poses 3 times a second) lines. Log lines "Prop: ..." tell what was found. The build number at the top of the menu is now correct.

### Build 31
- Recording names: old automatic values saved by earlier builds (`Recorder_build_29`, `Editor_build_.24`) are now recognised and replaced by the real Recorder build and Editor version. The menu shows the effective names, a line with the automatic names, and a "Reset to automatic" button. The fields stay editable; your own text still wins.

### Build 30
- Default recording names: prefix = this Recorder build, name = the installed Editor version (read from the Editor's `version.txt`), e.g. `Recorder_build_30_Editor_0.25.2_rec_20261224_141000`. Your own prefix / name still win when set.
- A leftover "playback running" flag from the Editor no longer blocks recording: if the Editor does not answer the stop request within 3 s the flag is cleared and recording starts.

### Build 29
- Takes commands (record, marker, clear markers, skin dump) from the radial menu of Director Mode: Editor 0.24. When the Editor is installed the old keyboard shortcuts are switched off; without it they work as before.

### Build 28
- Recording and Editor playback exclude each other: pressing record while a playback runs stops the playback first (press record again); the Editor stops a running recording before it plays.

### Build 27
- At every zone change (door, new worldspace) every tracked actor's worn gear is written again as a "look" line, so the Editor knows what everyone wears in each place (not stripped, not naked from an earlier save).

### Build 26
- Shift+R (and the other hotkeys) stopped working after Editor playback. The Recorder now reads Shift/Ctrl/Alt straight from the keyboard instead of from its own tracked copy, which could get stuck when another plugin took over input.
- The log now says why a record-key press was ignored ("Record key pressed: mods now ... blocked by menu/pause ...").

### Build 25
- Fixed: with Caps Lock on, the menu text boxes behaved as if Shift were held (typing 2 gave #). Caps Lock no longer acts as Shift there; real Shift still works. US keyboard layout assumed for the digit row and punctuation.

### Build 24
- New debug section "equipment report": two buttons (me / actor under crosshair) write slot, item name, plugin-qualified id and form id for every worn armour slot plus both hands to `SKSE\DirectorModeRecordings\EquipmentReports\equipment_report.txt` and the log. Done in the plugin itself (no Papyrus script or ESP needed), using the same worn-armour lookup, so no inventory search.

### Build 23
- The menu panel now shows "Director Mode: Recorder build 23" at the top, like the Editor.

### Build 22
- New `look` event: for every actor, the first time it is seen and again whenever its equipment changes, the recording now holds what it is wearing (armour, clothing, weapons, ammo as plugin-qualified ids), its default outfit, sex, weight and height. Before this, only equip/unequip changes during the recording were written, so the starting outfit was unknown. The Editor will use it to dress stand-in copies.
- Not yet recorded: RaceMenu/BodySlide/OBody body-morph values (they live in the RaceMenu plugin's own data and need its interface). Planned.

### Build 21
- Renamed: the project is now "Director Mode" with three parts: Director Mode: Recorder (this plugin), Director Mode: Editor and Director Mode: Viewer.
- Changed file names: `DirectorMode_Recorder.dll` (was `DirectorMode.dll`) and log `SKSE\DirectorMode_Recorder.log` (was `DirectorMode.log`). Menu section is "Director Mode: Recorder". The recordings folder `DirectorModeRecordings`, `DirectorModeSettings.ini`, `naming.txt` and `prefix.txt` keep their names, so settings and old recordings carry over.
- New: the log warns if the old `DirectorMode.dll` is still installed (it must be deleted or two recorders run).
- Install: delete the old `DirectorMode.dll` (and `.pdb`) and put in `DirectorMode_Recorder.dll`.
### Build 20
- New: a `place` line at the start of every recording and whenever the cell changes: cell, worldspace (names, editor ids and plugin-qualified ids) and the player position. The Editor uses it to go to the recorded location.
- New: actor lines carry `bq`, the actor's base form as `Plugin.esp|LOCALID`, so spawning keeps working if the load order changes.

### Build 19
- New: recordings are written as `.dmz` (no `.jsonl` any more), lossless. Format is "DMZ2": the Viewer's DMZ1 plus one column for per-sample extras (`pz`, `fp`) so they compress too.
- New: each recording gets its own folder named `[prefix_][name_]rec_STAMP`; long recordings put every part (`_part2`, ...) in that folder.
- New: `<recording>.log` in that folder with the Director Mode log lines from that recording only.
- Changed: NamePrevRec / naming at stop renames the folder and its files.
- Needs zlib (added to vcpkg.json).
### Build 18
- New: Shift/Ctrl/Alt checkboxes sit on their own line under each hotkey (they were hidden in a narrow window before).
- New defaults (applied once): Shift+R record, Shift+N place marker, Alt+N clear markers.
### Build 17
- Still corpses stop writing bones; scene sex log. (Earlier builds: modifier hotkeys, key capture fix, skin watcher.)
### Planned
- Scene metadata recording; voice-line log.

