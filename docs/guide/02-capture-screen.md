# 2. Capture screen

The capture screen is where you take photos and videos. This part goes through it piece by piece.

## 2.1 The four screens

Rawr 17U has four capture screens. You pick one on the first-start card and can change it any time in
**Settings > Viewfinder & controls > Layout**, the same page that holds the colours and the style of the keys.

| Screen | In short | Best for |
|---|---|---|
| **Studio** | The default. Options above the picture, exposure values and lenses below, and **Fn** for the rest | Most people: everything one tap away |
| **Minimal** | Studio with less around the picture: the values in one slim line, the options in a drawer | A bigger, cleaner view |
| **Classic** | The fork's earlier screen (it was called Original until 0.5.2-17u.29) | Whoever is used to it |
| **Original** | Ed's own capture screen, as he ships it | Following Ed's app as it is |

Studio and Minimal are where this fork tries new things: MEM, EDIT and the backing over the picture are only
there. Original stays as Ed makes it, so it keeps up with his updates; NIGHT and the flash are not in it.

### Studio

From top to bottom:

1. **The row above the picture:** the options you set before the shot. In Photo: FORMAT, TIMER, FLASH, FILM,
   MULTI-F (multiframe) and others; in Video: resolution, codec, frame rate, LOG, format and STAB
   (stabilisation).
2. **The picture.**
3. **The exposure values:** ISO, SHUTTER, EV, WB and AF (see 2.3).
4. **The lenses** (see 2.4).
5. **The gallery, the shutter and Fn.** Fn opens a second row of options over the bottom of the picture,
   for example FILE, DCP, PEAKING, SCOPE, VIEW, SETUP and **EDIT**. Beside Fn, **LOOK** shows the look in use and
   opens its sheet.
6. **The modes:** PHOTO, VIDEO and NIGHT (see 2.5).

