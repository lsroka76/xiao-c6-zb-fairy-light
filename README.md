# XIAO ESP32-C6 Zigbee Battery LED Controller

Ultra-low-power Zigbee Sleepy End Device (SED) firmware for the **Seeed Studio XIAO ESP32-C6** built with ESP-IDF (`esp-zigbee-lib` 1.6.x), designed to control 3.0V (2×AA) or 4.5V (3×AA) battery-operated LED fairy lights using a single low-side N-channel MOSFET (`AO3400A` / `SI2302`).

## Pinout (XIAO ESP32-C6)
- **D3 (`GPIO21`)**: `100 Ω` -> N-MOSFET Gate (with `1 MΩ` pull-down to `GND`)
- **B (`GPIO9`)**: Built-in BOOT button — hold **5–7 seconds** while powered to factory-reset and re-pair
- **BAT+ / BAT-**: Powered directly from the 2×AA (3.0V) or 3×AA (4.5V) battery pack *(disconnect non-rechargeable batteries before plugging in USB-C!)*

## Wiring Diagram
```text
  Battery Box (+3.0V for 2xAA, or +4.5V for 3xAA)
       │
       ├──► XIAO BAT+
       │
       └──► [Existing Series Resistor] ──► LED String (+)
                                                │
                                           LED String (-)
                                                │
                                                ▼ Drain
  XIAO D3 (GPIO21) ───[100 Ω]───┬──────────► Gate [AO3400A]
                                │               Source
                             [1 MΩ]               │
                                │                 │
  Battery Box (-) ──────────────┴─────────────────┴──► XIAO GND / BAT-
```

## Flashing the Compiled Binary
1. Download `xiao_c6_zb_led_merged.bin` from the **Actions** tab (or **Releases**).
2. Hold **B (BOOT)**, tap **R (RESET)**, release **B**.
3. Flash at address `0x0` using [Espressif Web Flasher](https://espressif.github.io/esptool-js/) or `esptool`:
   ```bash
   esptool --chip esp32c6 --port COMx --baud 460800 write-flash 0x0 xiao_c6_zb_led_merged.bin
   ```
