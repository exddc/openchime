# Board definitions

Connection-level specification for the two custom boards. The Clicker is the key board behind the faceplate. The Juicer is the power board in the mains compartment. Schematics, layouts, and connector parts are pending. Parts and quantities are in the [BOM](bom.md).

## Clicker key board

The Clicker carries one to four hot-swap switches with active-low GPIO outputs.

The metal front plate is the switch plate: 1.5 mm thick, 14 × 14 mm cutouts at 25.4 mm vertical pitch, board surface 5 mm behind the plate front. Populated positions count from the top.

| Element | Specification |
| --- | --- |
| SW1–SWn | Kailh BOX tactile, MX stem, 3-pin plate mount; exact part must meet dry-contact and IP56 requirements |
| SK1–SK4 | Kailh MX hot-swap sockets; all four fitted so positions can be populated later |
| KC1–KCn | MX-compatible relegendable keycaps, 1u or 2u, name label under a clear cover |
| JC1 | 6-circuit latching connector: 3V3, GND, BUTTON1, BUTTON2, BUTTON3, BUTTON4 |
| Board | About 50 × 130 mm, four M3 mounting points to standoffs on the front plate |

Channel n uses SWn, SKn, R1n, R2n, C1n, and D1n. For example, channel 1 uses SW1, SK1, R11, R21, C11, and D11.

| Component | Connection |
| --- | --- |
| SWn through SKn | Switch node to GND when pressed |
| R1n, 10 kΩ / 1% | Switch node to 3V3 |
| D1n, PESD5V0S1BA bidirectional TVS | Switch node to GND, beside the socket |
| R2n, 1 kΩ / 1% | Switch node to BUTTONn at JC1 |
| C1n, 100 nF | BUTTONn to GND, beside JC1 |

Fit all four sockets and input networks. Populate switches and keycaps only at positions 1 through n; blank unused faceplate openings.

At 3.3 V, contact current is 330 µA; select contacts rated for this dry circuit. With internal GPIO pulls disabled, nominal RC constants are 0.1 ms on press and 1.1 ms on release. Firmware provides 50 ms debounce.

