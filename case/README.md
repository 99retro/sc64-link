# A case to print

A two-part case for the YD-ESP32-S3 board (the "N16R8" one, without pin headers), 32.7 by
69.1 by 10.5 mm. The lid slides in from the USB end on dovetail rails and clicks home; with
the two cables plugged in it cannot slide out. No screws, no supports.

The lid carries the SC64 Link logo, raised 0.6 mm, and a 2.5 mm hole over the board's RGB
light. Printed and fitted on a Bambu Lab A1 in PLA, 0.4 mm nozzle, 0.20 mm layers.

| File | What it is |
|---|---|
| `sc64_link_case_black.3mf` | Bambu Studio project, four filaments: black case, green S, blue C, red 64 and LINK |
| `sc64_link_case_white.3mf` | the same with a white case |
| `base.stl`, `lid.stl` | one colour: the lid with the logo in one piece |
| `multicolour/` | the five bodies of the multi-colour print, in one frame, for other slicers |

Print the base as it is and the lid with the logo up.

- **Four colours:** about 50 minutes and 17 g, 9 filament changes, all in the three logo
  layers. Filament 1 is the case, 2 green, 3 blue, 4 red.
- **One colour:** about 30 minutes and 12 g. For a two-colour logo without an AMS, print the
  lid on its own and change filament at layer 11 (z 2.2 mm).

The "SC" of the logo is the SummerCart64 logo, © Mateusz Faderewski, GPL-3.0.
