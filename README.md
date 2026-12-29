# Digital Servo Controller (ESP8266)

Control the speed of up to four brushless motors from your phone. An ESP8266 (NodeMCU v3) opens its own Wi-Fi hotspot and serves a mobile-friendly web page with throttle sliders and a live wiring diagram. It drives SimonK 30A ESCs with standard servo pulses (1000–2000 µs, 50 Hz).

**Author:** Izet Molla ([imolla3@icloud.com](mailto:imolla3@icloud.com))

## Features

- Wi-Fi hotspot `DRONE-ESP`; the UI is at `http://192.168.4.1`
- Wi-Fi settings page (`/wifi`) to join your home network with DHCP or a static IP
- Per-motor and "all motors" throttle sliders with −/+ 5 % buttons
- CW / CCW rotation label per motor, saved on the ESP (label only)
- Optional Keep running mode that leaves motors spinning while the page is closed
- One-second test spin for a single motor
- Link motors so that changing the speed of one changes all linked motors
- Live wiring diagram of the NodeMCU pins, ESCs, battery and motors
- Safety: every motor starts at 0 %, an ARM step is required, a big STOP button, and an automatic cut-off if the phone stops responding for 1 s or disconnects

## Hardware

| Part | Notes |
|---|---|
| NodeMCU v3 (ESP8266, CH340 USB) | Wemos D1 mini also works |
| 4 × SimonK 30A ESC | LiPo 2–4S (the "NiMH 5–12S" on the label means NiMH cells) |
| 4 × brushless motor | |
| LiPo battery, 2S–4S | Connect through a power distribution board (PDB) |

## Wiring

Each ESC has a 3-wire plug (white, red, black):

| ESC | White (signal) | Red (+5V BEC) | Black (GND) |
|---|---|---|---|
| 1 | D1 (GPIO5) | VIN | GND |
| 2 | D2 (GPIO4) | not connected | GND |
| 3 | D5 (GPIO14) | not connected | GND |
| 4 | D6 (GPIO12) | not connected | GND |

- **Thick red / black wires** go to battery + / −, through a PDB.
- **A / B / C pads** go to the 3 motor wires. Swap any two to reverse the spin direction.
- Only **one** red wire (from ESC 1) powers the ESP. Tape off the others.
- Unplug the ESC 1 red wire while the ESP is connected to USB.
- Don't use D3, D4 or D8 for ESCs: they toggle during boot and would twitch the motors.

## Setup

### 1. Install PlatformIO

