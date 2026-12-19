# OS Sorting Hat

New brains for a store-bought talking sorting hat. The original board is replaced by a XIAO ESP32-C6, so the hat says the phrases you choose, moves its mouth while it talks, and is controlled over Bluetooth from a web page or an iPhone app.

<img src="docs/web-app.png" alt="Web app with a button for each house and phrase" width="260">

## What it does

- Plays any phrase from the web page or the iPhone app.
- Moves the mouth with the voice: faster on loud syllables, slower on soft ones, stopped during pauses.
- Picks one of the four houses at random when you press the button on the hat.
- Lets you add, replace, rename and delete phrases over Bluetooth. MP3, WAV and M4A files are converted in the browser.
- Updates its own firmware over Bluetooth, keeping the phrases. A damaged file is rejected, and a new version that crashes at startup is rolled back to the previous one.

## Repository layout

| Path | Contents |
|---|---|
| `firmware/SombreroSeleccionador/` | Arduino sketch, built-in phrases (`audios.h`) and the rollback hook (`rollback.c`) |
| `web/sombrero.html` | Web app: one file, no dependencies |
| `ios/` | iPhone app that wraps the same web page |
| `releases/` | Compiled firmware, ready to install over Bluetooth |

## Hardware

- Seeed Studio XIAO ESP32-C6
- MAX98357A I2S amplifier
- The hat's original speaker (4 or 8 Ω), DC motor and button
- BC338 NPN transistor
- Resistors: 300 or 330 Ω, and 10 kΩ
- Diode: 1N4001, 1N4007 or 1N5819
- Capacitors: 100 nF and 470 µF
- LiPo battery and a charger + 5 V boost module

Disconnect the speaker, motor and button completely from the original board.

### Wiring

| XIAO pin | Goes to |
|---|---|
| D0 | 300 Ω resistor → transistor base |
| D1 | Amplifier BCLK |
| D2 | Amplifier LRC |
| D3 | Amplifier DIN |
| D4 | Hat button; the button's other wire goes to GND |
| 5V | 5 V from the boost module |
| GND | Common ground |

**Amplifier.** VIN to 5 V and GND to ground. Leave GAIN and SD unconnected. The speaker goes across the two outputs; neither one is ground.

**Motor.** One wire goes to 5 V and the other to the transistor's collector. Put the diode across the motor with its stripe on the 5 V side, and the 100 nF capacitor right at the motor. The 10 kΩ resistor goes from the base to GND, so the motor stays off during startup. The 470 µF capacitor goes between 5 V and GND, near the amplifier.

**BC338 pins**, flat side facing you and legs down: collector, base, emitter. The "B" and "C" printed on the case are part of the name, not pin labels.

**Button.** The hat's button reads about 10 kΩ when pressed. The internal pull-up is enough, so it needs no extra parts.

> [!WARNING]
> Don't plug in the XIAO's USB while the boost module is on: that connects two 5 V supplies together. Switch the module off first, or put a 1N5819 between the module and the XIAO's 5V pin, with the stripe toward the XIAO.

## Install the firmware

### First time, over USB

1. In the Arduino IDE, install the **esp32** core by Espressif, version 3.x. Version 1.4.0 was built with 3.3.13.
2. Open `firmware/SombreroSeleccionador/SombreroSeleccionador.ino`.
3. Choose the **XIAO_ESP32C6** board and the **Default 4MB with spiffs** partition scheme. Bluetooth updates depend on that scheme.
4. Upload.

### Later updates, over Bluetooth

1. Open the web app and connect to the hat.
2. Under **Firmware**, choose a `.ino.bin` file such as the one in `releases/`.
3. Keep the page open until it finishes. It takes a few minutes.

To build a new file, use **Sketch > Export Compiled Binary** and pick the one ending in `.ino.bin`, not `.merged.bin`. Change `VERSION` in the sketch for each release.

## Web app

Open `web/sombrero.html` in Chrome or Edge on a computer or Android phone, and press **Conectar**. The interface is in Spanish.