Protection remains unqualified: the [PESD5V0S1BA](https://assets.nexperia.com/documents/data-sheet/PESD5V0S1BA.pdf) permits 10 V clamping at 1 A. A series resistor and the metal faceplate do not establish safe GPIO voltage or injection current.

## Juicer power board

PSU12 isolates the 12 V bus from mains. The strike takes power from this bus through F1. The AP63300 (U5) and its eight surface-mount passives form the 5 V supply for JY1–JY3 directly on the Juicer PCB. The Class II rating applies to PSU12. The enclosure has its own protective-earth (PE) bonds.

| Element | Specification |
| --- | --- |
| JAC | 3-pole PCB screw terminal, 7.5 mm pitch or wider, ≥ 300 V / 16 A, accepts 1.5 mm²: L, N, PE |
| F0 | 5 × 20 mm PCB fuse holder with cover; fuse T 2 A, 250 V, in L |
| RV1 | Metal-oxide varistor S14K275 across L and N after F0; fit for exposed installations |
| U5 | Diodes Incorporated AP63300WU-7, TSOT26 synchronous buck regulator, configured for 5 V at up to 3 A |
| PSU12 | Mean Well IRM-30-12, PCB pins, 12 V / 2.5 A |
| PE1 | Plated M4 mounting hole on the PE track, fastened to a metal standoff of the backplate with a serrated washer |
| PE_FRONT | Ring-terminal pad on the PE track for the front-plate bond |
| JP1 | 0 Ω link from the PE track to the common DC return; fitted |
| JY1 | 5V_PI, GND_PI; 2-circuit, ≥ 5 A per contact, 20 AWG |
| JY2 | 5V_AMP, GND_AMP |
| JY3 | JD-VCC, GND_RLY; JD-VCC through F2 |
| JY4 | 12V_FUSED, 12V_RTN; 12V_FUSED through F1 |
| Board | Prototype layout target ≤ 120 × 90 mm. Confirm outline, M4 mounts and terminal access against the backplate and bench. Cover the mains section. |

| Component | Connection |
| --- | --- |
| F0 | JAC L to the fused L node |
| RV1 | Fused L node to N |
| PSU12 input | AC/L to fused L, AC/N to N |
| PSU12 outputs | +V feeds the strike fuse F1 and the buck input in parallel. −V is the common DC return. |
| F1, 1 A fast fuse in a PCB holder | PSU12 +V to 12V_FUSED at JY4 |
| F2, 500 mA hold PTC | 5 V rail to JD-VCC at JY3 |
| C3, 100 µF | JD-VCC at JY3 to the common DC return |
| LED1 with R1, 1 kΩ | 5 V rail to the common DC return; service indicator |
| JP1 | Single bond between PE and common DC return. JY4 12V_RTN runs directly to PSU12 −V, separate from the Pi return trace. |

### On-board 5 V regulator

Use the manufacturer's 5 V circuit with the Juicer reference designators below. R2 and R3 set the nominal output to 0.8 V × (1 + 158 / 30.1) = 5.00 V. [AP63300 datasheet, Figure 1 and Table 1](https://www.diodes.com/datasheet/download/AP63300_AP63301.pdf)

| Juicer components | Connections |
| --- | --- |
| U5 input and C4 | VIN (pin 3) and EN (pin 2) to PSU12 +V for automatic startup. GND (pin 4) to common return. Place C4 (10 µF) across VIN and GND. |
| C5 | 100 nF bootstrap capacitor between BST (pin 6) and SW (pin 5). |
| L1 and C6, C7 | SW to L1 (6.8 µH). The other end of L1 is the regulated 5 V rail. Connect C6 and C7 (22 µF each) in parallel from that rail to common return. |
| R2, R3 and C8 | R2 (158 kΩ) from the regulated rail to FB (pin 1). R3 (30.1 kΩ) from FB to GND. C8 (47 pF) across R2. |

Keep C4 against pins 3 and 4 to minimize the switching-current loop. Place C5 and L1 next to SW and keep the SW copper short. Sense 5 V at C6/C7 and route the sense trace away from SW and L1 to the feedback components beside FB. Use VIN and ground copper with thermal vias inside the low-voltage area. The manufacturer recommends 2 oz outer copper for 3 A. Confirm the copper weight and available cooling when laying out the board. [AP63300 layout, Figure 39](https://www.diodes.com/datasheet/download/AP63300_AP63301.pdf#page=19)

### Board layout and protection

Provisional layout targets, subject to insulation coordination for the installation, applicable product standard, altitude, pollution degree, and material group:

| Rule | Value |
| --- | --- |
| Creepage and clearance, mains to low voltage and mains to PE | At least 6 mm on the board, with a milled slot under PSU12 between its AC and DC pins |
| Board material | FR4 with CTI of 175 or better; no low-voltage copper under the PSU12 primary side |
| Mains copper | 1 mm track width or more at 35 µm for 2 A; keep-out to the board edge of 3 mm or more |
| Cover | Clip-on insulating cover over JAC, F0, RV1, and the PSU12 primary; removable only with the enclosure open |
| Marking | Mains section outlined and labelled on the silkscreen; fuse rating printed beside F0 |

JP1 makes both DC rails earth-referenced. Use the paired strike supply and return conductors for coil current. Keep the gate contact at JOUT2 potential-free. Protective extra-low voltage (PELV) classification depends on the complete assembly. Check ground drop at the Pi and Clicker while switching the strike.

F2 protects the relay-coil branch. JY1 and JY2 lack individual overcurrent protection. Coordinate their wiring and connectors with U5’s fault current and assess input protection for U5. Verify that F1 clears a strike-cable short against PSU12’s hiccup response with the electronics connected. Verify F0 and both chassis bonds before mains operation.

A shorted high-side switch in U5 can put 12 V onto the 5 V loads. U5’s internal overvoltage protection cannot disconnect that fault. Before release, select independent output protection that disconnects the loads or clears a coordinated fuse. Verify the maximum load voltage and fault response on a dummy load before connecting the Pi.