Use the [PlatformIO IDE extension](https://platformio.org/install/ide?install=vscode) for VS Code or Cursor, or install PlatformIO Core:

```bash
curl -fsSL -o get-platformio.py https://raw.githubusercontent.com/platformio/platformio-core-installer/master/get-platformio.py
python3 get-platformio.py
export PATH="$PATH:$HOME/.platformio/penv/bin"   # add this to ~/.zshrc
```

On an Apple Silicon Mac, the ESP8266 compiler also needs Rosetta 2:

```bash
softwareupdate --install-rosetta --agree-to-license
```

### 2. Connect the board

Plug the NodeMCU in over USB and find its port:

```bash
pio device list
```

PlatformIO picks the connected `/dev/cu.usbserial-*` port automatically. If your board uses a different port name, update `upload_port` and `monitor_port` in `platformio.ini`.

### 3. Flash the firmware and the web UI

```bash
pio run -t upload
```

The web pages in `web/` are built into the firmware, so this one command updates both.

### 4. Check the serial log (optional)

```bash
pio device monitor
```

After a reset you should see:

```
Drone ESP8266 booted. Chip ID: 009DDAFB
Hotspot "DRONE-ESP" (password "drone1234") -> http://192.168.4.1/
```

## Usage

1. **Remove the propellers** for bench testing.
2. Wire the ESCs as shown above and connect the LiPo.
3. On your phone, join the Wi-Fi network **DRONE-ESP** (password `drone1234`). If the phone warns that there's no internet, choose to stay connected.
4. Open **http://192.168.4.1** in the browser.
5. Tap **ARM** and confirm. All motors start at 0 %.
6. Use the **All motors** slider or the per-motor sliders and −/+ buttons to set the speed.
7. Tap **Link** on two or more motors to control them together. Changing the speed of any linked motor sets all of them to that speed. Links reset when the ESP restarts.
8. While disarmed, choose **CW** or **CCW** for each motor. This is saved on the ESP and shown in the diagram. To reverse the actual motor, swap any two of its three wires.
9. Tap **STOP** (or press the space bar on a computer) to cut every motor immediately.

Motors also stop automatically if you close the page, lock the phone, or leave the hotspot.

To leave them spinning, turn on **Keep running** after arming. Reopening the page shows their current speeds, and **STOP** turns them off. Keep running switches off again whenever the motors are disarmed.

### Using your home Wi-Fi

1. Open **Wi-Fi settings** from the motor control page, or go to `/wifi`.
2. Pick your 2.4 GHz network and enter its password. Settings are saved only after the ESP connects.
3. Tap **Keep this IP as static** to fix the address, or choose **Static IP** and enter your own.
4. Switch your device to that Wi-Fi and open the address shown.

The `DRONE-ESP` hotspot stays available as a fallback. Anyone on the joined network can reach the controller.

## Configuration

Settings are at the top of `src/main.cpp`:

| Setting | Default | Meaning |
|---|---|---|
| `kApSsid` / `kApPass` | `DRONE-ESP` / `drone1234` | Hotspot name and password (at least 8 characters) |
| `kApIp` | `192.168.4.1` | Address of the web UI |
| `kEscMinUs` / `kEscMaxUs` | `1000` / `2000` | Pulse width for 0 % and 100 % throttle |
| `kFailsafeMs` | `1000` | Cut the motors after this long without a request from the UI |
| `kChannels` | D1, D2, D5, D6 | ESC signal pins. Add or remove entries for more or fewer motors. |

## HTTP API

The UI uses these endpoints; you can call them from your own scripts too. Every call counts as a heartbeat for the failsafe.

| Endpoint | Action |
|---|---|
| `GET /api/state` | Current state as JSON |
| `GET /api/arm?on=1` / `?on=0` | Arm / disarm (both reset all motors to 0 %) |
| `GET /api/set?ch=0&us=1500` | Set one channel (0-based) to a pulse width; if it is linked, every linked channel follows |
| `GET /api/set?ch=all&us=1200` | Set every channel |
| `GET /api/rotation?ch=0&dir=ccw` | Save a motor's rotation label (`cw` or `ccw`); only while disarmed |
| `GET /api/link?ch=0&on=1` / `&on=0` | Add / remove a motor from the linked group |
| `GET /api/wifi` | Home Wi-Fi status and saved settings (password is never returned) |
| `POST /api/wifi/scan` / `GET /api/wifi/scan` | Start a scan / read scan results |
| `POST /api/wifi/connect` | Join a network (`ssid`, `password`, `static=1`, `ip`, `gateway`, `subnet`, `dns`) |
| `POST /api/wifi/forget` | Forget the saved network |
| `GET /api/test?ch=0` | Spin one motor at 10 % for 1 s; requires armed and all motors at 0 % |
| `GET /api/keep?on=1` / `?on=0` | Turn the UI failsafe off / on while armed; resets on disarm |
| `GET /api/stop` | Disarm and cut every motor |

## Project structure

```
drone/
├── platformio.ini     # board and port settings
├── src/main.cpp       # firmware: Wi-Fi, web server, ESC control, failsafe
├── tools/embed_web.py # builds the web pages into the firmware
└── web/
    ├── index.html     # motor control page
    └── wifi.html      # Wi-Fi settings page
```

## Troubleshooting

| Problem | Fix |
|---|---|
| `Bad CPU type in executable` while building | Install Rosetta 2 (see Setup, step 1) |
| Upload fails or can't find the port | Check the cable (it must carry data), run `pio device list`, and update the port in `platformio.ini` |
| ESCs beep but the motors don't spin | Tap ARM first. Check that the black wire goes to GND and the white wire to the right pin. |
| A motor spins the wrong way | Swap any two of its three motor wires |
| ESCs won't read the 3.3 V signal | Rare with SimonK. Add a 3.3 V → 5 V logic-level shifter. |

## Safety

This is a bench and test controller, not a flight controller: it doesn't stabilize the drone. Keep the propellers off while testing, secure the frame, and never use a LiPo above 4S with these ESCs.
