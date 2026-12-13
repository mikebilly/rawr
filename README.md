<p align="center">
  <img src="docs/assets/rawr-logo.png" alt="Rawr logo" width="200">
</p>

# Rawr 17U

> **Rawr 17U - unofficial modified version of Rawr.**
> Based on Rawr 0.5.2 by adityawarmanfw (GPL-3.0-only, see `NOTICE` and `LICENSE`), synced with its main
> branch up to #204 (its capture elements UI, #188 and #193, is the Original layout):
> [github.com/adityawarmanfw/rawr](https://github.com/adityawarmanfw/rawr)
>
> Modified by Paulo Gonçalves ([@utalpt](https://github.com/utalpt)), November 2026. Not affiliated with
> or endorsed by the original author. Changes in this version are listed under
> [What this fork adds](#what-this-fork-adds-xiaomi-17-ultra).
> The release build installs as `x17u.rawr.camera` ("Rawr 17U") and the debug build as
> `x17u.rawr.camera.debug`, next to the official app.

<table align="center">
  <tr>
    <td align="center"><img src="docs/assets/screens/capture-photo.jpg" alt="Photo" width="200"><br><sub>Photo: options above the picture, values and lenses below</sub></td>
    <td align="center"><img src="docs/assets/screens/capture-film.jpg" alt="Film looks" width="200"><br><sub>Looks over the picture's foot</sub></td>
    <td align="center"><img src="docs/assets/screens/capture-video.jpg" alt="Video" width="200"><br><sub>Video: Dolby Vision, HLG ODRT</sub></td>
  </tr>
</table>
<table align="center">
  <tr>
    <td align="center"><img src="docs/assets/screens/capture-landscape-photo.jpg" alt="Held sideways: photo" width="400"><br><sub>Held sideways with the side panel: a lens's variants and the Fn row over the picture</sub></td>
    <td align="center"><img src="docs/assets/screens/capture-landscape-video.jpg" alt="Held sideways: Open Gate video" width="400"><br><sub>Open Gate video: time code and time left</sub></td>
  </tr>
  <tr>
    <td align="center" colspan="2"><img src="docs/assets/screens/capture-landscape-look.jpg" alt="Held sideways: VIEW sheet" width="400"><br><sub>VIEW over the picture</sub></td>
  </tr>
</table>

## Download (Xiaomi 17 Ultra)

- New to Rawr 17U? Start with the [user guide](docs/guide/README.md): installing, the first photo, and the app part by part.
- Release (recommended): [latest release](https://github.com/utalpt/rawr/releases/latest), file
  `rawr17u-<version>.apk`. Installs as `x17u.rawr.camera` ("Rawr 17U"); versions are named after the Rawr
  version they build on, e.g. `0.5.1-17u.1`, and each one installs over the previous.
- Watch Remote (written by Steve): the watch app is `rawr17u-remote-wear-<version>.apk` on the same release, installed on a Wear
  OS watch paired with the phone (same version as the phone app).
- Test build: [rawr-debug.apk](https://github.com/utalpt/rawr/releases/download/debug/rawr-debug.apk)
  ([release page](https://github.com/utalpt/rawr/releases/tag/debug)). Every push to `xiaomi-17u` rebuilds it;
  install it over the previous one.
- Lens setup (50 MP, 200 MP tele, vendor keys, merge limits) is built into the APK. If you restored an older
  backup or edited lenses, use **Settings > Lenses > Reset to device default** (bottom of the list) to get the current profile.
- Optional recommended settings: [`presets/Rawr17U-recommended.zip`](presets/Rawr17U-recommended.zip). Import it
  with **Settings > System > Backup & restore > Import Backup**. It holds settings only (no lens profiles):
  - Multiframe on (Rexture, 17 frames, Chroma Denoise on)
  - RAWR look contrast +61, capture sharpening Medium
  - Highlight recovery off, distortion correction off, AgX preset Default

## What this fork adds (Xiaomi 17 Ultra)

Everything the fork adds, kept here also once Ed has taken it into Rawr: those items say *(Already in
Rawr: Ed's #N)*, with the pull request it came in. Entry by entry, with how each was checked:
[CHANGELOG.md](CHANGELOG.md). Synced with Ed's main up to #204 (11 Dec 2026; his capture elements UI, #188 and #193, is the Original layout). Where each feature lives in the code,
its commits and whether it is generic or 17U-only: [Porting notes](#porting-notes-for-ed-and-other-forks).

**Photo: 50 and 200 MP**
- **50 MP RAW** on the main, tele and ultra-wide cameras: the viewfinder streams the binned 4:3 RAW at 30 fps
  with continuous and tap AF, and the shutter takes one full-size still. Multiframe merges up to 30 full-size
  frames (17 by default, memory-aware: strips when the merge does not fit). *(Already in Rawr: Ed's #143, the
  17 Ultra and 15 Ultra built-in profiles.)*
- **200 MP tele** at 3.2x and 4.3x: `200>50` merges up to 6 frames into a 50 MP DNG (2x2 binning of the
  quad-Bayer blocks), `200>25` the same at 25 MP, and `200 SF` writes one full 200 MP DNG (about 200 MB).
  *(Already in Rawr: Ed's #143.)* Tele 200>50 and Tele 200>25 are now out of the lens bar by default (Settings >
  Photo > Capture > Comparison Lenses (test)): Tele 50MP Q gives less false colour with the same detail.
- **Zero-copy 200 MP bursts:** the GPU reduces each 200 MP frame straight from the camera buffer, with no
  CPU unpack; the 6 frames are in after about 1.5 s (2.7-4.7 s before). *(Already in Rawr: Ed's #144.)*
- **The 200 MP JPEG developed straight from the 4x4 blocks** (no stair-stepped edges from binning the
  remosaicked frame), with the fork's own fast 200 MP remosaic for the DNG (about 0.8-0.9 s on the 17U; the
  generic CPU remosaic took ~16 s). Ed's Rawr has since added its own GPU remosaic for these blocks (#129);
  the two have not been compared on the 17U.
- **Lost companion buffers** on full-size stills no longer fail the photo (Xiaomi's HAL drops the small
  companion output while the RAW arrives). *(Already in Rawr: Ed's #143, as the per-lens
  ignoreLostCompanion workaround.)*
- **Focus after a 1x 50 MP single frame:** the lens is held at its distance for a few frames after the
  still, so the viewfinder no longer jumps. *(Already in Rawr: Ed's #141.)*
- **HDR+ Bracketed** (Settings > Photo > Multiframe > Merge Algorithm, off by default): Ed's merge, which he removed
  from his main earlier, brought back and reworked by Steve (his v26 patch) on top of Ed's HDR+ Quality: a burst
  exposed darker so bright areas do not clip, brightened back, plus frames right after the shutter (brighter ones for
  the shadows, a darker one for the highlights; hold still until the tick). It runs on its own copy of the merge code
  and shaders, so Ed's HDR+ Quality and Rexture are unchanged, and `-Prawr.hdrb=false` builds without it.
- **Photo aspect ratios:** 3:2 (35 mm), 5:4, 1:1, 16:9, 2.39:1 Scope and XPan 65:24, from the picker in
  the top bar. The JPEG and its gain map are cropped, the DNG stays full; 3:2 and 16:9 fill the screen width
  in the viewfinder, like 16:9 video. *(Already in Rawr: Ed's #201.)*
- **Digital zoom:** pinch the viewfinder for up to 16x on the lens in use (Settings > Viewfinder & controls > Pinch to
  zoom), each lens with its own zoom. The JPEG is the zoomed area; the DNG stays the whole frame with the zoom in its
  EXIF. In HEVC and APV video the zoom set before recording is recorded (not in RAW video, not with gyro
  stabilisation); with **Pinch while recording** (Settings > Display & Control, in testing) the recording follows
  the pinch too, without gyro stabilisation (at 4K60 a few frames can drop when the zoom leaves 1x: 27 of 660 in our
  test). Focus, spot metering and face boxes follow the zoomed picture. No automatic lens change on a
  pinch (the grip's and the ring's stock-camera zoom do change lens, below).
- **Padded raw edges** dropped per lens (`image.cropEdges`), for stills and the viewfinder. *(Already in
  Rawr: Ed's #150.)*
- **1x 50>25:** the main camera's 50 MP photo resampled to 25 MP (5792x4344) before it is stored and merged,
  like the tele's 200>25: faster merges and half-size DNGs (photo output **Half (25 MP)** in the lens editor).
  Out of the lens bar by default since 1x 50>25 Q (Settings > Photo > Capture > Comparison Lenses (test)).
- **1x 50MP Q, Tele 50MP Q, 1x 50>25 Q and Tele 50>25 Q** (experimental): the main camera's and the tele's 50 MP
  quad RAW (sensor modes 11 and 2) remosaiced by Rawr (Ed's Detail+ with his per-position correction, #191, #164,
  #166) instead of the camera; the 50>25 Q lenses then resample to 25 MP, like 1x 50>25. In Auto WB the photo takes
  the viewfinder's white balance. The camera keeps 8 full-size frames for them, so "Hold still" is about 1.1 s with
  17 frames.
- **LOFIC on the main camera** (needs Anton Tretiakov's X17U LOFIC RAW root module; from his specification, demo
  app and feedback; tested on xiaomi.eu builds 309 and 312 only - on other builds, HyperOS 4 among them, it may not
  work): a **1x LOFIC** lens (Settings > Photo > Capture > LOFIC Lens, off by default) whose photo merges
  the LOFIC Long and Short of one frame into a 16-bit DNG and a JPEG through the Renderer, and a separate **LOFIC
  Camera** screen with his three setups. In Auto the photo takes its own exposure for the two readouts: shutter
  until the Short's highlights sit 0.75 EV under its clip, ISO above 50 only when the shutter is at its limit, and
  that limit from the gyroscope (up to 1/8 s when the phone is still, the camera's own when it is moving). A photo
  is four consecutive pairs stacked onto the steadiest one, the Long and the Short with the same alignment, averaged
  only where they agree within the noise (less noise in smooth areas, no ghosts, detail untouched). The viewfinder shows the Long and the Short merged, so highlights above
  the Long's clip keep their colour. Noise model, merge gain and merge band from measurements on the 17U. The DNG
  is 16-bit float by default in Anton's layout (black 8, white 64000, finer steps in the shadows than integers);
  with Settings "LOFIC DNG as 16-bit float" off it follows the layout Ed specified, 16-bit integers with black 1024
  and white 65535. Both keep the noise under black and have lens shading corrected in their values. **Second
  phase** by Anton Tretiakov (@designation-zero, PR #17, in testing): where a colour clips in the Long, it is rebuilt
  from the colours still clean in the Long instead of the noisier Short, with a merge ramp that follows the noise;
  the stack and the merge run in native code, frames are also aligned on the highlights, and the Renderer's denoise
  counts the frames stacked. In Anton's measurements on the 17U at ISO 797, the green's noise in the band where
  the Long clips went from 546-1061 to 248-263 Long DN. While a photo is taken the viewfinder keeps its brightness
  (no flash or flicker), and the camera's exposure stepping on this lens is smoothed over about a second. The JPEG
  is exposed as the camera metered the shot plus 1.1 EV, with less shadow lift, a lighter denoise and the camera's
  capture sharpening (in testing); it is named RAWR_<time>_LOFIC_R.jpg.
- **Long exposure up to 120 s** (Settings > Lenses > a lens > Advanced; 25 s before; asked for by dvrn.drmz): the 17U takes 30, 60 and 120 s
  in full. The countdown ends with the photo (the 17U reports a frame's start when it ends, so the countdown ran
  about 25 s past a 30 s photo), and the notification reads "Taking photos" while the exposure runs.
- **Full-size photos keep the manual white balance** of the viewfinder (the full-size still ran the camera's own
  auto WB). From apos-fandango's Rawr X14U (5d963407).
- **Manual WB through the sensor's calibration:** a temperature and tint give the same white on every lens, after a
  MEM and after reopening the app (they were worked out from the camera's auto white balance of the moment).
- **NIGHT mode** (in testing; the planner, stop and Astro from apos-fandango's Rawr X14U): a third tab, PHOTO / VIDEO /
  NIGHT, for tripod shots. PLAN (AUTO / LOW LIGHT / ASTRO) and TIME (AUTO, 30 s to 6 min) in a row of chips at the
  foot of the picture, with the shot it will take and STEADY or TRIPOD from the gyro. The press plans from the
  viewfinder's exposure and merges frames of up to 8 s (Low light) or 15 s (Astro), on any lens up to 30 s; the
  scene comes out a little brighter than the viewfinder, more when the viewfinder's exposure was at its limit. The
  shutter is a stop square during a run and the screen dims; ASTRO moves to the 1x with focus at infinity. Checked
  on the 17U: 4 frames of 8 s at ISO 640 in a dark room.
- **Hot pixels** (in testing; Tom's report on Telegram): bursts of frames of 1/8 s or longer (Rexture, HDR+, HDR+
  Bracketed) compare their first, middle and last frame for pixels far brighter than all their same-colour
  neighbours (a star moves between them, a hot pixel doesn't; one lit in two of the three counts, so flickering ones
  too), check the reference frame alone as well, and replace them in every frame before the merge; the 17U's camera
  reports none. Single photos of 1/8 s or longer get the hot pixels the bursts found on that camera plus their own
  (one pixel far above every neighbour, or two touching ones), in the JPEG only. On the 17U: 5293 found in a 4 x 8 s
  shot at ISO 640, about 80% fewer coloured dots in the JPEG; in a dark room at 1/4 s, ISO 800, no visible dots left
  in a single photo, Rexture and HDR+, two faint ones in HDR+ Bracketed, a charger's LEDs untouched.
- **Flash and torch** (in testing; from apos-fandango's Rawr X14U): a button beside the timer. Photo: OFF / AUTO /
  ON / TORCH (AUTO and ON meter with a pre-flash and fire on a single-frame photo; with multiframe on, Ed's #202
  merges a burst of flash-lit frames, asked at 30 fps on the 17U so the sensor keeps the viewfinder's mode); Video:
  the torch. In Studio and Minimal a long press on FLASH goes straight to TORCH and back (Utpal's request, Telegram).
  The LED also lights a tap to focus. Long exposures and flash photos wait for their own frame from the
  press (also from apos-fandango). *(Already in Rawr: Ed's #202.)*

**Lenses and controls**
- A fresh install starts on the main camera (1x / 23mm), not the profile's first lens; afterwards Rawr starts on
  the last lens used.
- One lens button per focal length (0.6x, 1x, tele) with a
  variant picker: `Normal`, `50MP`, `200>50` / `200>25` / `200 SF`, `ISZ` (in-sensor zoom) and the dual-gain
  readouts `DCG`, `DSG`, `DAG` (14-bit, with a per-lens ISO cap).
- **Tele optical zoom from 75 to 100 mm:** the periscope moves to any focal length in between (one tele
  button, named by the zoom the optics are at, 3.2x to 4.3x), from a **TELE** cell in the exposure row. Settings
  > Viewfinder & controls > Tele Zoom Control picks the control: **Bar** (presets and a FOCAL tape above the exposure row),
  **Tape** (the FOCAL tape alone) or
  **Wheel**, **Dial** or **Rocker** on the viewfinder's edge, reused from the
  [Telezoom](https://github.com/utalpt/x17u-telezoom) module; **Tele Zoom Always On** keeps it on screen while
  the tele is selected (held sideways with the bottom layout kept, an edge style sits at the picture's edge by the thumb and gives way to what opens over the picture's foot). The tele opens at 75 mm (3.2x); Settings > Lenses lists its modes as
  "Tele Normal", "Tele DCG"... (7 instead of 14: the 3.2x ones were the 4.3x ones at rest, spotted by @rifandaadam). EXIF and DNG name the real focal length. The
  vendor tags were found by Anton Tretiakov (@designation_zero).

  <img src="docs/assets/screens/tele-zoom-controls.jpg" alt="Tele Zoom Control: Bar, Tape, Wheel, Dial, Rocker" width="540">

- Lens bar grouping (Auto / Grouped / All) and button size (Compact / Normal / Large), from the eye panel.
- **Exposure memory** (Settings > Display & Control > Layout): **Per camera**, each lens keeps its own exposure mode,
  ISO, shutter, EV and WB, or **Shared**, one set for every lens (focus stays per lens).
- **Lens per mode:** Photo and Video each come back to the last lens used in them, also after the app is reopened
  (requested by Lynette on Telegram).
- **S/I Toggle** (Settings > Photo > Capture, off by default): one tap switches between ISO priority and shutter
  priority, each entered with its saved value (ISO 50 and 1/1000 s by default; menus in third stops, ISO 50-6400
  and 1/8000-1/30), from a top-bar button (long press: Auto) or an S / I tab on the fixed exposure cell (S⇄I on the
  shutter cell in Auto). Asked for by @iG0Lka_ru.
- **Xiaomi Photography Kit grip:** read over USB while the viewfinder is open (the grip's USB reading thanks to
  apos-fandango's Rawr X14U): the dial turns both ways (EV by default), the red button records, a long shutter
  press no longer opens the system camera, and the zoom lever zooms like the stock camera: one zoom from 0.6x across
  the lenses and the tele's optics (75-100 mm) to 16x digital on the tele, changing lens on the way (the picture
  jumps a little there), and on in HEVC / APV recordings on the lens in use (gyro stabilisation applies while at
  1x; zoomed in, the lens OIS takes over).
  Asked for by rayfon. Settings > Viewfinder & controls > Photography Kit (also on the settings home; both only
  while a grip is attached) chooses what the dial, lever, red button and half press do (the lever can also step
  lenses or move only the tele's optics). Without USB permission the shutter and lever work as keys.
- **Leitzphone ring:** the ring around the camera of the 17 Ultra Leitzphone zooms like the stock camera, focuses
  manually or sets EV, shutter, ISO or the tele's optics (Settings > Viewfinder & controls > Focus ring, only on
  phones that have it), with speed and direction settings (reversed by default). The ring's reading comes from the fork author's Tele
  Zoom (utalpt/x17u-telezoom). Asked for by Psychofedex.
- Each lens can keep its own frame count, look, tone and film.
- **Tap focus holds for** (Settings > Viewfinder & controls): 2, 4, 6, 10, 20 or 30 s, or until the next tap, before
  continuous AF takes over again (4 s, as before, by default). From apos-fandango's Rawr X14U (dd8556fa).
- **AF-L holds the lens by distance** once it has focused, where the camera reports a calibrated focus distance
  (some Xiaomi cameras drop an AF lock after a few seconds and refocus). From apos-fandango's Rawr X14U (f0b4127a,
  the native part).
- Manual ISO shows the standard numbers on the third stops (80, 160, 320, 640, 1250 instead of 79, 159,
  317, 635, 1270).
- **Top sheet:** the quick panel (AE / metering, highlights, detail, frames per lens) and the eye panels
  (MONITORING, VF CONTROLS) as one sheet docked at the top of the viewfinder, with tabs and one row of chips;
  a swipe down from the top third or the eye button opens it, and the scopes move out of its way (portrait and
  landscape). Exposure row with tap-to-set slider bar, RESET and UNDO; camera controls persist across restarts.
- AgX quick card with advanced grids, long-press help on controls; a dot marks a changed value on the film,
  AgX and tone cards.
- **Multi-lens camera** (just for fun, 17 Ultra): the MULTI button at the end of the photo lens bar (hidden by default: Fn > EDIT shows it) shows the 0.6x, 1x
  and 3.2x live at once in a 2x2 grid; one press saves a DNG from each ticked lens (a single frame each, or four
  stacked per lens with LOW ISO; no multiframe merge, so below a normal photo's quality), developed to JPEG in the background with the camera's own
  look and brightness. Tap to focus a lens; ISO, shutter, EV and white balance under the grid. Idea from Tadi Channel
  on Telegram (https://t.me/TadiBlog/1130) and Google's android/camera-samples.

**Film**
- **Film sheet:** turning FILM on opens the stocks as cards in tabs (presets, negative, cinema, slide, print
  paper, filter, grain, halation), with the tab's settings above them; tap a card to use it.
- **Hold a card to compare** without changing anything: the viewfinder splits down the middle, the look in
  use on the left and the held card on the right, with a line and both names. Halation cards fill the whole
  viewfinder, and grain cards open a **grain loupe** (the middle of the frame x4, the grain rendered at about
  a photo's pixel size, since the normal viewfinder renders the film too small for grain to show).
- **RESET** back to the preset in use (or the default look), with UNDO for 5 seconds; switching back to one of
  the last two stocks is instant (the film engines are kept).
- **ALL PARAMS** (the last tab of the film sheet): every film parameter in three rows in the sheet's space -
  sections, subsections, and the values five across. A section whose switch is off shows OFF and its values are
  dimmed (they stay editable); the idea comes from apos-fandango's Rawr X14U fork.
- **Film in video** *(in testing)*: Spektrafilm on every frame of SDR recordings up to 30 fps, in 4K and 1080p -
  the engine at about 960x540 inside the one-pass fast path, the film brought back to the video's size with each
  pixel's own detail; grain (new on every frame), DIR couplers and the camera diffusion (mist, glow) in a realtime
  form; halation, the scanner and the print diffusion photo only. On the 17U, 30 fps 10-bit with grain, DIR and
  Black Pro-Mist: 4K for 5 minutes with no dropped frames at 3.4-3.8 W. A FILM key and the film sheet in Video;
  with LOG / HDR, above 30 fps or a lens DCP the key shows why the film is left out.
- **A photo's look as a preset:** every JPEG now carries the processing recipe a DNG already carries (Ed's), and
  "+ FROM PHOTO" in the PRESETS tab (or Import look file in Settings) turns a JPEG or DNG taken with Rawr into a
  preset named after the shot's time and film, never saving the same look twice; JPEGs exported from the
  Renderer carry the edited look. The idea of keeping each shot's recipe comes from apos-fandango's Rawr X14U fork.
- Themes (Leica, Mono, Steel, Sage, Custom), button shapes, and a layout that stays upright in landscape.

**Viewfinder and settings**
- **Studio capture screen** (on by default; Settings > Display & Control > Layout > Classic brings back the
  previous one, described after Minimal): the options chosen before the shot (format, flash, film,
  multiframe, peaking in Photo; resolution, codec, fps, LOG, format, STAB in Video; LOOK is the key beside Fn, under it held sideways) in a row of keys above the
  picture; under it the exposure values, the lenses, the gallery, the shutter and **Fn**, which opens the other
  options in a row over the picture's foot, with a **DCP** key for the lens's profile (a tap lists them, a long press
  opens Settings > Lens). EDIT, at the end of the Fn row, arranges the screen:
  with it on, a tap on an option moves it between the two rows, a - hides any option, exposure value or lens (a +
  brings it back), a long press drags it along its row, and RESET puts the mode back as it came; Photo, Video and
  NIGHT each keep their own choice, also after Rawr is reopened; while EDIT is on, a card shows these gestures. On first
  start a card over the live screen offers Studio, Minimal, Classic or Original and the colour. What a key
  opens appears over the picture's foot, one at a time: the value tapes, the lists (FORMAT, CODEC, a lens's
  variants) as a row of keys, the LOOK / FILM sheet and VIEW. Keys in relief or flat (Settings > Display & Control
  > Layout, one page for the four layouts: Studio, Minimal, Classic or Original, the buttons, and the colours); what is in
  use takes the theme's accent (EMBER red by default, LEICA, MONO, STEEL, SAGE, AMBER, GREEN, BLUE or your own), also
  in the settings' icons and titles. Held sideways, the bottom layout kept or a panel beside the picture. The gallery
  button shows the newest photo or video, also in Video. **STAB** (Video) sets the gyro stabilisation.
- **Minimal capture screen** (Settings > Display & Control > Layout > Minimal; the idea and drawing of iG0Lka_ru
  (Telegram)): Studio with less around the picture. The exposure values in one slim line, the name beside the value;
  the row above the picture in a drawer, opened from a handle above the picture (a tap or a pull down; a swipe down on
  the picture's top third still opens the top sheet); no footer in photo (video keeps its time code row). Held
  sideways the values keep their keys. In every layout, a row above the picture with all its options hidden takes no
  room, and the controls under the picture spread over it.
- **Backing over the picture** (Studio and Minimal; iG0Lka_ru's request (Telegram)): Settings > Display & Control >
  Layout > Controls over the picture > Backing, 0-100% (55% by default): how dark the backing behind the values, the
  lenses and the shutter is where the picture runs under them (16:9 video, 3:2 and 16:9 photos); 0% is fully
  transparent.
- **Classic and Original** (Settings > Display & Control > Layout): Classic is the screen this fork called Original
  until 0.5.2-17u.29 (Ed's earlier controls with the fork's additions, described below); whoever used it stays on it
  after updating, and its DCP shortcut is now a **DCP** key in the top bar (a tap lists the profiles, a long press
  opens Settings > Lens). Original is Ed's capture elements UI as he ships it (his #188, #193 and #194, not a fork
  addition), with the fork's gyro stabilisation and Do Not Disturb while recording behind it; NIGHT and the flash
  are not there. In Settings > Display & Control, the options only the fork's screens use are greyed out while
  Original is on.
- **Settings:** a row with a switch that also opens a page has a divider between its name and the switch, and
  Multiframe and Film Simulation say what is inside (iG0Lka_ru's request (Telegram)); a double tap on a slider or on
  its value puts the default back.
- **MEM** (Studio and Minimal, Photo; iG0Lka_ru's idea (Telegram), like a camera's custom modes): five saved sets of
  photo settings - exposure mode with shutter, ISO and EV, white balance, AF or MF, the look and DNG / JPEG - from a MEM
  key in the row above the picture (off by default: Fn > EDIT, the + on MEM, then EDIT again). The list shows all each place holds; a tap
  applies it to the lens in use, a long press saves, renames (up to 8 letters, shown on the key) or deletes. BACK (also a
  long press on the key) returns to the settings before the first place; RESET sets auto exposure, EV 0, auto white
  balance and AF. Not in
  Classic or Original: Original stays Ed's screen as he ships it, so it keeps up with his updates; Studio and Minimal
  are where this fork tries new things.
- **Tap again for the next variant** (Settings > Viewfinder & controls, off by default; iG0Lka_ru's request, as
  Oppo's camera does): a tap on the lens in use steps through its variants instead of opening the list (the double
  tap option does it with two taps; one or the other).
- **Full screen** (Settings > Display & Control, on by default): the status bar hidden on the capture screen.
- **Clean viewfinder** (Classic capture screen): no look chips over the picture. A **LOOK button** left of the shutter (the gallery
  further out) shows the look in use, with a dot when its parameters were changed; a long press opens the Look
  settings. It opens a **look sheet** in the film sheet's format: the looks as swipeable cards, the parameters
  as tabs (TONE, COLOUR, OUTPUT; AgX RANGE, CURVE, LOOK and ADV) with RESET/UNDO; with Film on it opens the
  film sheet. PHOTO / VIDEO is a capsule.
- **Classic capture screen (Original until .29), values under the picture and a panel beside it held sideways:** in portrait the exposure
  values are labelled tiles under the picture, each opening its value tape in place of the lens row, and FILM, LOOK
  and WB open in the room of those tiles and the lens row; held sideways the controls stay under the picture
  with their labels turned (Settings > Viewfinder & controls > Keep the bottom layout in landscape, on by default;
  asked for by KavasCr on Telegram), or, with that off, form one panel beside the picture, laid out upright for either side, with the sheets over the picture, a camera switch on the lens row and,
  in Open Gate video, a large time code with the recording time left; the controls stay while recording Open Gate;
  the video codec at a tap in the top bar, from a list (HEVC, HDR10, DV, APV, RAW; a long press opens Settings > Video > Codec); an optional double tap on the lens in use for its next
  variant; a zoom chip counted from the 1x like the stock camera; three surfaces (Settings > Layout > Classic > Surfaces: Matte dark, Matte, Glass). `debug.rawr.ui_values_below
  0` brings back the previous layout.
- **Scopes:** translucent, borderless cards with the mode in the corner (LUMA, RGB, PARADE, VECTOR), lines at
  0/50/100% and clipping in red, and an **RGB PARADE** waveform mode; they hide while a film card is held. While
  recording with the controls hidden, they move to the picture's corner. *(Already in Rawr: Ed's #197.)*
- **Focus peaking that can stay on** (the viewfinder fix from apos-fandango's Rawr X14U, 13ca6b92): visible on the
  normal viewfinder and in manual focus; the PEAKING chip (VIEW > MONITOR) has OFF, FOCUS and ALWAYS (on in auto
  focus too, to see what the camera focuses on), and a PEAK LVL chip sets LOW / NORMAL / HIGH.
- **Scrub readout:** a slim capsule near the top of the viewfinder while a control is scrubbed.
- **Viewfinder Resolution (Photo)** and **(Video)** in Settings > Display, each its own: Photo High, Video Fast by
  default, so the GPU goes to the recording.
- **Back to the viewfinder in about a second** after leaving Rawr (gallery, home screen): the 17U often never reports
  the camera session closed, and Rawr waited 4 s for it before opening the camera again (now 1.2 s; the camera is
  closed either way).
- **Phone turned to the right:** the controls' text turns with the side the phone is turned to (it was upside down;
  reported by @kavascript).
- **Shutter Sound** (off by default): the system's camera sounds for photos and for the start and end of a
  recording, the start tone played before the microphone opens. Asked for by @iG0Lka_ru. On phones whose system
  asks for the sound (some regions require it), **Follow System Shutter Rule** decides whether that wins over
  the switch (on by default); found and written by Steve.
- **Voice Shutter** (Settings > Viewfinder & controls, off by default): say "Capture", "Cheese" or "Say cheese" to take a photo in
  Photo mode. An offline recognizer (Vosk's small English model, Apache-2.0) runs on the phone, only while the
  viewfinder is open; nothing is recorded or sent. Only the exact word fires (look-alikes such as "cheers" do
  not), so the pronunciation matters: "Capture" and "Say cheese" are the more reliable ones. Written by Steve.
- **Watch Remote** (Settings > Display & Control, off by default): the viewfinder on a paired Wear OS watch, which
  takes photos, through **Rawr Remote**, the watch app (`rawr17u-remote-wear-<version>.apk` on the release,
  installed on the watch). Written by Steve.
- **Settings by intent:** Photo, Look, RAW development, Video, Viewfinder & controls, Lenses, System, About, with a
  **search** whose index is generated at build time from the settings pages (a result opens its page with
  the setting highlighted). The controls for photo and video are under Viewfinder & controls, Storage and Backup &
  restore under System, the Renderer under RAW development; About, with Credits, on the home. The lens editor keeps
  the basics on the lens page and the sensor tuning under Advanced. *(Already in Rawr: Ed's #199 and #203, the
  search.)*

**White balance**
- **WB strip** (portrait): PICK, AUTO, MANUAL, the camera's presets, SENSOR and the TEMP / TINT rails in a
  strip just above the exposure row, instead of a panel over the middle of the viewfinder.
- **Pick neutral** (WB panel > PICK NEUTRAL, then tap something truly white or grey): Rawr measures that
  area and switches to Manual with the temperature and tint that make it neutral; warm picks correct about
  halfway, keeping some of the light's warmth. *(Already in Rawr: Ed's #198.)*
- **Manual WB renders with the requested gains as white**, so the JPEG matches the DNG (it took the HAL's
  own neutral before, a magenta cast). *(Already in Rawr: Ed's #142.)*

**Language**
- The interface in **Portuguese, Spanish, French, German, Italian, Ukrainian and Polish** (machine-made),
  **Turkish** (by @agabey_42), **Bengali** (by @arcticstellar) and **Russian** (machine-made, polished by
  Vete71ROK on Telegram), following the phone or chosen in Settings >
  System > Language, with **Export / Import language file** (JSON, English as
  the key) to correct a translation or add a language without a new build. The list of texts is generated
  from the sources at build time. The capture screen's keys, trays and newer texts, which were missing, are
  translated with AI in all ten; the credits say what each person did, in each language; the list is in
  alphabetical order. *(Already in Rawr: Ed's #200.)*

**Video**
- **Shutter as a speed** (asked for by itzdfplayer on Telegram): the video shutter reads 1/48 at 24 fps for 180°;
  Settings > Video > Shutter as an angle shows the angles. Its tape has a label on every value. The flicker-safe
  speeds 1/50, 1/100, 1/150, 1/200, 1/60 and 1/120 are on the dial (from apos-fandango's Rawr X14U, b40e9105); past
  30 fps it also goes to 1/50 and 1/30, which record at 30 fps, as the 17 Ultra's camera app does.
- **RAW video (testing)** (Settings > Video > Codec: RAW): the sensor's RAW frames, losslessly compressed (lossless
  JPEG / LJ92, as in compressed CinemaDNG) on the GPU with Vulkan compute (CPU NEON fallback, bit-identical; the
  first frame of each take is decoded back and checked), written with the sound to one `.rraw` file (the recording starts at once: its buffers grow while it runs); each frame
  carries its black and white levels, neutral, ISO and shutter, and the camera's lens shading map whenever it changes
  (the CinemaDNG conversion applies it as a GainMap, so the lens vignetting is corrected, and adds the lens distortion as
  WarpRectilinear where the camera reports one, the 0.6x on the 17U, with Settings' video distortion correction on;
  the Gyroflow log, if on, goes into the CinemaDNG folder). Open Gate only: the whole 4:3 sensor at 30 fps
  (4096x3072 on the 17U), the 4:3 Open Gate area above 30 fps (3408x2560), so framing to 16:9 or any aspect is done
  in editing. The viewfinder shows the camera's own processed stream while recording (no RAW development per
  frame), a **BUFFER nn%** readout warns before frames are lost, and Settings > Video > RAW > CinemaDNG converts a
  clip to DNGs and a WAV for DaVinci Resolve. On the 17U: 30 fps for 20 min 18 s in one take (36,420 of 36,420
  frames, 205 GB, ~5 W); 60 fps about 2 minutes, then a pause of a few minutes - the phone's storage slows down
  after about 35 GB written in a row (not the heat).
- **4K60 10-bit without dropped frames:** a fast path that demosaics, shades, white-balances, applies the
  look and writes P010/NV12 for the encoder in one GPU pass (0 dropped frames over 3 minutes, phone at
  ~4-5 W instead of ~8-12 W), with the encoder fed straight from the GPU.
- **APV** (Settings > Video > Codec, on phones with a hardware APV encoder): Advanced Professional Video
  (RFC 9924), 4:2:2 10-bit, every frame a key frame, on the phone's hardware encoder, through the same
  pipeline, audio, metadata and recovery as HEVC; MP4 files that open in DaVinci Resolve, FFmpeg and Klipp.
  The bitrate is set in bits per pixel per frame (3.7 by default: about 1.84 Gb/s at 4K60), at most 2.1 Gb/s;
  LOG is signalled as in HEVC. The encoder is prepared while framing: 4K60 LOG at 59.94 fps over a minute on
  the 17U.
- **Recording start at 30 fps and below:** the viewfinder runs at the recording's frame rate, so the 17U no longer
  stops the camera for about a quarter of a second at the press, which cost the first frames; the Dolby Vision
  encoder is prepared while framing, as HEVC's and APV's are.
- **60 fps sensor modes:** the blank rows they pad are left out of the viewfinder, metering and recording
  (`image.cropEdgesHighFps`), on the rear lenses and the front camera. *(Already in Rawr: Ed's #150.)*
- **Open Gate** at 60 fps records 3408x2560 (4:3), the same box as the viewfinder; 4096x3072 at 30 fps.
- **The tele's DCG and ISZ record at 30 fps** (their sensor modes run 30; at 60 the camera HAL aborted), with the
  fps button showing 30 there; the ceiling check is the-marox's from his PR #3.
- **Recording aspect ratios (cinema formats):** 1.43:1 IMAX 70mm, 1.66:1 European, 1.85:1 Flat, 1.90:1 DCI /
  IMAX digital, 2:1 Univisium, 2.20:1 Todd-AO 70mm, 2.39:1 Scope, 2.76:1 Ultra Panavision 70 and XPan
  65:24. *(Already in Rawr: Ed's #201.)*
- **1080p in one GPU pass:** the 2x reduced recording from the 4K crop through the same fast path as 4K
  (it took five passes), so it has the gyro stabilisation and Level horizon too.
- **Auto exposure while recording** in the fast path: Rawr AE measures a small image of every frame (the exposure
  stayed where a 4K recording began).
- **Gyro stabilisation** (Standard, Strong) and **Level horizon**, built on apos-fandango's gyro integrator
  from the Rawr X14U fork, in 4K and 1080p (with the film on, the frame moves but does not turn). The lens OIS
  is turned off only while the gyro stabilisation is applied; STAB on the recording line shows which one is
  steadying the picture (GYRO, OIS or OFF).
- **Recording figures as bars** (GPU, CPU, power, heat, the clip's size, free storage), none shown twice; held
  sideways, every figure in one column in the margin away from the shutter, nothing over the picture; in Open
  Gate, in the panel in place of the PHOTO / VIDEO strip.
- **Clean recording view** (controls fade out, a swipe shows them) and **Do not disturb while recording**;
  the scopes refresh about 10 times a second while recording, to leave the GPU to the video.
- **Diagnostics bundle with the recordings' journals:** the last five, a sample a second (dropped frames and why,
  encoder waits, time per stage), the video path taken and the phone's heat, since the release build can't read
  its own log.
- Light meter (lux, EV, colour temperature, flicker, laser distance), antibanding from the flicker sensor
  and a Gyroflow gyro log (.gcsv beside the video, RAW video's too), from the-marox's PR #1. The same PR saves the readings
  with each photo: lux, colour temperature, flicker and laser distance in the DNG's metadata, the barometer's
  pressure in the EXIF, and, with location tagging on, the lens direction from the compass (GPSImgDirection).
- **HDR video** (in testing; LOG on in the top bar, then the look button): HDR HLG, HDR PQ (HDR10, with static
  metadata) and the same two rendered by OpenDRT (HLG ODRT, PQ ODRT; OpenDRT v1.1.0 by Jed Smith, GPL-3.0, ported
  from Klipp's Kotlin port), 10-bit Rec.2020 with the BT.2020 matrix, ready to watch. OpenDRT keeps the highlights
  the plain curves clip. **Dolby Vision 8.4** (codec DV, on phones with a hardware Dolby Vision encoder) with the
  HLG profiles: the phone's encoder adds the Dolby Vision data to every frame; other players show the HLG.
- **Change lens while recording** (in testing): HEVC and APV, 1080p, 4K and Open Gate, rear lenses and front, in
  the same file; the picture holds still for 0.6-0.8 s per switch. In Open Gate the tele is resampled up 0.4% to fill
  the frame.
- **Front camera in the video** (in testing; the FRONT key, Settings > Video > Front camera > FRONT button, on by default): PIP, a box at the top of
  the recording, or DUAL, half of the picture as the stock dual video, drawn on the GPU in the picture's own encoding.

**Galaxy S23 Ultra**
- Faster lens switching (median 2.6 s to 0.6-0.7 s) and app launch: the camera stays open across lens
  switches of the same logical camera, and RAW10 buffers are probed up front. *(Already in Rawr: Ed's
  #140.)*

**Xiaomi 15 (by the-marox, PRs #2 to #5, #7 to #9, #13, #14 and #16)**
- GLES bridge for RAW16 where the Vulkan driver refuses the camera buffers, and for RAW10, whose packed MIPI
  plane the bridge's compute shader decodes to 16-bit on the GPU (no CPU copy, no downgraded preview); 60 fps
  only where a sensor mode
  delivers the RAW stream (on the 17 Ultra, the same check now holds the tele's DCG and ISZ at 30 fps); sensed flicker for AE; ToF focus and light-sensor WB (both also work on the
  17 Ultra); 1080p from the full sensor width. The mirrored-lens preview fix of #3 is *(already in Rawr:
  Ed's #150)*.
- The HEVC encoder prepared before the shutter and split YUV drop counters (#7, #8), the sensor mode behind a
  lens's fps ceiling named in the log (#9), the native build on a Windows host (#13). On the 17 Ultra they change
  nothing by default for HEVC (`debug.rawr.video_encoder_prewarm=1` and `debug.rawr.gles_bridge=1` turn the
  prewarm and the bridge on); the APV encoder always uses the prewarm.
- The 14 mm at 50 MP (RAW16 4080 wide) through the CPU upload, where the GPU paths gave a black viewfinder (#16).

**Xiaomi 15 Ultra**
- A **23mm DCG4** lens in the built-in profile, without root: the main camera's DCG sensor mode (14-bit) at
  4096x2560. From Alessio's lens profile, tested by him on his 15 Ultra.
- A **95mm 50MP HR** lens (asked for by 柴芜 on Telegram): the tele's 50 MP through a separate photo output,
  with the light binned 4080x3072 viewfinder at 30 fps instead of the full 8160x6144 one of the 95mm 50MP
  (High-res live). Each photo stops the viewfinder for about a second while the sensor switches mode. With Rexture it
  merges up to 8 frames at 50 MP (the HAL returns each in the corner of the buffer; the fork's own copy of Ed's
  full-size burst keeps that corner, where his burst drops it). The stream use case and buffer usage come from an
  Unspektrawesome lens profile, `current_mode` 1 from Ed's 95mm 50MP (#143). Tested on a 15 Ultra. The merge base is the
  sharpest of the first frames, as in Ed's burst (#171; in testing on the 15 Ultra).
- A **95mm 50MP HR Q** lens (in testing): the same with Rawr's own remosaic of the raw 50 MP quad-Bayer (Ed's
  Detail remosaic, as his Q85 for the vivo X200 Ultra's HP9 tele) instead of the HAL's, to compare the two.
- A **95mm 50>25** lens: the same, resampled to 25 MP. (No 200 MP on the 15 Ultra's tele: its 16320x12288 mode
  on the still ends in a camera error.)

**Renderer**
- Sensor CFA (RAW tab): Auto finds a Quad Bayer block mosaic tagged as Bayer (for example 50 MP Xiaomi 15
  Ultra DNGs from other apps) and remosaics it; large uncompressed DNGs open; optional Renderer icon in the
  app drawer and Settings > RAW development > Renderer. In Android's share and open-with list it carries the build's
  name ("Rawr 17U Renderer"), so several installed Rawr builds can be told apart.
- **Linear DNG** (EXPORT > Linear DNG): the Rawr demosaic of the open DNG (camera colours, before white balance
  and tone mapping) as a 16-bit float LinearRaw DNG with the original's colour data, EXIF and GPS, for raw
  developers such as Lightroom; white balance stays editable. Suggested by Internet Explorer for LOFIC DNGs. Not
  for 200MP DNGs.

### Porting notes (for Ed and other forks)

Where each fork feature lives, so it can be taken one at a time. "First commit" is where it starts on
`xiaomi-17u` (`git log --grep` with the feature's name finds the follow-ups, and every CHANGELOG entry names what
changed). **Generic** runs on any phone Rawr supports; **17U** depends on the Xiaomi 17 Ultra's camera (its vendor
tags, sensor modes or HAL behaviour) and is gated by lens profile or phone; **Needs** names what it depends on.
Credits are in the commits and in the code comments.

| Feature | Main code | First commit | Scope |
|---|---|---|---|
| RAW video (LJ92 on the GPU, `.rraw`, CinemaDNG) | `cpp/video/RawVideoWriter`, `RawVideoGpu`, `shaders/raw_video_lj92_*.comp`, `RawVideoConvert`; `jni/RawVideoJni.cpp`, `jni/RawLj92Fast.h` (NEON); `video/RawVideoRecorder.kt` (`RawVideoArea`), `video/RawVideoConversion.kt`, `ui/RawVideoMonitorSurface.kt`; `SessionEngine::setVideoRawFrame`, `CameraDeviceSession::setMonitorTargeted` | 7b8bb6fe | Generic (Vulkan compute; NEON fallback). Open Gate sizes come from the lens's `VideoResolutionMode.OPEN_GATE` |
| Long exposure to 120 s, countdown ends with the photo | `LensProfiles.kt` (`EXTENDED_SHUTTER_MAX_NS`), `CameraRouting.h` (`kExtendedShutterMaxNs`), `NativeCameraController::cameraCaptureStarted` (first-frame start clamp), `StillProcessingService.kt` | 64c1427c | Generic; the late start callback was seen on the 17U |
| Viewfinder Resolution Photo / Video | `SettingsModels.kt` (`viewfinderDivisor`, `videoViewfinderDivisor`), `CaptureSettingsSync.kt`, `DisplaySettings.kt` | 9f2caff7 | Generic |
| Camera stop waits 1.2 s | `NativeCameraController.cpp` (`stopRetireTimeout`, `debug.rawr.stop_close_ms`) | 54758dd4 | Generic; the missing close callback is the 17U's |
| Landscape right text | `CapturePrimitives.kt` (`DeviceLandscapeSide`), `CaptureRoute.kt` | a186b428 | Generic |
| Full-size stills keep manual WB | `CameraDeviceSession.cpp` (`CAMERA_STILL_WB_COPY`) | 26029f8a (apos-fandango 5d963407) | Generic |
| Tap focus holds for | `TapFocusHold.h`, `TapFocusPolicy.h`, `CameraFocusControls.cpp`, `TapFocusSettings.kt`, `CaptureSettings.kt` | 5630ff51 (apos-fandango dd8556fa) | Generic |
| AF-L hold by distance | `NativeCameraController` (`holdLockedFocusLocked`), `StillFocus.h`, `CameraRequestControls.cpp`, `CameraResultState.cpp` | f26ea408 (apos-fandango f0b4127a) | Generic; engages where focus distance is calibrated |
| APV video | `cpp/video/HevcEncoderSetup`, `MovMuxer`, `ApvLogMetadata.h`, `VideoEncoderPrewarm*` | e8bd1884 | Needs a hardware APV encoder |
| Photography Kit grip | `GripUsbReader.kt`, `GripSettings.kt`, `GripAttachActivity.kt`, `PhotographyKitSettings.kt` | fccdfd93 | Xiaomi grip over USB (any phone it attaches to) |
| Zoom like the stock camera (grip lever / dial, Leitzphone ring, zoom while recording) | `MainActivity.kt` (gripStockZoom, ringTurn), `integration/LeitzRing.kt`, `GripSettings.kt`, `cpp/camera/DigitalZoom.h` (videoLiveZoom), `native/video_pipeline` VideoDemosaic (setLiveZoom), `video/VideoRecorder.cpp` | 73fd9eed, 5d1aadb0, dde3e046, a2d75ab6 | Lens zoom factors from the lens ids ("0.6 ...", "1x ..."); ring: 17U Leitzphone |
| 1x 50>25 | `cpp/capture/ReducedRaw`, `StillBinnedCorner.h`, `profiles/xiaomi_17_ultra.json`, `LensProfileCodec.kt` | be1747d0 | Generic (lens profile photo output Half) |
| LOFIC lens and LOFIC Camera | `cpp/imaging/LoficGrab`, `jni/LoficJni.cpp`, `kotlin/.../lofic/*` | 537375aa, 4f2e0d98, 75853e98 | 17U; needs Anton Tretiakov's LOFIC RAW root module |
| LOFIC exposure at the shutter, gyroscope shutter limit, merged viewfinder | `lofic/LoficSaver.kt` (autoExposure), `lofic/LoficMotion.kt`, `cpp/imaging/LoficViewfinderMerge.h`, `native/raw_ingress/shaders/raw10_unpack.comp` (mergeLofic), `pipeline/RawCpuUploadPool.cpp` (gpuUnpack), `FrameSubmitCoordinator.cpp` (loficView) | de0fa778 | 17U; needs the same module |
| LOFIC multi-frame (consecutive pairs, stacked) | `cpp/imaging/LoficStack.h`, `cpp/imaging/LoficGrab` (follow), `jni/LoficJni.cpp` (stack*), `lofic/LoficSaver.kt` (Burst, moreFrames) | e9a448c4 | 17U; needs the same module |
| Digital zoom | `cpp/camera/DigitalZoom.h`, `encoding/jpeg/JpegAspectCrop.h` (zoomCrop, resizePlanes), `JpegCaptureWriter.cpp`, `native/video_pipeline` (videoZoomRect), `settings/model/DigitalZoomSettings.kt`, `ui/CaptureViewfinder.kt`, `ui/FocusControls.kt` | c180a45b | Generic (checked on the 17U only) |
| Capture screen: values under the picture, panel beside it held sideways, recording clock, camera switch, codec shortcut, surfaces | `ui/ClassicCaptureLayout.kt` (ValuesBelowPicture, turnedPanel), `ui/CaptureControls.kt` (RecordingClock), `ui/LensGroups.kt` (CameraSideSwitch), `ui/CaptureTopBar.kt`, `ui/VideoTimingMonitor.kt`, `ui/CaptureTokens.kt` (CaptureFlat), `settings/model/LensDoubleTapSettings.kt` | 6eca3142, 96a073fc | Generic (checked on the 17U only) |
| Dynamic Range Local (Steve) | `ProcessingRecipe.h`, `StillRenderSequence.cpp`, `RendererEngine.cpp` | a36bfa3e | Generic |
| S/I Toggle | `model/PriorityToggle.kt`, `PriorityToggleActions.kt`, `CaptureCompactControls.kt` | f98e3548 | Generic |
| HDR+ Bracketed (Ed's merge, reworked by Steve) | `capture/multiframe/Bracket*`, `MultiframeCaptureCoordinator` | 1e6a6194 | Generic; `-Prawr.hdrb=false` leaves it out |
| Merged bursts from the corner of the photo buffer (15U 95mm 50MP HR) | `session/SessionCornerBurst.cpp` (a copy of the plain path of Ed's `prepareFullSizeBurst`), `streams.photo.keepCorner` (`CameraRouting.h`, `CameraProfileJson.cpp`, `CameraContextMetadata.h`), dispatch in `SessionEngine::prepareFullSizeBurst` | see the CHANGELOG | Generic (any lens with `keepCorner`); Ed's burst unchanged |
| Watch Remote, Voice Shutter, shutter sound rule (Steve) | `wear/` (Rawr Remote), `integration/WatchRemote.kt`, `WatchRemoteProtocol.kt`; `integration/CameraSounds.kt` | 6a98ae3f; shutter sound 604ba56a | Generic (Watch Remote needs Wear OS) |
| Tele optical zoom 75-100 mm | `model/TeleOpticalZoom.kt`, `ui/TeleZoomControl.kt`, `ui/TeleZoomEdgeControls.kt`, `CameraDeviceSession.cpp` | 778ee536 | 17U (vendor tags found by Anton Tretiakov) |
| Photo aspect ratios | `model/PhotoAspect.kt`, `encoding/jpeg/JpegAspectCrop.h`, `JpegCaptureWriter.cpp`, `CaptureTopBar.kt` | 485a3603 | Generic |
| Video aspect ratios (cinema) | `video/VideoAspect.kt`, `video_pipeline/VideoCrop.h`, `SessionEngine.cpp` | 57372f10, 6026a5b5 | Generic |
| 4K60 10-bit fast path | `cpp/video/VideoFastPath`, `shaders/video_fast_yuv.comp`, `VideoRecorder.cpp` | 70181e75 | Generic shaders; tuned on the 17U |
| Gyro stabilisation, Level horizon | `geometry/Stabilizer.h`, `jni/StabilizerJni.cpp`, `video/StabilizerSensor.kt` | 507f4e87, d6251961 | Generic (apos-fandango's gyro integrator) |
| Linear DNG export (Renderer) | `convert/DngConverter.cpp` (writeLinearDng), `jni/RendererJni.cpp` (linearDng), `renderer/RendererExportCoordinator.kt` (exportLinearDng) | caa82332 | Generic |
| Clean recording view, DND while recording | `ClassicCaptureLayout.kt` (and the recording rate of the scopes) | 36752802 | Generic |
| Top sheet | `ui/ViewfinderQuickRail.kt`, `CaptureViewfinder.kt` | 1f66f6e1 | Generic |
| Film in video | `video/VideoFilmScale`, film variants in `VideoFastPath` and `shaders/video_fast_yuv.comp`, `VideoRecorder::runFilmEngine`, realtime diffusion in `native/spektrafilm` (`SpektraDiffusion.comp`) | 36a35cb6 | Generic shaders; tuned on the 17U |
| 1080p fast pass, scene meter in the fast pass | `VideoFastPath` (2x and meter variants), `VideoDemosaic::fastHalfGeometry` | 36a35cb6 | Generic |
| Film sheet, hold to compare, ALL PARAMS | `ui/FilmStockSheet.kt`, `ui/FilmStrip.kt`, `CaptureFilmEvent.kt` | 06d22725, 6eceae7e, afc69cc5 | Generic |
| Look from a photo (recipe in JPEGs) | `settings/preferences/PhotoRecipe.kt`, `settings/ui/LookFiles.kt`, `JpegExif.cpp` | cdaba1c7 | Generic |
| LOOK button and look sheet | `ui/LookSheet.kt`, `TonemapStrip.kt`, `CaptureControls.kt` | 98d0ecf7 | Generic |
| Settings search (build-time index) | `settings/ui/SettingsSearch.kt`, index task in `app/build.gradle.kts` | 86fa8c72 | Generic |
| WB strip, Pick neutral | `ui/WhiteBalanceSheet.kt`, `WhiteBalancePanel.kt`; `CameraWhiteBalanceControls.cpp`, `SessionFrameCallbacks.cpp` | 23cb118a, 660a5547 | Generic |
| Languages with export / import | `settings/ui/LanguageSettings.kt`, i18n JSONs, template task in `app/build.gradle.kts` | 4f3578d5 | Generic |
| Lens bar grouping and size | `ui/LensGroups.kt`, `DisplaySettings.kt` | 89e6c7d9 | Generic |
| Manual ISO standard numbers; shutter marked speeds | `integration/NativeCapabilityProjection.kt` | bb261bd7, b0f51138 | Generic |
| NIGHT mode | `night/NightPlanner.kt`, `night/NightSettings.kt`, `ui/NightPanel.kt`, `NativeCaptureScreenController` (startNight / stopNight), `StillCaptureCoordinator` (nightFrames), `SessionStillCapture.cpp` (stopLongExposureBurst) | d96a45db (apos-fandango 552a3dde and later) | Generic |
| Hot pixels (from 1/8 s) | `merge_rexture/shaders/rx_hot_detect.comp`, `rx_hot_conceal.comp`, `AndroidBurstCoordinator.cpp` (concealHotPixels; Rexture, HDR+, HDR+ Bracketed), `MergeProcessor.cpp`, `develop/HotPixelMemory.cpp`, `develop/HotPixelConceal.cpp` (findIsolatedHotPixels), `capture/single/SingleFrameCaptureDevelop.cpp` | 734923a5, 1612bf1c, fd226784, 14f81de2, cdbb1376, e94a5c5a, 858a54f4 | Generic (bursts and single photos) |
| Flash and torch | `CameraRequestControls.cpp`, `NativeCameraController.cpp`, `FlashSettings.kt`, `FlashTopBarButton` in `CaptureTopBar.kt` | 9a15b6cd (apos-fandango 88a36648 and later) | Generic where the camera has a flash unit |
| Focus peaking ALWAYS, PEAK LVL | `integration/OverlayTriggerManager.kt`, `RawDevelopRecorder.cpp` (focusDetailScale), `ui/ViewfinderQuickRail.kt` | a224913b (apos-fandango 13ca6b92), aabfb47e | Generic |
| Codec list, diagnostics journals | `video/VideoCodecSettings.kt`, `CaptureTopBar.kt`; `storage/ArtifactDiagnosticExporter.kt`, `video/NativeVideoRecorder.kt` | 2068a36e, 7d50647d | Generic |
| Auxiliary sensors, light meter, Gyroflow log (the-marox #1) | `integration/AuxSensors.kt`, `video/GyroflowLogger.kt`, `metadata/AmbientMetadata.h` | 7eb2e738 | Generic where the sensors exist |

### How 50 and 200 MP are reached

Xiaomi's HAL only delivers full-size frames to an output created with the vendor stream use case `0x80103`
(not listed in `availableStreamUseCases`), and the 200 MP stream also needs session operating mode `36868`.
The NDK can set neither, so these lenses run on Rawr's Java Camera2 backend, which sets both through
`OutputConfiguration` and `SessionConfiguration` (any lens with a use case or operating mode uses it
automatically). The rest is configuration, from the lens profile:

| | Viewfinder | Still stream | Notes |
|---|---|---|---|
| 50 MP (main, UW) | 4096x3072 binned | 8192x6144 | `current_mode` 0 and `xiaomi.remosaic.enabled` 1, scope **Still** only |
| 50 MP (tele) | 4080x3072 binned | 8160x6144 | `current_mode` 1, scope **Still** only |
| 200 MP (tele) | 4080x3072 binned | 16320x12288 RAW10 | use case `0x80103`, session op mode `36868`, `xiaomi.remosaic.enabled` 1 on the still |
| HDR video: HLG, PQ (HDR10 metadata), OpenDRT profiles, BT.2020 matrix | `tonemap/color/ColorSpace` (`Hlg`, `Pq`, `HlgOpenDrt`, `PqOpenDrt`), `shaders/color/cst.glsl`, `shaders/color/opendrt.glsl` (OpenDRT by Jed Smith, via Klipp), `tonemap.comp`, `ColorRenderProfile`, `HevcLogMetadata`, `ApvLogMetadata`, `MovMuxer` (`mdcv`, `clli`), `video_yuv_pack.comp` / `video_fast_yuv.comp` (BT.2020 matrix), `VideoLogProfile.kt` | ce52ed2b, a7afb252 | Generic; HDR10 static metadata needs an encoder that takes Main10 HDR10 (on the 17U, `c2.qti.hevc.encoder.hdr`), else the MP4 boxes alone carry it |
| Dolby Vision 8.4 (DV codec, HLG profiles) | `HevcEncoderSetup` (`prepareDolbyVisionEncoder`), `NativeAvRecorder` (`dvActive_`), `MovMuxer` (`dvvC`), `VideoCodecSettings.kt` | 2ef8785f | Needs a hardware Dolby Vision encoder that adds the RPU itself (`c2.qti.dv.encoder` on the 17U) |
| Change lens while recording | `VideoSession::switchLens`, `VideoProcessingResources::switchRaw`, `SessionEngine::noteLensSwitch` / `videoLensFits`, `VideoCrop.h` (`videoUnderfitRect`), `NativeCaptureScreenController.selectLens` | 40a8f1f9 | Generic; Open Gate needs each lens's RAW size in the camera characteristics |
| Front camera in the video (PIP, DUAL) | `video/VideoPip`, `shaders/video_pip.comp`, `video_pip_shift.comp`, `present.frag` (`dualMode`), `video/FrontPipOverlay.kt`, `ui/FrontPipButton.kt` | 4942741b | Generic; needs the front and a rear camera open at once (17U: 30 + 30 fps) |
| Viewfinder EDIT (hide, show, reorder per mode) | `ui/DockEdit.kt`, `DockLayout.kt` (hidden, order, reset), `CaptureTopBar.kt`, `CaptureCompactControls.kt` (`CompactParamRow`), `LensGroups.kt` | e4098ec9 | Generic (new capture layout) |
| Multi-lens camera (just for fun) | `multi/MultiLensActivity.kt`, `multi/MultiStack.kt` (LOW ISO stack), `LensGroups.kt` (MULTI), `RendererStore.kt` (`_EV`, `_MAN`), `LoficJpegQueue` | 639cb795 | 17U (logical camera 0 and its physical cameras); idea from Tadi Channel and android/camera-samples |

The full-size output needs a CPU + RenderScript reader (usage `0x100003`) so Xiaomi's cameraserver accepts the
unadvertised size; `200>50` adds GPU_DATA_BUFFER (`0x1100003`) so the GPU can read the frame in place. The
session also needs a small companion output in the session (without it every request fails). The still
request carries the full-size and companion outputs only; adding the binned RAW stalls the HAL. Details,
logs and the failed attempts are in [`docs/xiaomi-17u-50mp.md`](docs/xiaomi-17u-50mp.md).

An Android RAW based camera application with GPU image processing, film simulation, JPEG/DNG
capture, video recording, and DNG renderer.

Requires RAW camera access and compatible Vulkan hardware. General device compatibility is not yet established.

## Build

Use JDK 17, an Android SDK, and `uv` on macOS or Linux. Install the pinned components:

```sh
sdkmanager 'platforms;android-36' 'build-tools;36.0.0' 'ndk;29.0.14206865' 'cmake;3.31.6'
export ANDROID_HOME=/path/to/android-sdk
./gradlew :app:assembleDebug
```

Debug APK: `app/build/outputs/apk/debug/app-debug.apk`.
Install explicitly with `adb install -r <apk>`. The debug application ID is
`com.rawr.camera.debug`; release uses `com.rawr.camera`.

See [build and signing](docs/build.md), [native architecture](app/src/main/cpp/ARCHITECTURE.md),
and [native modules](native/README.md).

## Checks

```sh
./gradlew :app:testDebugUnitTest :app:testReleaseUnitTest :app:lintDebug :app:lintRelease
cmake -S tests -B tmp/host-tests -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build tmp/host-tests --parallel 4
ctest --test-dir tmp/host-tests --output-on-failure
uv run --no-project tools/release/repository_hygiene.py
```

See [host tests](tests/README.md) for dependencies and sanitizers, and
[offline replay](docs/replay.md) for the retained MoltenVK tools and limitations.


## License

See [LICENSE](LICENSE), [NOTICE](NOTICE), and [third-party notices](THIRD_PARTY_NOTICES.md).
