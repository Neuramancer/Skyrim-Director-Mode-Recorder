# Director Recorder (Director Mode plugin)

SKSE plugin that records camera, actors, bones, faces and scene events to `.jsonl` for the Director Viewer. Recording only; runs standalone.

## Existing features (as of build 18)
- Records camera, actors (position, bones, face data), scene (SexLab) events, hits, deaths and environment events; marker zones with overlay.
- Hotkeys with per-key Shift/Ctrl/Alt: record on/off, place marker, clear markers, scene-move key log, skin dump.
- Skin change watcher and skin dump reports; still corpses stop writing bones; scene sex log.
- Settings panel in the SKSE Menu Framework.

## Version history
### Build 18
- New: Shift/Ctrl/Alt checkboxes sit on their own line under each hotkey (they were hidden in a narrow window before).
- New defaults (applied once): Shift+R record, Shift+N place marker, Alt+N clear markers.
### Build 17
- Still corpses stop writing bones; scene sex log. (Earlier builds: modifier hotkeys, key capture fix, skin watcher.)
### Planned
- Build 19: write `.dmz` directly in small blocks.
