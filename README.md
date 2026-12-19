# Reliable Automatic Chicken Coop Door

Control software for a battery-powered automatic chicken coop door, built for ME 74 Senior Capstone Design at Tufts University (Fall 2026).

- **Client:** Steven Bell
- **Team:** Joshua Corbett, Courtland Doyle, Raphael Lemus Solis

Existing automatic coop doors often fail when it matters most: ice jams them, water and insects short the electronics, light sensors are fooled by storms, and batteries die in the cold. This door is a vertical plywood door on drawer slides, driven by a stainless cable loop around a 2" drum turned by a non-backdriving 12 V gearmotor. The battery and electronics sit in separate sealed IP67 enclosures, and a cotter pin releases the cable so the door can be lifted by hand.

This repository holds the firmware that runs on the door's Arduino Nano ESP32.

## What the code does

The ESP32 creates its own Wi-Fi network (no internet or subscription needed). Join it from a phone and open the control page, which has three sections:

1. **Manual control:** Open, Close, and Stop buttons. *Hold to move* runs the motor only while the button is held; *Tap to run* runs one full open or close.
2. **Status:** motion, door position, motor current, and driver faults, plus the open and close run times.
3. **Automatic mode:** the door runs on its own. Every day it calculates sunrise and sunset from the date and the coop's latitude and longitude, using the NOAA solar position equations. By default it **opens 15 minutes after sunrise** and **closes 30 minutes after sunset**. Fixed open and close times are also available, along with a dry-run mode and a quick demo.

| Manual control and status | Automatic mode |
|---|---|
| <img src="docs/phone_manual_and_status.png" width="300" alt="Phone control page: Open, Close, and Stop buttons and the status panel"> | <img src="docs/phone_automatic_mode.png" width="300" alt="Phone control page: automatic mode settings and today's schedule"> |

### Safety behavior

The motor stops automatically if any of these happen:
- The button is released, or the phone's Wi-Fi connection drops (hold mode).
- The set run time for a full open or close finishes (tap and automatic modes).
- A limit switch is pressed (if fitted).
- The motor driver reports a fault.
- 20 seconds pass, whatever else is happening.

In automatic mode:
- A manual move or Stop pauses automatic mode until the next scheduled change, so it never fights the user.
- If the door's position is uncertain, it waits for the user instead of guessing.
- It never opens the door without a valid clock.

All settings are saved in flash and survive power loss.

## Hardware

| Part | Role |
|---|---|
| Arduino Nano ESP32 (ABX00083) | Controller and Wi-Fi access point |
| Pololu G2 High-Power Motor Driver 18v17 | Drives the gearmotor |
| 12 V 775-size gearmotor, 60 RPM | Turns the cable drum |
| Power-Sonic PS-1270, 12 V 7 Ah sealed lead-acid | Main battery |
| 15 A blade fuse | Protects the battery wiring |
| IRF4905 P-channel MOSFET (+ 100 kΩ, 15 V Zener) | Reverse-polarity protection |
| P6KE20A TVS diodes, 470 µF and 1000 µF capacitors | Surge protection |
| Pololu D36V6F3 3.3 V regulator | 3.3 V rail for future sensors |

The Nano is powered with 12 V on its **VIN** pin through a removable jumper. **Unplug that jumper before connecting USB.**

![Electronics schematic](docs/electronics_schematic.png)

### Pin connections

| Nano ESP32 pin | Connects to |
|---|---|
| D9 | G2 PWM (speed) |
| D8 | G2 DIR (direction) |
| A2 | G2 SLP (driver on/sleep) |
| A3 | G2 FLT (fault, active low) |
| A0 | G2 CS (current sense) |
| D3 | Open limit switch to GND (optional) |
| D4 | Closed limit switch to GND (optional) |
| GND (both pins) | Common ground |
| VIN | 12 V through the removable jumper |

## Getting started

1. Install the **Arduino IDE 2** and the **Arduino ESP32 Boards** package (Boards Manager, search "Nano ESP32").
2. Open `coop_door_auto/coop_door_auto.ino`. Select **Arduino Nano ESP32**, and set **Tools → Pin Numbering → By Arduino pin (default)**.
3. With the 12 V jumper unplugged, upload over USB. Later updates can be uploaded over Wi-Fi: join the door's network and choose the `coop-door` network port.
4. Unplug USB, plug in the 12 V jumper, and insert the fuse.
5. On a phone, join the Wi-Fi network **CoopDoor** and open **http://192.168.4.1**.
6. Set the **Open time** and **Close time** to exactly one full open and one full close. By default the open time is linked to run 0.5 s longer than the close time, since gravity helps closing. Then tap **Door is open** or **Door is closed** so the controller knows where the door is.
7. Turn on **Automatic mode**. Try it first with **Dry run** checked, then use **Quick demo** to watch a full cycle.

**Before installing at a coop, change the Wi-Fi password** (`AP_PASS` near the top of the sketch), since the default one is published here.

## Current limitations and next steps

- **Clock:** there is no real-time clock yet. The ESP32 takes the time from the phone each time the control page opens, and keeps it while the battery stays connected. After a battery swap, automatic mode pauses until a phone opens the page again. A DS3231 battery-backed real-time clock is planned.
- **Door position:** without limit switches, position is tracked by run time. Limit switches are planned (pins D3 and D4 are already supported).
- **Battery life:** Wi-Fi stays on continuously. Deep sleep between scheduled events is planned to extend the time between battery swaps.

## Repository contents

```
coop_door_auto/coop_door_auto.ino   Firmware for the Arduino Nano ESP32
docs/electronics_schematic.png      Electronics schematic
docs/phone_*.png                    Screenshots of the phone control page
```

## Acknowledgments

The firmware was developed with assistance from Claude (Anthropic). The sunrise/sunset logic is adapted from a Python prototype written by the team.