Whatever a key opens (a value's ruler, a list, the LOOK sheet, VIEW) appears over the bottom of the picture,
one at a time.

### Minimal

The same as Studio, with less around the picture:

- the exposure values in one slim line, the name beside the value (ISO 1600 · SS 1/100);
- the row above the picture in a drawer, opened from the handle above the picture (a tap, or a pull down);
- no footer line in Photo.

Minimal is the idea and drawing of iG0Lka_ru (Telegram).

### Backing over the picture (Studio and Minimal)

With 16:9 video, and 3:2 or 16:9 photos, the picture runs under the values, the lenses and the shutter. A dark
backing keeps them readable: **Settings > Viewfinder & controls > Layout > Controls over the picture >
Backing**, from 0% (fully transparent) to 100% (black), 55% by default.

## 2.2 Arranging the keys: EDIT and MEM

### EDIT (Studio and Minimal)

**Fn > EDIT** arranges the screen. While it is on, a card shows the gestures:

| Gesture | What it does |
|---|---|
| Tap a key | Moves it between the row above the picture and the Fn row |
| Hold and drag | Changes its place in its row |
| **-** / **+** | Hides it / shows it again (options, exposure values and lenses) |
| RESET | Puts this mode back as it came |
| DONE | Finishes |

Photo, Video and NIGHT each keep their own arrangement, also after the app is reopened. A row whose keys are
all hidden takes no room.

### MEM (Studio and Minimal, Photo)

MEM keeps five sets of photo settings, like a camera's custom modes: the exposure mode with shutter, ISO and
EV, the white balance, AF or MF, the look, and DNG / JPEG. It is hidden at first: **Fn > EDIT**, the **+** on
MEM, then DONE.

- A tap on MEM shows the five places and what each holds; a tap on a place applies it to the lens in use.
- A long press on a place saves the current settings there, renames it (up to 8 letters, shown on the key) or
  deletes it.
- **BACK** (or a long press on the MEM key) returns to the settings you had before the first place was applied.
- **RESET** sets auto exposure, EV 0, auto white balance and AF.

MEM is iG0Lka_ru's idea (Telegram).

## 2.3 The exposure values

Under the picture in Studio, or in one slim line in Minimal: **ISO**, **SHUTTER**, **EV**, **WB** and
**AF**, plus **TELE** while the tele is in use. Each one works the same way:

| Gesture | What it does |
|---|---|
| **Tap** | Opens its ruler over the bottom of the picture; drag the ruler to set the value. **AUTO** (0.0 on EV) at its start gives it back to the camera. A tap on another value opens its ruler instead |
| **Drag on the value** | Sets it straight away, without the ruler: left/right, or up/down (right and up raise it) |
| **Double tap** | Puts it back: ISO and SHUTTER to auto, EV to 0.0, WB to auto, AF to continuous autofocus, TELE to 75 mm |
| **Long press** | Locks the value the camera is using now (ISO, SHUTTER, WB); on AF, locks the focus |

A value you have set yourself is shown in the theme's colour; one the camera is choosing is shown in white.

- **ISO and SHUTTER:** set one and the camera still chooses the other; set both for full manual exposure. In
  full manual, **EV** shows the meter instead: how far your exposure is from the camera's, read-only.
- **EV:** brighter or darker, while the camera keeps choosing ISO and shutter.
- **WB:** left/right changes the temperature, up/down the tint; the first direction you drag in wins.
- **AF:** the focus distance. Drag for manual focus (right or up is farther); double tap for autofocus again.
- **TELE** (the tele): its optical zoom, 75 to 100 mm (3.2x to 4.3x); the tele's lens key shows the zoom the
  optics are at. How it is set (a bar, a tape, or a wheel, dial or rocker at the picture's edge) is chosen in
  **Settings > Viewfinder & controls > Tele Zoom Control**.

If you prefer that a tap does not open the ruler, turn off **Settings > Viewfinder & controls > Tap opens slider
bar**; the drag and the double tap keep working.

## 2.4 The lenses and their variants

The lens row has one key per camera: **0.6x** (ultra-wide), **1x** (main), **3.2x** (the periscope tele, named
by the zoom its optics are at, 3.2x to 4.3x),
**Front** and **Multi** (just for fun: the 0.6x, 1x and 3.2x live at once in a grid, one press saves a
photo from each; hidden at first: **Fn > EDIT**, the **+** on Multi).
Under each key's name is the **variant** in use: the same camera run in another way.

- **A tap on another lens** switches to it, on the variant you last used there.
- **A tap on the lens in use** lists its variants over the bottom of the picture; tap one to switch.
- **Settings > Viewfinder & controls > Tap again for the next variant** (off by default): a tap on the lens in
  use steps to its next variant instead of opening the list.

### The variants (Xiaomi 17 Ultra)

| Variant | Lenses | What it is |
|---|---|---|
| **Normal** | All | The everyday mode: the sensor's binned 4:3 RAW (4096x3072, about 12 MP), fast and clean |
| **DCG / DSG / DAG** | 1x, 3.2x / 0.6x / Front | The sensor's 14-bit dual-gain readout, with a lower top ISO. Front DAG is 16:9 |
| **50MP** | 0.6x, 1x, 3.2x | The full 50 MP photo; the viewfinder stays binned at 30 fps. The camera does the remosaic |
| **50MP Q** | 1x, 3.2x | *Experimental.* 50 MP from the sensor's quad RAW, remosaiced by Rawr instead of the camera |
| **50>25** | 1x | The 50 MP photo resampled to 25 MP: faster merges, half-size DNGs |
| **200>50 / 200>25** | 3.2x | The tele's 200 MP frames merged (up to 6) into a 50 MP or 25 MP DNG |
| **200 SF** | 3.2x | One full 200 MP DNG (about 200 MB, DNG only) |
| **ISZ** | 1x, 3.2x | In-sensor zoom: the centre of the sensor at full resolution, a lossless 2x of that lens |
| **LOFIC** | 1x | Off by default (**Settings > Photo > Capture > LOFIC Lens**); needs Anton Tretiakov's X17U LOFIC RAW root module |

Every lens and variant can be changed in **Settings > Lenses**; **Reset to device default**, at the bottom of
the list, puts the built-in setup back.

## 2.5 Photo, Video and Night

The tabs at the bottom switch the mode. Each mode keeps its own lens and its own arrangement of keys.

### Photo

A press of the shutter takes the photo; with **MULTI-F** on, several frames are taken and merged into one, for
less noise (hold the phone still until the shutter is ready again). The options above the picture:

| Key | What it sets |
|---|---|
| **FORMAT** | The photo's shape: Full (the whole sensor), 3:2, 5:4, 1:1, 16:9, 2.39 Scope or XPan. Only the JPEG is cropped; the DNG stays whole |
| **TIMER** | A delay before the photo |
| **FLASH** | OFF, AUTO, ON or TORCH. A long press goes straight to TORCH and back |
| **FILM** | A film simulation over the look (see LOOK) |
| **MULTI-F** | Multiframe: the merge and its number of frames (Rexture, HDR+ Quality, HDR+ Bracketed) |
| **FILE** (Fn) | DNG, JPEG or both |

**LOOK** (beside Fn) shows the look in use; a tap opens the looks as cards you swipe through, with their
settings in tabs.

### Video

The options above the picture are the resolution (1080p, 4K or **Open Gate**, the whole 4:3 sensor), the codec,
the frame rate, **LOG**, the frame's shape (cinema formats from 1.43:1 to 2.76:1) and **STAB**.

| Codec | What it is |
|---|---|
| **HEVC** | The everyday choice: small files |
| **HDR10 / DV** | HDR video; DV is Dolby Vision, on phones with its hardware encoder |
| **APV** | High-quality 10-bit 4:2:2, every frame a key frame; large files for editing |
| **RAW** | *In testing.* The sensor's RAW frames (Open Gate only), converted later to CinemaDNG in Settings > Video |

- **STAB:** gyro stabilisation (Standard or Strong), the lens OIS, or off; **Level horizon** in Settings > Video.
- **FILM** (*in testing*): the film simulation in the recording too (SDR, up to 30 fps), with the film sheet as in
  Photo. The key is in the Fn row (EDIT moves it up). Halation, the scanner and the print diffusion are photo only.
  With LOG or HDR on, above 30 fps or with a lens DCP the recording leaves the film out, and the key shows LOG,
  30+ or DCP instead of ON.
- **FRONT** (*in testing*): the front camera in the recording, as a box (PIP) or half of the picture (DUAL).
- While recording, the controls fade out (a swipe brings them back) and **Settings > Video > Do not disturb**
  can silence the phone.
- While recording, the figures (sound, frame rate, dropped frames, GPU, CPU, power, heat, the clip's size, free
  storage, STAB) are in the line under the picture; held sideways, in one column in the black margin away from
  the shutter; in Open Gate held sideways, in the panel in place of the PHOTO / VIDEO strip.

### Night (*in testing*)

For shots on a tripod or a steady surface. In a row at the bottom of the picture:

- **PLAN:** AUTO, LOW LIGHT or ASTRO (ASTRO moves to the 1x with focus at infinity).
- **TIME:** AUTO, or from 30 s to 6 min.
- The shot it will take, and STEADY or TRIPOD from the gyroscope.

A press plans the shot from what the viewfinder sees and merges long frames (up to 8 s in Low light, 15 s in
Astro). During the run the shutter becomes a stop square and the screen dims.

## 2.6 Monitoring

What helps you judge the picture is in **VIEW** (Fn row), **SCOPE** and **PEAKING**:

- **Scopes:** LUMA, RGB, PARADE or VECTOR, as a small card over the picture, with lines at 0, 50 and 100% and
  clipping in red.
- **PEAKING:** OFF, FOCUS (while you focus by hand) or ALWAYS (also in autofocus, to see what is in focus), and
  how strong it is (PEAK LVL: LOW, NORMAL or HIGH).
- **Level meter** and **Light meter** (lux, EV, colour temperature, flicker): **Settings > Viewfinder & controls**.
- A swipe down on the top third of the picture opens the **top sheet**: exposure mode and metering, highlights,
  detail and the frames per lens, and the monitoring and viewfinder panels.

Next: [3. Settings, menu by menu](03-settings.md).
