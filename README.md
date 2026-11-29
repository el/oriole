# Oriole

Oriole is a companion device firmware for the round **Waveshare ESP32-S3-Touch-AMOLED-1.75C**. It has a Gemini voice
assistant, eleven clock faces (including a custom Photo face), phone notifications, calls, and music control over Bluetooth,
and a set of everyday apps. The interface is in the style of Wear OS and Pixel Watch, drawn at 60 fps by a UI library
written for this board.

**Website:** [el.github.io/oriole](https://el.github.io/oriole/) · **Install from the browser:** [web controller](https://el.github.io/oriole/controller/)

### Ten clock faces

| Classic | Simple | Time only | Analog | Stacked |
| :---: | :---: | :---: | :---: | :---: |
| <img src="docs/screenshots/face_classic.png" alt="Classic" width="150"> | <img src="docs/screenshots/face_simple.png" alt="Simple" width="150"> | <img src="docs/screenshots/face_time.png" alt="Time only" width="150"> | <img src="docs/screenshots/face_analog.png" alt="Analog" width="150"> | <img src="docs/screenshots/face_stacked.png" alt="Stacked" width="150"> |
| **Arcs** | **Concentric** | **Accent** | **Modular** | **Utility** |
| <img src="docs/screenshots/face_arcs.png" alt="Arcs" width="150"> | <img src="docs/screenshots/face_concentric.png" alt="Concentric" width="150"> | <img src="docs/screenshots/face_accent.png" alt="Accent" width="150"> | <img src="docs/screenshots/face_modular.png" alt="Modular" width="150"> | <img src="docs/screenshots/face_utility.png" alt="Utility" width="150"> |

### Around the face and in the apps

| Face picker | Quick settings | Tiles | Apps | Gemini |
| :---: | :---: | :---: | :---: | :---: |
| <img src="docs/screenshots/picker.png" alt="Face picker" width="150"> | <img src="docs/screenshots/quick_settings.png" alt="Quick settings" width="150"> | <img src="docs/screenshots/tile_timer.png" alt="Tiles" width="150"> | <img src="docs/screenshots/menu.png" alt="Apps" width="150"> | <img src="docs/screenshots/gemini.png" alt="Gemini" width="150"> |
| **Weather** | **World clock** | **Timer** | **Stopwatch** | **Level** |
| <img src="docs/screenshots/weather.png" alt="Weather" width="150"> | <img src="docs/screenshots/world_clock.png" alt="World clock" width="150"> | <img src="docs/screenshots/timer.png" alt="Timer" width="150"> | <img src="docs/screenshots/stopwatch.png" alt="Stopwatch" width="150"> | <img src="docs/screenshots/level.png" alt="Level" width="150"> |
| **Noise** | **Camera** | **Games** | **Settings** | **Display** |
| <img src="docs/screenshots/noise.png" alt="Noise" width="150"> | <img src="docs/screenshots/camera.png" alt="Camera" width="150"> | <img src="docs/screenshots/games.png" alt="Games" width="150"> | <img src="docs/screenshots/settings.png" alt="Settings" width="150"> | <img src="docs/screenshots/display.png" alt="Display" width="150"> |

## Features

**Gemini.** Hold **BOOT** on any screen, talk, and let go. The answer is spoken through the speaker. It uses Gemini
Live over Wi-Fi and can search the web. Past questions and answers are kept in History.

**Clock faces.** Eleven styles: Classic (with the weather), Simple, Time only, Analog, Stacked, Arcs, Concentric, Accent,
Modular, Utility and Photo (upload a circular background image from the web controller). Modular and Utility dials are
customizable (device battery, weather, phone battery, next event, timer, Home Assistant, or alerts). There are five clock
colors and a night mode that turns the face dim red. Long-press the face to switch styles. When left alone, the device
dims to an Always On clock and sleeps until you touch it, press a button or pick it up.

**Around the face.**
- **Swipe right:** Quick settings. This shows the device and phone battery levels, plus Do Not Disturb, mute, night
  mode, brightness (low or high), Bluetooth and screen lock. Long-press a button to open its settings.
- **Swipe left:** Customizable, reorderable Tiles for weather, next calendar event, what's playing (with play/pause),
  timer, Home Assistant (sensors & quick toggle) and battery.
- **Swipe down from the top edge:** your notifications.
- **Swipe up:** all apps.

**Phone, over Bluetooth.** Works with both iPhone and Android (on iPhone no app is needed; on Android, use [Gadgetbridge](https://gadgetbridge.org/) from F-Droid or **Bangle.js Gadgetbridge** from Google Play and switch **Bluetooth name** to **Bangle.js Oriole** in Settings → Bluetooth):
- **Notifications:** grouped by app, with a banner and a chime. Clearing them on the device clears them on your phone too.
- **Incoming calls:** full-screen ringing overlay with Answer and Decline buttons on both iPhone (ANCS) and Android (Gadgetbridge).
- **Find My Phone / Find Oriole:** ring your Android phone from Settings → Bluetooth, or ring Oriole from Gadgetbridge.
- **Music:** what's playing, with play/pause, skip, progress and volume.
- **Time and battery:** your phone sets the device's clock and time zone, and (on iPhone) its battery level appears on the device.
- **Camera shutter:** triggers your phone's Camera app shutter over Bluetooth HID (pair in your phone's Bluetooth settings).

**Apps.**

| App | What it does |
| --- | --- |
| Gemini | the voice assistant and its history |
| Music | what plays on your phone, with controls |
| Calendar | the next 7 days from a private iCal link, recurring events included |
| Weather | multiple locations from [Open-Meteo](https://open-meteo.com), managed directly on the watch or via the controller; tap a place for the week, sunrise, sunset and the moon |
| World clock | the time in your weather places |
| Home | [Home Assistant](https://www.home-assistant.io) lights (with dimmer slider), climate thermostats, sensors, switches, scenes and scripts — with `.local` mDNS support |
| Camera | a remote shutter for your phone, with a 3-second timer |
| Timer | 1 to 60 minutes, with an alarm and a ring on the face |
| Stopwatch | to the hundredth of a second |
| Level | a bubble level; tap to set the current angle as level |
| Noise | how loud it is around you, with a warning after three loud minutes |
| Games | Pop, Tilt, Orbit, Echo, Quick, Dodge, Break (circular brick breaker), 2048 and Dice/Coin (shake to roll), with best scores |
| Settings | clock face & dials, tiles, display, sound, Gemini, Bluetooth & Find my phone, Wi-Fi (scan, saved list & T9 password entry), Weather (units & locations list), battery, restart and power off |

**Web controller.** Everything is set up from [one web page](https://el.github.io/oriole/controller/) in Chrome or
Edge, over USB: Wi-Fi networks, the Gemini key, voice and language, weather locations, the clock, complications,
tile order, custom Photo watch face crop & upload, config backup & restore (JSON), the calendar link and Home Assistant. It
also has a live, clickable view of the screen and the device's log.

## Gestures and buttons

| Where | Do this | What happens |
| --- | --- | --- |
| Anywhere | hold BOOT, talk, let go | Gemini answers aloud |
| Clock face | swipe right / left | Quick settings / Tiles |
| Clock face | swipe down from the top edge | notifications |
| Clock face | swipe up | all apps |
| Clock face | long press | pick a face style |
| Clock face | tap the weather or the song | Weather or Music |
| Any app | swipe right from the left edge | back (from the app list: the face) |
| Any app | swipe up from the bottom edge | the clock face |
| Anywhere | press PWR / long-press PWR | lock / unlock the touch screen |
| Always On | touch, press BOOT or lift the device | back where you were |

## Setting it up

1. Open the web controller at **[el.github.io/oriole](https://el.github.io/oriole/controller/)** in Chrome or Edge on
   a computer, and plug the device in over USB.
2. **Install Oriole:** in the Device card, tick **Fresh install** and click **Update firmware**, then pick the
   *USB JTAG/serial* port. Later updates are the same button without Fresh install, which keeps your settings.
3. Click **Connect device** and choose the same port. The device takes the computer's time.
4. **Wi-Fi:** scan, pick your network, enter the password and save. The device supports 2.4 GHz networks only.
5. **Gemini:** paste a free API key from [Google AI Studio](https://aistudio.google.com/apikey) and save.
6. **Weather:** enter up to four places, such as "Paris" or "48.85, 2.35", and save.
7. **Phone:**
   - **iPhone:** open Settings → Bluetooth, tap **Oriole** and allow notifications (no app needed).
   - **Android:** in Oriole's **Settings → Bluetooth**, set **Bluetooth name** to **Bangle.js Oriole**, then connect in [Gadgetbridge](https://gadgetbridge.org/) (F-Droid or **Bangle.js Gadgetbridge** on Google Play) and allow notification access. Pair in Android's Bluetooth settings as well to use the Camera app shutter.
8. Optionally, add a calendar's private iCal link and your Home Assistant address, token and entities.

Wi-Fi and Bluetooth share memory. Wi-Fi turns on only for Gemini, the weather, the calendar and Home Assistant, and
Bluetooth pauses for those few seconds. With Bluetooth on, the device sleeps less, so the battery runs down faster.

## The board

[Waveshare ESP32-S3-Touch-AMOLED-1.75C](https://www.waveshare.com/esp32-s3-touch-amoled-1.75c.htm)
([documentation](https://docs.waveshare.com/ESP32-S3-Touch-AMOLED-1.75C)):

| Part | Chip |
| --- | --- |
| Processor | ESP32-S3, two cores at 240 MHz, 8 MB PSRAM, 32 MB flash |
| Screen | 1.75" round AMOLED, 466 × 466, CO5300 over QSPI |
| Touch | CST9217 |
| Sound | ES8311 with a speaker, ES7210 with two microphones |
| Motion | QMI8658 accelerometer and gyroscope |
| Power | AXP2101, 3.7 V Li-ion battery, USB-C charging |
| Radio | Wi-Fi 2.4 GHz, Bluetooth 5 LE |
| Buttons | BOOT, PWR |

The board has no real-time clock chip. The time comes from the internet, your phone or the web controller, and is
kept while the board has power.

## Installing without the controller

Each [release](https://github.com/el/oriole/releases) has two files:

- `oriole-X.Y.Z-full.bin`: a fresh install, written at **0x0**. It erases the device's settings.
- `oriole-X.Y.Z-app.bin`: an update, written at **0x10000**. It keeps the settings.

Write either one with [Espressif's web flasher](https://espressif.github.io/esptool-js/) or with esptool:

```bash
esptool --chip esp32s3 write-flash 0x0 oriole-2.3.0-full.bin
```

If the board doesn't show up, hold **BOOT** while plugging it in.

## Building

Install [arduino-cli](https://arduino.github.io/arduino-cli/latest/installation/) and the ESP32 core 3.3.11:

```bash
arduino-cli config add board_manager.additional_urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
```

```bash
arduino-cli core update-index
```

```bash
arduino-cli core install esp32:esp32@3.3.11
```

Build and flash, using your board's port (`/dev/cu.usbmodem…` on macOS, `/dev/ttyACM0` on Linux, `COM5` on Windows):

```bash
arduino-cli compile --upload -p /dev/cu.usbmodem1101 --libraries libraries --fqbn "esp32:esp32:esp32s3:FlashSize=32M,PSRAM=opi,FlashMode=qio,PartitionScheme=app5M_fat24M_32MB,USBMode=hwcdc,CDCOnBoot=cdc" Oriole
```

No other libraries are needed. If the board doesn't show up, hold **BOOT** while plugging it in.

Fonts and icons are prebuilt in `Oriole/src/oriole_assets.*`. To change them, edit `Oriole/assets/oriole.conf` and
run `python3 tools/oriole_assets.py Oriole` (it needs `numpy` and `pillow`).

## USB commands

The web controller talks to the device over the USB serial port (115200 baud). You can send the same commands from
its command line or any serial terminal.

| Command | What it does |
| --- | --- |
| `cfg` | all settings as JSON, secrets masked |
| `set KEY VALUE` | change and save a setting, such as `wifi_ssid`, `ai_key`, `wx_cities`, `face_style`, `cal_url` or `ha_url` |
| `status` | Wi-Fi, clock, Gemini, weather, battery and memory |
| `ask TEXT` | ask Gemini in writing; the answer is spoken |
| `mic test` | record 3 seconds, play them back and log the level |
| `wifi scan` | list nearby networks |
| `weather` | update the weather now |
| `open N` | open app N in the app list (0 is Gemini, 12 is Settings) |
| `face`, `back` | go to the clock face, go back |
| `tap X Y`, `swipe up/down/left/right` | simulate touch |
| `shot` | send a screenshot |
| `wake`, `sleep`, `idle N` | wake, sleep, and the seconds before Always On |
| `reboot` | restart |

## Project layout

| Folder | What's inside |
| --- | --- |
| `Oriole/` | the firmware: apps, clock faces, Gemini, Bluetooth, Wi-Fi and settings, one header each |
| `libraries/Oriole/` | the UI library: display and touch drivers, the frame engine, drawing, springs, lists, transitions, audio and sleep |
| `docs/controller/` | the web controller, a single HTML file |
| `tools/` | the font and icon generator |

## Credits

The code is written from scratch, originally by PopaSpinka. Motion and layout follow the open-source Compose for
Wear OS ([androidx](https://github.com/androidx/androidx), Apache 2.0), [Material Design 3](https://m3.material.io)
and Wear OS design guidelines. No firmware or app was decompiled.

| Used | From | License |
| --- | --- | --- |
| Google Sans Flex font, rendered into `oriole_assets.cpp` | Google | SIL OFL 1.1 |
| Font Awesome Free icons, rendered into `oriole_assets.cpp` | Fonticons, Inc. | CC BY 4.0 |
| [esptool-js](https://github.com/espressif/esptool-js) 0.7.1, bundled as `docs/controller/esptool.js` for firmware updates | Espressif | Apache 2.0 |
| ES8311 and ES7210 register sequences, board pins and display start-up | Espressif and Waveshare examples | Apache 2.0 |
| Weather and geocoding | [Open-Meteo](https://open-meteo.com) | data CC BY 4.0 |
| The assistant | [Gemini API](https://ai.google.dev), with your own key | Gemini API terms |
| Phone notifications, music and time | Apple ANCS & AMS, [Gadgetbridge](https://gadgetbridge.org/) / Bangle.js protocol (Android), Bluetooth CTS, BAS and HID | — |

## License

MIT ([LICENSE](LICENSE)). The third-party parts above keep their own licenses.

Oriole is an independent project, not affiliated with Google, Apple, Espressif or Waveshare. Wear OS, Pixel Watch
and Gemini are trademarks of Google LLC; iPhone is a trademark of Apple Inc.; ESP32 is a trademark of Espressif
Systems.

## Origins

Oriole started from [HaloWatch](https://github.com/PopaSpinka/HaloWatch) by PopaSpinka, which provided its UI library
and first version.
