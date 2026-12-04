# A case to print

![The case, closed](preview.jpg)

A two-part case for the YD-ESP32-S3 board (the "N16R8" one, without pin headers), 32.7 by
69.1 by 10.5 mm. The lid slides in from the USB end on dovetail rails and snaps home: two
flexible arms at the front of the lid carry a tooth that drops into a notch in each rail, so
the lid clicks shut and stays shut. To open it, push the lid towards the USB end with a thumb
on the logo. With the two cables plugged in it cannot slide out at all. No screws, no supports.

The SC64 Link logo sits in a label recess on the lid and stands 1 mm proud of it, in three
colours. Air vents run through the lid and both side walls over the antenna end, and a 2.5 mm
hole sits over the board's RGB light. Printed and fitted on a Bambu Lab A1 in PLA, 0.4 mm
nozzle, 0.20 mm layers, textured PEI plate.

![The case, open](preview_open.jpg)

| File | What it is |
|---|---|
| `sc64_link_case_black.3mf` | Bambu Studio project, four filaments: black case, green S, blue C, red 64 and LINK |
| `sc64_link_case_white.3mf` | the same with a white case |
| `base.stl`, `lid.stl` | one colour: the lid with the logo in one piece |
| `multicolour/` | the five bodies of the multi-colour print, in one frame, for other slicers |

Print the base as it is and the lid with the logo up. Reprint both parts if you had the
first version: the notches in the base are new.

- **Four colours:** about 1 h 20 min and 22 g, 21 filament changes, all in the seven logo
  layers. Filament 1 is the case, 2 green, 3 blue, 4 red.
- **One colour:** about 35 minutes and 12 g. For a two-colour logo without an AMS, print the
  lid on its own and change filament at layer 9 (z 1.6 mm).
- The rails have 0.1 mm of play per side. If the lid is tight, sand its long edges; if the
  click is too hard, sand the steep face of the two teeth.

The "SC" of the logo is the SummerCart64 logo, © Mateusz Faderewski, GPL-3.0.
