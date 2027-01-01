# Porting status

Base: OrcaSlicer v2.5.5, branch `unified/main` in `src/`.
Sources: Bambu Studio `bbl/v02.09.02.65`, Orca-Flashforge `flashforge/release_0817` (1.7.15).
Features are ported one by one; the histories are too far apart to merge.

"Missing" below means the setting's name does not occur in Orca's `PrintConfig.cpp`. Some may exist
under another name. Check before porting.

## Done: built and unit-tested on Windows x64 and Linux x64 in CI

- Separate FlashForge and Bambu Lab tabs; "Device (Web)" for other brands
- FlashForge LAN page: `Utils/FlashforgeLan.*`, `GUI/FlashforgeDevicePage.*`, tests in `test_flashforge_lan.cpp`.
  Its main controls were tried on Linux against a simulated AD5X.
- Bambu Lab tab brings up Bambu's agent whichever preset is selected.
- Home page: Bambu Studio's menu (Library, Recently opened, Online Models, MakerLab, Maker's Supply).
  `GUI/BambuWebPane.*` shows MakerWorld's pages and answers what they ask of the app.
  Browsing, searching and the page shown without internet were tried on Linux without an account.
  Not tried: anything signed in, opening a model in the app, MakerLab exports, and all of it on Windows.
- Bambu Lab tab in the look of the FlashForge page, tried on Linux against a simulated P1S.

On a real Creator 5 (2026-12-30), connecting, the light, the camera, and heating the bed and one nozzle work, as
reported by the person at the printer. A multi-colour print sent to it finished without a fault. Pausing, resuming,
stopping and the other controls on the AD5X are not tested on a printer. On a real AD5X (firmware 3.1.9-1.1.1) "Upload and Print" works
with one and with two colours from the material station, and its status is read correctly. It answers "Printer is busy" to a
new print until the message about the finished one is closed. The protocol comes from community documentation
(`Parallel-7/flashforge-api-docs`); the value range of the AD5X fans (0-255) has a single source.

On a real P1S (2026-12-31), the camera, the temperatures and the AMS show up over LAN, and the person at the printer
ran a temperature test with the Windows version. The other controls and sending a print are not tested.

## Already in Orca

- FlashForge machine profiles, LAN discovery and upload
- Colour import of GLB, GLTF and FBX; a mixed-filament feature of Orca's own

## Order of work

The printers this build is for: 4x Bambu P1P, 1x P1S, 2x FlashForge Creator 5 (not Pro), 1x AD5X.
Work that helps these comes first. The P3C and H3C come last.

- Use a printer saved in the FlashForge tab for sending too, so two Creator 5s do not need two presets
- Several FlashForge printers at once
- Slicing features that apply to these machines

## Bambu P3C and H3C

327 profiles, plus two filament templates and three `@base` parents. Needed first:

- G-code placeholders `fins_extrude_safe_temp` and `initial_no_support_nozzle_id`. Slicing fails without them.
- Extruder variant `Direct Drive TPU285`
- Assets: covers and `bbl-3dp-H3C.stl`; device files for model ids N10 (H3C) and N11 (P3C)
- Settings the profiles use and Orca lacks: height slowdown, prime tower speeds and side scrape,
  optional fan by layer, `pre_start_fan_time`, vertical shell speed, short travel acceleration

Do not ship these profiles while start G-code depends on anything Orca cannot evaluate.

## Bambu slicing features missing in Orca

- Slow down by height
- Circle contour-hole compensation
- Conformal infill, lattice angles, skin and skeleton infill patterns
- Prime tower: speeds, ironing, side scrape
- Cooling: optional fan by layer, pre-start fan time, idle travel cooling, transition distance
- Vertical shell speed, floating vertical shell detection
- Sub-top surface pattern, monotonic travel into the wall
- Periodic modifier, cross-part colour penetration, order-independent overlap carving
- Per-filament scarf seam settings, seam placement away from overhangs
- Support ironing options

## Bambu device features missing in Orca

- Filament dryer, air purifier, auto-refill manager

## FlashForge slicing features missing in Orca

- Mixed filament: height cadence, Local-Z dithering, pointillism, component bias
- Infill filament override with base layers

## FlashForge device features not in the new page

- Job thumbnail, time-lapse, several printers at once, cloud functions (closed `FlashNetwork` library)

## Look and name

- `scripts/kang_theme.py` recolours sources, web pages and icons. Run it again after merging a newer OrcaSlicer.
- Texts and translations keep saying OrcaSlicer; `I18N.hpp` replaces the name when they are shown.
- `SLIC3R_APP_KEY` stays `OrcaSlicer`: it names the settings folder and tags 3MF files.
- G-code and web requests keep the name OrcaSlicer too (`header_slic3r_generated`), because printers and other programs read it.
- The update check is off, because it would offer OrcaSlicer's releases.
