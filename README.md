# Porthole: a tiny window into space

A desk ornament for an ESP32-C3 Super Mini and a 240×240 round GC9A01 display (same hardware and wiring as `clock` and `statusled`). The round screen becomes a porthole that cycles through four live views. Everything shown is true for the moment you look at it.

| View | What you see |
|---|---|
| **Earth** | A rotating 3D globe lit by the real sun for this exact minute: the true day/night line, sunset colours along it, city lights on the night side, drifting clouds, the sun's glint on the oceans and a thin blue atmosphere. The International Space Station is drawn where it is right now, with the path it has just flown. A small dot marks home. |
| **Moon** | The Moon with tonight's real phase, earthshine on the dark part, and the phase name and percentage. |
| **The Sun** | Three photos taken minutes ago by NASA's Solar Dynamics Observatory: two in extreme ultraviolet (304 Å and 171 Å) and one in visible light, where you can see today's sunspots. The caption says how old each photo is. |
| **Solar System** | Where all eight planets are today. The view rewinds a year and sweeps forward to today so you can see how fast each one moves. |

| Earth, day side | Earth, night side | Moon | Sun | Solar System |
|---|---|---|---|---|
| ![Earth day](screenshots/earth_day.png) | ![Earth night](screenshots/earth_night.png) | ![Moon](screenshots/moon.png) | ![Sun](screenshots/sun.png) | ![Solar System](screenshots/solar_system.png) |

(Captured from the board's frame buffer with `tools/screenshot.ps1`.)

Each view opens over the last one like a camera iris. Pressing the BOOT button skips to the next view.

## How it works

- **Time** comes from NTP, as in `clock`.
- **Sun, Moon and planet positions** are computed on the chip from standard low-precision astronomy formulas (good to a fraction of a degree).
- **The globe** is drawn per pixel, per frame. Lookup tables in flash say where on the sphere each screen pixel lands; NASA day, night-lights and cloud maps are sampled and lit by the sun's real direction. The ESP32-C3 has no floating-point hardware, so the pixel loops are all integer maths. Earth runs at about 13 frames per second, the other views at 24 or more.
- **The ISS** position comes from `api.wheretheiss.at` every 3 minutes. Between fetches a circular-orbit model keeps it moving (it agrees with the service to within about 0.1°).
- **The Sun photos** come from `sdo.gsfc.nasa.gov` every 15 minutes each. They are stored in the spare flash partition, not RAM, and decoded straight from there.
- Both downloads use HTTPS with certificates checked against the built-in CA bundle (no `setInsecure()`).
- **Memory:** there isn't room for a full-screen frame buffer next to WiFi and HTTPS, so each frame is drawn and sent in two half-height bands.

## Setup

1. `cp secrets.h.example secrets.h` and fill in your WiFi details (2.4 GHz only).
2. Board: **ESP32C3 Dev Module**, **USB CDC On Boot: Enabled**, **Partition Scheme: Huge APP (3MB No OTA/1MB SPIFFS)**. The partition scheme matters: the sketch is about 3 MB because of the textures.
3. Libraries: **LovyanGFX**.
4. Upload. Or run `powershell -File tools\build.ps1`, which compiles and uploads with the right settings.

## Settings (top of `arduino-space-display.ino`)

| Setting | Default | |
|---|---|---|
| `TZ_INFO` | US Central | Time zone for the clock in the Earth caption |
| `HOME_LAT` / `HOME_LON` | 39, -96 | The Earth view starts over this spot and marks it. A negative latitude also shows the Moon the way the southern hemisphere sees it |
| `SHOW_HOME` | true | |
| `USE_24_HOUR` | false | |
| `EARTH_MS`, `MOON_MS`, `SUN_MS`, `ORRERY_MS` | 50 s, 18 s, 7 s per photo, 20 s | How long each view stays up |
| `EARTH_SPIN_DEG_PER_SEC` | 4.5 | |
| `INVERT_COLORS` | true | Flip this if the picture looks like a photo negative |
| `SWAP_RED_BLUE` | false | Flip this if oceans look brown and the red Sun photo looks blue |

## Tools

- `tools/build.ps1` compiles and uploads.
- `tools/screenshot.ps1` talks to the board over USB serial. It can save a PNG of what the board is drawing and send test commands: `0`–`3` jump to a view, `n` next view, `i` print the computed astronomy and memory figures, `b` time the renderer, `v` flip colour inversion, `T<seconds>` shift the clock (for example `T1555200` to see the Moon 18 days from now). Example:

  ```
  powershell -File tools\screenshot.ps1 -Steps "1,wait:4000,shot:moon.png,i"
  ```

- `tools/convert_textures.ps1` and `tools/gen_assets.js` rebuild `tex_*.c`, `lut_spheres.c` and `assets.h` from the source images. You only need them to change the textures, the globe size or its tilt.

## Files

| File | |
|---|---|
| `arduino-space-display.ino` | The sketch |
| `secrets.h` | Your WiFi details (git-ignored; copy from `secrets.h.example`) |
| `assets.h`, `tex_earth.c`, `tex_moon.c`, `lut_spheres.c` | Generated textures and lookup tables. They are large (about 5 MB of C source) but are committed so the sketch builds without running the tools |
| `tools/` | Build, screenshot and asset scripts |

## Credits

- Earth day map: NASA Blue Marble Next Generation (August). Night lights: NASA Black Marble 2012. Moon: NASA SVS CGI Moon Kit (LROC). These are public domain.
- Cloud map: `earth_clouds_1024.png` from the three.js examples.
- Sun photos: NASA/SDO and the AIA and HMI science teams.
- ISS position: wheretheiss.at.

## License

GPL-3.0, the same as `clock` and `statusled`. See [LICENSE](LICENSE). The NASA imagery is public domain; the cloud map comes from the three.js examples.
