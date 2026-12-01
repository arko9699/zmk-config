# FC660C prototype

The `fc660c` shield targets a nice!nano v2 and the original FC660C switch board.
The GPIO assignments in `fc660c.overlay` are **placeholders**, not a wiring
recommendation. Assign and verify each signal before connecting hardware. The
provisional mapping leaves the Pro Micro I2C pins D2 and D3 free.

| Switch-board signal | Provisional Pro Micro pin |
| --- | --- |
| Row address A, B, C | D4, D5, D6 |
| Column address A, B, C | D7, D8, D9 |
| Column 0-7 / 8-15 enable | D20 / D14 |
| Strobe | D15 |
| Hysteresis | D18 |
| Comparator output | D19 |

These are logical signal assignments, not connector pin numbers. Confirm the
switch-board pinout, power, common ground, pull-ups, and voltage levels before
applying power. The intended controller and switch-board supply is 3.3 V.

The first-stage scanner polls the 66 populated positions using the QMK FC660C
sequence and the AD5258's existing power-on setting. It does not communicate
with or write the AD5258. Scan timing, hysteresis, signal levels, and the saved
threshold must be verified on the assembled board, including under BLE load.

Deep sleep is disabled because this scanner cannot wake from system-off.
Continuous polling is a prototype and has not been optimized for battery life.
Per-key calibration, AD5258 control, and any-key wake are not implemented.
The analog matrix module remains a dependency, but its ADC-based EC scanner
is not used for this comparator-based hardware.

Build the `nice_nano_v2` / `fc660c` combination using the GitHub Actions
workflow. The keymap and physical matrix positions follow QMK's FC660C
layout. The Fn key selects a layer containing function keys, Bluetooth
profile controls, and a bootloader key.

The configured build also enables ZMK Studio over USB. After flashing, connect
the keyboard via USB, open [ZMK Studio](https://zmk.studio/), and press
Fn+Backspace to unlock remapping. The stock keymap has two remappable layers.
Studio saves changes on the keyboard; later edits to the stock keymap will not
take effect until you use Studio's "Restore Stock Settings" action. Keep an
unlock binding in your remapped keymap so you can unlock Studio again.
If using USB and Bluetooth simultaneously, press Fn+U to select USB output
when connecting to Studio over USB; Fn+I selects Bluetooth output.