| Section | Use |
|---|---|
| Casas, Frases | Say a phrase |
| Volumen | Volume |
| Mover la boca al hablar | Turn mouth movement on or off |
| Editar frases | Add, replace, rename or delete phrases |
| Boca | Motor strength, speed variation and a one-second test |
| Botón del sombrero | Choose what the button says |
| Firmware | Installed version and updates |
| Registro | Bluetooth messages, for troubleshooting |

If you host the page, use HTTPS; browsers only allow Bluetooth on secure pages.

## iPhone app

Safari doesn't support Web Bluetooth, so the app shows the same page and connects it to the iPhone's Bluetooth.

1. Open `ios/Sombrero.xcodeproj` in Xcode 16 or later.
2. Under **Signing & Capabilities**, choose your team. Change the bundle identifier if you aren't the original author.
3. Connect an iPhone with iOS 16 or later and press **Run**. The simulator has no Bluetooth.

Each build copies `web/sombrero.html` into the app, so run it again after changing the page.

## Phrases

Add phrases from the web app rather than the firmware. Phrase storage holds about two minutes in total, and the built-in phrases use about 40 seconds of it. The firmware itself already fills 95% of its space.

Names that contain Gryffindor, Hufflepuff, Ravenclaw or Slytherin appear under **Casas**, and the random-house button uses them. If a house has a version with `(es)` in its name, the button prefers it.

Built-in phrases live in `audios.h` and are copied to storage once. Add new ones at the end of the list: an update then installs only those, without restoring phrases you deleted.

## Bluetooth protocol

Service `5a0e0001-7c1b-4d3e-9b52-6f1d2c8e4a10`. The other UUIDs change only the first group.

| Characteristic | Direction | Use |
|---|---|---|
| `5a0e0002` | App → hat | Text commands |
| `5a0e0003` | Hat → app | Replies, ending in `\n`; one may span several notifications |
| `5a0e0004` | App → hat | Upload data |

The same commands work in the serial monitor at 115200 baud, except for uploads.

| Command | Reply |
|---|---|
| `HELLO` | Version, settings and phrase list |
| `LIST` | `SPACE <used> <total>`, `LIST <count>`, then `PHRASE <id> <name>` for each |
| `PLAY <id>`, `STOP` | `PLAYING <id>`, `IDLE` |
| `VOL <0-100>` | `VOL <n>` |
| `MOTOR <0-100>` | `MOTOR <n>`: mouth strength |
| `VARY <0-100>` | `VARY <n>`: how much the mouth speed changes |
| `MOUTH <0\|1>` | `MOUTH <n>`: mouth movement off or on |
| `BUTTON <HOUSE\|RANDOM\|OFF\|id>` | `BUTTON <value>` |
| `TESTMOTOR` | None; moves the mouth for one second |
| `NAME <id> <name>`, `DEL <id>` | Updated list |
| `PUT <id\|0> <bytes> <sha256>` | `SEND <chunk size>`: uploads a phrase; 0 creates a new one |
| `FW <bytes> <sha256>` | `SEND <chunk size>`: uploads firmware |
| `DONE`, `ABORT` | Finishes the upload (`SAVED <id>` or `UPDATED`), or cancels it (`ABORTED`) |

The hat sends `PRESSED` when its button is pressed, and `ERR <reason>` when a command fails.

A phrase file is a 48-byte header followed by mono IMA ADPCM audio at 22,050 Hz. `armarSonido` in the web app writes it, and `struct Cabecera` in the sketch describes it.

## Troubleshooting

| Problem | Check |
|---|---|
| No sound | BCLK and LRC swapped, unsoldered amplifier pins, speaker wires. SD should read about 0.5 V |
| Motor doesn't move | Transistor legs. With D0 disconnected, touch the base resistor's free end to 3V3: the motor should run |
| Bluetooth drops at high volume | The supply voltage is sagging. Check the battery and the 470 µF capacitor, or lower the volume or motor strength |
| Mouth stalls in slow parts | Lower the speed variation or raise the motor strength |
| Button does nothing | D4 should read about 3.3 V released and under 0.8 V pressed |

## Notes

This is a personal fan project, not affiliated with or endorsed by the owners of Harry Potter. The recordings in `audios.h` may belong to others; replace them before publishing or redistributing the project.
