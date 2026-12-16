# Chime assembly BOM

BOM for the [rpi0w_lsm104f8](variants/rpi0w_lsm104f8/README.md) variant in the existing 110 × 110 mm housing. “Verify” marks an unconfirmed fit or rating.

## Parts

| Reference | Quantity | Part / specification | Status | Rationale |
| --- | --- | --- | --- | --- |
| P1 / J8 | 1 | Raspberry Pi Zero W with 2×20 male header | Selected | Runs the Chime image |
| PSU1 | 1 | Raspberry Pi 12.5 W micro-USB supply, 5.1 V / 2.5 A | Selected | Official supply for the Zero W |
| SD1 | 1 | High-endurance or pSLC microSD, 16 GB or more | Class selected; part pending | Write endurance; any temperature grade indoors |
| U1 | 1 | Adafruit MAX98357A breakout, product 3006 | Selected | Pin names match the drawing; SD and GAIN left open |
| C1 | 1 | 470 µF electrolytic, ≥ 10 V, low-ESR, 105 °C | Selected | U1 VIN to GND; buffers speaker transients on the Pi 5 V rail |
| C2 | 1 | 100 nF X7R, ≥ 16 V | Selected | U1 VIN to GND |
| SP1 | 1 | EKULIT LSM-104F/SQ, 8 Ω / 3 W | Selected | The housing is built around it |
| BODY | 1 | Printed body, [Body.step](cad/fusion/exports/Body.step) | Selected | Indoor PLA or PETG; see [Enclosure print settings](#enclosure-print-settings) |
| COVER | 1 | Printed front cover, [Front_Cover.step](cad/fusion/exports/Front_Cover.step) | Selected | Same print material as BODY |
| Screws | 4 | M2 × 4 mm pan-head (with M2 nylon washers), Pi to body | Selected | Matches the M2 bosses in `Body.step`; Pi Zero W holes are Ø2.75 mm (M2.5 nominal), so pan heads or washers prevent pull-through |
| Screws | 4 | M4 × 5 mm, speaker to body | Selected | |
| Heat-shrink | 1 set | Polyolefin 2:1 tubing, 1.5–3 mm ID (approx. 200 mm total) | Selected | Insulates soldered J8 header joints and exposed C1/C2 leads |

## Enclosure print settings

`BODY` and `COVER` print files are in [variants/rpi0w_lsm104f8/prints/](variants/rpi0w_lsm104f8/prints/). Recommended indoor FDM settings:

- **Material:** PLA for normal room temperatures, or PETG if mounted in warm locations (> 40 °C) near the Pi and amplifier.
- **Layer height:** 0.20 mm (0.40 mm nozzle).
- **Walls / infill:** 3 perimeters (≥ 1.2 mm wall thickness), 20–25% gyroid or grid infill for acoustic rigidity and screw-boss strength.
- **Fastener fit:** `Body.step` has M2 bosses for the Pi Zero W even though the Pi board uses Ø2.75 mm (M2.5) mounting holes. Use M2 × 4 mm pan-head screws with M2 nylon washers (or retap/redesign bosses for M2.5 if revising the CAD).

## Harness length estimate

Estimated cut lengths for W1–W3 include 30 mm for termination and movement. Confirm routes against the housing before cutting.

| Cable | Route | Conductors | Length each | Total conductor length |
| --- | --- | --- | --- | --- |
| W1 | J8 pins 4 and 6 to U1 VIN and GND | 2 × 24 AWG | 100 mm | 0.20 m |
| W2 | J8 to U1 I2S | 3 × 26 AWG | 100 mm | 0.30 m |
| W3 | U1 to SP1, twisted | 2 × 24 AWG | 100 mm | 0.20 m |

| Procurement allowance | Quantity |
| --- | --- |
| 24 AWG internal wire | 0.40 m cut; 0.48 m with 20% waste |
| 26 AWG internal wire | 0.30 m cut; 0.36 m with 20% waste |

Solder the J8 loom; friction-fit housings loosen with speaker vibration. Insulate every J8 joint and the C1/C2 leads with heat-shrink. Harness lengths are also in [wiring.yml](wiring.yml); use this BOM for procurement.
