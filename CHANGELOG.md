# Rawr 17U changelog

Fork of [Rawr](https://github.com/adityawarmanfw/rawr) for the Xiaomi 17 Ultra.
Releases follow Ed's version: `0.5.1-17u.N`. Test work lands on `yuv-probe`
first and moves to `xiaomi-17u` once verified.

## 0.5.2-17u.31

Film in video (in testing): Spektrafilm on every frame of SDR recordings up to 30 fps, in 4K and 1080p, with a FILM key and the film sheet in Video; auto exposure that follows the scene while recording in 4K (it stayed where the recording began); 1080p in one GPU pass, now with the gyro stabilisation and Level horizon; a recording screen with the figures as bars, held sideways in one column away from the hand. From the debug builds since .30: 1x 50>25 Q and Tele 50>25 Q, 25 MP photos from the sensor's quad RAW; a shorter "Hold still" on the Q lenses; 1x 50>25, Tele 200>50 and Tele 200>25 behind a Comparison Lenses switch; Manual WB that keeps its colour after a lens switch, a MEM or reopening the app; Rawr in Android's camera list; DNG+JPG readable on the FILE key; the fork's options greyed out on the Original layout. Nothing new from Ed since .30 (his main is at #204). In testing: feedback is welcome.

- Film in video (in testing): FILM now works in Video, for SDR recordings up to 30 fps, in 4K and 1080p. Each frame goes through the Spektrafilm engine at about 960x540 inside the one-pass fast path (RAW to the encoder's YUV), and the film is brought back to the video's size with each pixel's own detail. Grain, DIR couplers and the camera diffusion (mist, glow) run in a realtime form; the grain is new on every frame, also with Animate off (the same grain on every frame looked like dirt on the lens). Halation, the scanner and the print diffusion stay photo only: they cost more GPU time than a frame has, and Settings > Film marks them "Photo only". On the 17U, 30 fps HEVC 10-bit with grain, DIR and Black Pro-Mist: 4K for 5 minutes with no dropped frames at 3.4-3.8 W a minute (highest reading 5.4 W), 1080p for 5 minutes with one dropped frame at 3.5-3.7 W.
- Film in video, how it fits in a frame (17U, 30 fps, 33 ms a frame): the photo engine on a full 1080p frame took 18 ms for the film alone, and the scanner (+13 ms), halation (+36 ms) and the exact print-style diffusion (+108 ms) could not fit. The camera diffusion got a realtime form (its glows summed on 1/4 and 1/16 size images and resolved once: +2.5 ms instead of +108). In 4K the engine at 1344x756 after the full video path still ran 27 ms a frame and 7-8.8 W, and the phone's heat step after about 90 s brought dropped frames; smaller engines measured 7.0 W (1344x756), about 5.7 W (960x540) and 4.9 W (576x324), and 960x540 kept the look. The last step moved the film into the one-pass fast path: a small pass bins the RAW into the 960x540 image the engine films, and the RAW to YUV pass gives each pixel the film's colour and tone with its own detail - 22.4 ms a frame in 4K and 3.4-3.8 W, where the full path with the same engine went from 5.3 to 8.0 W. Nothing is turned off during a recording, and the film engine is built while framing and kept, so a recording starts without waiting for it.
- Film in video, where it is left out: with LOG or HDR on (a film print is a display look), above 30 fps or with a lens DCP profile the recording keeps its picture without the film. The FILM key shows LOG, 30+ or DCP instead of ON, a notice says so on the viewfinder for a few seconds, and the viewfinder shows what is recorded.
- FILM in Video: a FILM key in the Fn row (EDIT moves it to the row above the picture; a long press opens Settings > Film), and the film sheet opens in Video as in Photo, when FILM is turned on or with LOOK. In Video the sheet leaves out what a recording does not run.
- Auto exposure while recording: in 4K the exposure stayed where the recording began - from a bright window to a dark room, the dark part came out very dark. Rawr AE only measured the frames of the full video path; the fast path (4K, now 1080p too) hands it a small image of every frame as well. On the 17U, bright window to a dark room: 1080p from 1/440 s at ISO 50 to 1/50 s at ISO 105; 4K from 1/370 s at ISO 50 to 1/100 s at ISO 95-163.
- 1080p in one GPU pass: the 2x reduced recording from the 4K crop goes through the fast path, as 4K does (it took five passes). On the 17U with the film, 20 s at 30 fps: 2.5-3.3 W instead of 3.3-5.4 W.
- Gyro stabilisation and Level horizon in 1080p: they only ran in 4K (the fast path); 1080p now has both. Level horizon, 1080p on the 17U: tilts of -2.7 to +5.6 degrees levelled on every frame, with the 1.1x zoom (room for about 9.7 degrees), no dropped frames. With the film on, the stabilisation moves the frame but does not turn it (no Level horizon).
- Recording screen: no figure shown twice (MIC, FPS, DROP and FREE were above and below the picture); GPU, CPU, power, heat, the clip's size and the free storage as bars, amber and red as they near their limit. Held sideways with nothing else on screen: every figure in one column in the black margin away from the shutter (the side the hand holds), nothing over the picture. Open Gate held sideways: while recording, the figures in the panel, in place of the PHOTO / VIDEO strip. One sound meter.
- 1x 50>25 Q and Tele 50>25 Q (experimental, 17 Ultra): the quad RAW of 1x 50MP Q and Tele 50MP Q, remosaiced by Rawr (Ed's Detail+ with his per-position correction, #191, #164, #166), then resampled to 25 MP before it is stored and merged, like 1x 50>25. On the 17U, indoor scenes: against 1x 50>25, a single frame has 13% less colour blotching and 22% more measured detail, and with Multiframe (17 frames) 8% less blotching and the same detail; against Tele 50MP scaled to 25 MP, 26% less colour blotching on a single frame and 15% less with Multiframe (25% less on plain areas). The Q photos have a bit more fine grain. Feedback welcome, especially in low light.
- Comparison Lenses (Settings > Photo > Capture > Comparison Lenses (test), off by default): 1x 50>25, Tele 200>50 and Tele 200>25 leave the lens bar unless it is on; the Q lenses take their place. On the 17U, Tele 50MP Q against Tele 200>50: about 30% less false colour, the same visible detail, the photo in after 2.8 s (3.3 s). They stay in the lens profile for whoever wants to compare.
- Q lenses, "Hold still": the camera now keeps 8 full-size frames for them (6 before; about 190 MB more while a burst comes in), so the burst's last frames no longer wait while Rawr remosaics the earlier ones (about 220 ms a frame). On the 17U, 1x 50>25 Q, 17 frames: "Hold still" 1.1-1.2 s, the first photo after opening the lens included (4.0-4.5 s in the first test build; 1.4 s with 6 frames, 2.4 s on the first photo). If a 12 GB phone runs short of memory, please report it: the 8 can come down.
- "Hold still" on bursts of short frames: no more seconds counting down. A burst at the viewfinder's shutter speed only knows its length frame by frame, and the count jumped (3.1 s, 0.7, 1.1, 0.1...); long exposures and stacks of long frames keep their countdown.
- Manual WB: after a lens switch, a MEM or reopening the app, the viewfinder could turn green, or the same temperature and tint gave a different colour, because the gains were worked out from what the camera's auto white balance saw at that moment. A lens that has no white balance from the camera yet now takes it as soon as the camera's AWB settles, and the temperature and tint are turned into the camera's colours through the sensor's own calibration (the one the WB readout already uses): the same values give the same white on every lens and after reopening, and going from Auto to Manual keeps the picture as it was. On the 17U: a MEM at 3350K -7 on the tele looked the same after switching to 1x and back, and after reopening the app.
- FILE key: DNG+JPG now fits (it was cut): in Classic in full, with a smaller, dimmer "+"; in Studio and Minimal at a readable size, with a smaller "+".
- Original layout: the options in Settings > Display & Control that only the fork's screens use are greyed out while Original is on, with "Not in Original (Ed's screen)." in their info: Light meter, DCP Quick Select, the exposure row, info bar and eye button switches, Keep the bottom layout in landscape, Lens Bar and Lens Button Size, the lens tap and double-tap variants, Pinch to zoom and Pinch while recording, Tele Zoom Control and Tele Zoom Always On. Original is Ed's screen as he ships it, and none of these reach it (reported on Telegram: pinch zoom did nothing there).
- Rawr as a camera app (itzdfplayer's request on Telegram): Android's "open the camera" actions now open Rawr, in Photo (STILL_IMAGE_CAMERA) or Video (VIDEO_CAMERA), so Rawr is offered where the system lets you pick the camera, as for the double press on the power button on ROMs that show that list. A Rawr already open comes to the front instead of opening twice; on a locked phone it asks to unlock first, then opens. On HyperOS the double press on the power button always opens Xiaomi's camera: the app it opens is fixed in a system resource that only root can change. The lock screen's camera shortcut can open Rawr instead, set once over adb (user guide, How-to). On the 17U (xiaomi.eu): Photo and Video from these actions, and from the lock screen shortcut the unlock, then Rawr in Photo.

## 0.5.2-17u.30

From Ed (Dec 9-11): his new capture screen (#188), here the Original layout, with a tray you can arrange (#193, #194); faster film grain and halation (#190); a Detail+ photo remosaic (#191); a Rexturation Grain option (#192); in his screen, aspect ratios, flash with a merged burst of flash-lit frames and a look strip, and settings search in the translated titles (#197, #198, #200-#204). In this fork: the previous Original is now Classic; a DCP key in Studio, Minimal and Classic; the capture screen's keys and the newer texts in all ten languages (the missing ones translated with AI); hot pixels repaired from 1/8 s, in HDR+ and in single photos (Tom's report); a settable backing behind the controls over the picture and a mark on settings rows that open more (iG0Lka_ru's requests); a double tap on a slider resets it; 1x 50MP Q and Tele 50MP Q, experimental 50 MP lenses remosaiced by Rawr instead of the camera, and a lens switch that no longer waits for their merge; the capture values open at once on a tap; 200 SF single photos back on the fast remosaic; the Front DAG framed full width; the flash burst at 30 fps on the 17 Ultra; a user guide. In testing: feedback is welcome.

- From Ed (Dec 9, his #188, #190, #191 and #192): his capture elements UI (#188): the lens in use marked with the accent colour, a quick controls drawer in three pages (Exposure, Image, Tools), a tap beside a ruler's value steps it, and a Customize drawer with sixteen accent colours; here it is the Original layout, as he ships it. Film grain, diffusion and halation run faster (#190). Detail+ photo remosaic (#191): Detail followed by a stage for thin lines and colour noise (in Ed's measurements 17-32% less colour noise, no thin-line false colour); this fork keeps Standard too, the 200 MP tele's default, which runs the fork's fast 4x4 path. Settings > Multiframe > Rexturation Grain (#192): Even or Full texture (the default), and Native RGB off by default.
- From Ed (Dec 10, his #193 and #194), in Original: the tray under the picture can be arranged in Customize (rows reordered, or dragged to float over the bottom of the picture; exposure controls as sliders, scrubbers, both or off; the gallery in the footer or beside the shutter); the screen scales down to fit a larger Display size; live values redraw only their own text; and a fix for the value scrubbers.
- From Ed (Dec 11, his #197, #198, #200, #201, #202, #203 and #204): his main took several of this fork's features (the scopes' Parade mode, Pick neutral, the ten languages, settings search, photo and video aspect ratios, and the flash and torch from apos-fandango's Rawr X14U); here the fork's versions stay where both exist. New from Ed: in Original, an aspect ratio button in the top bar with a three-column palette, and wide crops that run under a see-through tray (#201); flash with multiframe merges a burst of flash-lit frames, with the LED as a torch for the burst, the frame time capped at 1/60 s, the burst following the multiframe frame setting, and the EXIF flash tag on the merged photo; the torch at the camera's highest brightness (#202); settings search also matches the translated titles and the page paths (#203); in Original, an optional look strip above the controls, a flat Look drawer with the looks side by side, undo and redo for the look, and a bottom drawer whose height can be dragged (#204).
- Four capture screens in Settings > Layout: Studio, Minimal, Classic and Original. Classic is the screen this fork called Original (Ed's earlier controls with the fork's additions): whoever used it stays on it after updating. Original is Ed's new screen as he ships it; behind it the fork still runs gyro stabilisation and Do Not Disturb while recording, while NIGHT and the flash are not there. Its multiframe key also names Steve's HDR+ Bracketed. Studio, Minimal and Classic are unchanged by Ed's #188 and #193.
- DCP key: the "DCP · profile" shortcut beside the lenses cut the Front key. In Studio and Minimal it is now a DCP key in the Fn row: it shows the lens's profile (DEFAULT for the camera's own), a tap lists the lens's profiles in the tray, a long press opens Settings > Lens; Fn > EDIT moves or hides it. In Classic (with Settings > Display & Control > DCP Quick Select on) it is a key in the top bar, between WB and VIEW, lit when a profile is in use; a tap lists the profiles, a long press opens Settings > Lens. Classic's CONFIG label is no longer cut at its edges.
- Controls over the picture (Studio and Minimal; iG0Lka_ru's request on Telegram): Settings > Display & Control > Layout > Controls over the picture > Backing, 0-100% (55%, as before, by default): how dark the backing behind the values, the lenses and the shutter is where the picture runs under them (16:9 video, 3:2 and 16:9 photos); 0% is fully transparent. Classic has no backing there.
- Settings rows that open more (iG0Lka_ru's request on Telegram): a row with a switch that also opens a page (Multiframe, Film Simulation, Zero Copy, GPU Driver, and the film's DIR Couplers, Grain, Halation and Scanner) has a divider between its name and the switch, as Android's own settings mark these rows; Multiframe and Film Simulation say what is inside (the merge and its frames, the film stock).
- Settings sliders: a double tap on the slider or on its value puts the default back (it only worked on the name; on the value a tap opens the entry).
- Translations: the capture screen's keys, trays, MEM, the first-start card and the EDIT card, and the newer settings texts, in all ten bundled languages (Portuguese, Spanish, French, German, Italian, Russian, Ukrainian, Polish, Turkish and Bengali); the texts that were missing were translated with AI. The credits say what each person did, in each language, and Settings > System > Language lists the languages in alphabetical order.
- Hot pixels (reported by Tom on Telegram: coloured dots in night photos at 1/4 s, ISO 800): repaired from 1/8 s frames (was 0.5 s), in Rexture, HDR+ and HDR+ Bracketed bursts. A burst compares its first, middle and last frame (a pixel that stands out in two of the three, so flickering ones too), and its reference frame is also checked alone. Single photos of 1/8 s or longer get the hot pixels the bursts found on that camera, plus their own: one pixel far above every neighbour, or two touching ones. Only the JPEG: a single photo's DNG is left as the sensor gave it (in bursts, the frames are repaired before the merge, so their DNGs are too). In a dark room at 1/4 s, ISO 800: no visible dots left in the JPEG of a single photo (1x and 3.2x), Rexture and HDR+, two faint ones in HDR+ Bracketed (44 in an earlier test build); a charger's LEDs, faint ones included, untouched.
- 1x 50MP Q (experimental, 17 Ultra): a second 1x 50 MP lens that takes the sensor's quad RAW (sensor mode 11) and remosaics it in Rawr instead of the camera, with Ed's Detail+ remosaic (#191) and his per-position correction (#164, #166). On the 17U, in indoor test scenes it matches 1x 50MP in detail and colour, with slightly less colour blotching on plain walls and a bit more fine grain. Feedback welcome, especially in low light.
- Capture values (ISO, shutter, EV, WB, focus and the tele zoom): a tap opens the ruler at once; it waited for the double-tap window first (on the 17U about 0.4 s from the touch to the ruler, now 40-80 ms). A double tap still resets the value (auto, 0.0, the shortest zoom) and now also closes the ruler the first tap opened.
- 200 SF: single photos are back on the fork's fast 4x4 remosaic. When Ed's #191 came in, the 200 MP tele lenses were set to Detail, which on a 4x4 sensor runs the generic remosaic (about 16 s a photo); on the 17U the remosaic now takes 0.76 s. 200>50 and 200>25 were not affected.
- Classic's DCP key: a profile name longer than four letters fits (ADOBE showed as ADOB).
- Tele 50MP Q (experimental, 17 Ultra): the same as 1x 50MP Q on the tele: the sensor's other 8160x6144 mode (2) gives the quad RAW and Rawr remosaics it (Ed's Detail+ with his per-position correction) instead of the camera. On the 17U, in two indoor scenes: finer fabric texture than Tele 50MP, about 25% less colour blotching at high ISO, a bit more fine grain. Feedback welcome.
- 1x 50MP Q and Tele 50MP Q, white balance: in Auto WB the Q photos came out yellow. The camera measures the white balance on the photo itself, and in the quad sensor modes it reads the 2x2 pattern as if it were Bayer. The Q photos now take the white balance the viewfinder measured (plain Bayer), with the white balance hold Manual WB already used for full-size photos (from apos-fandango's Rawr X14U). On the 17U, same kitchen scene: R/B gains within 1.5% of 1x 50MP and Tele 50MP. Right after switching lenses the viewfinder's white balance takes a few seconds to settle.
- Front DAG (17 Ultra): its photo is 16:9 (the front camera's dual-gain RAW is a 4096x2304 sensor mode), and the capture screen framed it in the 3:4 box with black bars at both sides. A lens whose RAW is 16:9 or wider now frames its Full photo like a 16:9 photo: full width, under the controls, in Studio, Minimal and Classic.
- User guide (docs/guide, linked from the README): for people new to the app, part by part: about the fork, getting started, the capture screen, the settings menu by menu, how-to, problems and reporting, and a glossary.
- Flash burst on the 17 Ultra (with Ed's #202): Ed's burst asks the camera for 60 fps, which on the 17U moves the main sensor to its 4096x2560 video mode, so the merged photo had a black band at the bottom (512 rows). The fork asks 30 fps there, which keeps the viewfinder's sensor mode (frames up to 1/30 s). On the 17U, 1x, a dark room: the merged flash photo saved in about 6 s, no band in four photos.
- Lens switch after a 50 MP Q photo: switching from 1x 50MP Q to 3.2x (or from Tele 50MP Q to 1x) while the photo was still being processed froze the viewfinder until the merge ended (about 10-20 s). The new lens now opens as soon as the photo's frames are in (the merge goes on in the background); tapped during "Hold still", the switch waits for the frames. On the 17U, four photos with a switch each: every photo saved, the new lens opened at once.
- Classic's top bar (reported by Faisal Arnob on Telegram): after a lens switch the row above the picture could show its keys twice; it no longer does.
- Settings search: Follow System Shutter Rule is no longer listed on phones where Settings doesn't show it (the camera sound is not required there).

## 0.5.2-17u.29

From Ed (Dec 9): an even Rexturation grain (#185), and faster photo GPU stages (#186), capture path (#187) and film on photos (#189). In this fork: three capture screens in Settings > Layout, Studio (was New), Minimal (new, from iG0Lka_ru's idea) and Original (was Previous); MEM, five saved sets of photo settings with BACK and RESET, and a tap for the next lens variant (iG0Lka_ru's ideas); a long press on FLASH for the torch (Utpal's); names in the FORMAT list; LOFIC: a steady viewfinder, and a JPEG exposed like the camera's photo. In testing: feedback is welcome.

- From Ed (Dec 9, his #185, #186, #187 and #189): Rexturation keeps an even grain where its step is only noise (it left green grain and, in dark scenes, blotches); the viewfinder's CFA pass and AMaZE run lighter on the GPU (fp16 scratch where the GPU has it); the multiframe ring is filled straight from the camera's buffer (one full-frame GPU copy a frame instead of two, ~72 MB less at 12 MP) and the journal, DNG and 50 MP reload paths copy less; film on photos runs faster. His new capture elements UI (#188) continues his Prototype layout (#179, #182), which this fork has not taken.
- Minimal (the idea and drawing of iG0Lka_ru on Telegram): Studio with less around the picture. The exposure values in one slim line, the name beside the value (ISO 1600 · SS 1/101 · EV +0.0 · WB · AF); the row above the picture in a drawer, opened from a handle above the picture with a tap or a pull down (a swipe down on the picture's top third still opens the top sheet; opening Fn closes the drawer); no footer in photo, video keeps its time code row. Held sideways the values keep their keys.
- An empty top row takes no room (reported by iG0Lka_ru): in every layout, when EDIT hides all the options of the row above the picture, the row no longer leaves an empty band; the picture moves up and the lenses, the shutter and the modes spread over the room left.
- Names: New is now Studio and Previous is now Original, in Settings > Layout and on the first-start card, which offers all three.
- MEM (iG0Lka_ru's idea on Telegram, like a camera's custom modes; Studio and Minimal, Photo): a MEM key in the row above the picture, off by default: to turn it on, open Fn > EDIT, tap the + on MEM, then EDIT again to finish. It opens a list of five places, each line showing all it holds: the exposure mode with shutter, ISO and EV, the white balance, AF or MF, the look and DNG / JPEG. A tap applies a place to the lens in use (the lens is not saved; a value that lens doesn't have goes to the nearest one); a long press saves the settings in use on an empty place, or opens Save here, Rename (up to 8 letters, shown on the key) and Delete on a used one. The key shows the place in use, lit like the other keys that are on, or a dash. BACK (iG0Lka_ru asked for a way to undo a place) returns to the settings in use before the first place was applied: at the top of the list, or a long press on the MEM key. RESET, beside it, sets auto exposure at EV 0, auto white balance and AF, leaving the look and DNG / JPEG as they are. Not in Original: Original stays as close as possible to Ed's screen, so it keeps up with his updates; Studio and Minimal are where this fork tries new things.
- Tap again for the next variant (iG0Lka_ru's request, as Oppo's camera does; Settings > Viewfinder & controls, off by default): a tap on the lens in use steps to its next variant (1x Normal, DCG, 50MP, 50>25...) instead of opening the list. It and the double tap are one or the other.
- FLASH (Utpal asked on Telegram; Studio and Minimal, Photo): a long press goes straight to TORCH, another back to the mode it was in; a tap still steps OFF, AUTO, ON, TORCH.
- EDIT card (reported by iG0Lka_ru): it covered the keys on screens where the rows under the picture sit over it; it now sits in the middle of the room left free between the rows and any list opened, and held sideways it turns like the keys, between the Fn column and the panel beside the picture.
- FORMAT list: a short name under every ratio (IMAX, EUROPEAN, FLAT, DCI, UNIVISIUM, TODD-AO, SCOPE, PANAVISION; 35MM and SQUARE in Photo); the 1.85 alone showed ":1 FLAT".
- Fixes reported by iG0Lka_ru: with Original set to Classic, Studio and Minimal now open as themselves (they stayed on Original); the gallery button now opens the photo in the gallery's own task, so reopening Rawr comes back to the viewfinder on phones whose gallery stayed inside Rawr (reported on an Oppo; checked on the 17U).
- LOFIC viewfinder: no bright flash or flicker while a photo is taken (the viewfinder keeps the brightness it had before the shot until the exposure settles back), and none from the camera's exposure stepping on this lens either: the brightness shown follows it over about a second (in a room with colour-changing lights it went from 37-91 to 54-68 in 15 s; in steady light 73-74).
- LOFIC JPEG (in testing): exposed as the camera metered the shot (the DNG's BaselineExposure) plus 1.1 EV for the camera's own look, with the local tone mapping's roll-off for what the camera's photo burns; less shadow lift (1.5 EV, was 3), a lighter denoise and the camera's capture sharpening (when it is on in the camera settings). Against the normal 1x photo of the same scene: about 0.15 EV brighter in a room, with highlights matched; keyed on the scene before, it came out ~1 EV over it indoors and ~0.7 EV under it in daylight. The JPEG is named RAWR_<time>_LOFIC_R.jpg, like its DNG. Only the JPEG: the LOFIC DNG is unchanged.

## 0.5.2-17u.28

Settings > Layout, one page for the capture screen's look, with EMBER and full screen as defaults; a first-start choice of capture screen and colour; one LOOK button, also in sight held sideways; EDIT explains its gestures; Multi hidden from the lens row by default; RAW video with a Gyroflow log and the 0.6x's lens distortion in its CinemaDNGs. In testing: feedback is welcome.

- Settings > Layout (was Control Style, in Display & Control): New or Previous at the top; New shows its buttons (Flat, Relief), Previous its own choices (Classic or Compact, material, button shape, surfaces, viewfinder values); the exposure memory and the colours apply to both. The new layout's tone is now the theme's accent, shared by both layouts: its tones became themes, EMBER (its first red, warmer and softer than LEICA, now the default for both), AMBER, GREEN and BLUE, next to LEICA, MONO, STEEL and SAGE. A theme chosen before is kept; the new layout's own tone is not carried over, so a tone other than red needs the matching theme picked again. The New capture layout switch and the New layout rows under Controls are gone.
- One LOOK button (reported by Galițchi Cezar on Telegram): the LOOK key in the row above the picture is gone. Beside Fn, the disc opens Fn and the look's name is a key of its own: a tap opens the LOOK / FILM sheet, a long press its settings. Held sideways, the disc and the look's name share a slim capsule, the name under the disc as the phone is held (it was hidden there unless Fn was open). With flat keys LOOK stays a key in the option rows.
- First start: a card over the live screen to choose the capture screen (New or Previous: swipe or the arrows) and its colour; "Use this" keeps it, and Settings > Layout changes it later. Shown once, also to those updating.
- EDIT explains itself: while it is on, a card over the picture shows what each gesture does (a tap moves an option between the rows, - and + hide and show, a long press drags, RESET puts the mode back).
- Multi-lens: hidden from the Photo and NIGHT lens rows by default; Fn > EDIT shows it again (its + brings it back), and RESET hides it again.
- Full screen (Settings > Display & Control) is now on by default: the status bar's clock and icons hidden on the capture screen.
- RAW video: Settings > Video > Gyroflow gyro log now also records with RAW: <clip>.gcsv beside the .rraw, its time 0 at the first frame, and the CinemaDNG conversion copies it into the DNG folder, so a RAW clip can be stabilised in Gyroflow (as HEVC and APV already could).
- Lens distortion in the DNGs: with distortion correction on, where the lens profile has no calibration the DNGs now carry the camera's own one (Android's LENS_DISTORTION) as WarpRectilinear, as the JPEG already used it. On the 17U only the 0.6x reports one, about 45 px at the corners: its photos' DNGs and RAW video's CinemaDNGs now get it (checked on both). Adobe Camera Raw and Lightroom apply it; other editors may not.

## 0.5.2-17u.27

Ed's #183 (CPU alignment for Rexture); a new capture screen, on by default, that you can arrange (hide and reorder the options, values and lenses); Anton Tretiakov's second LOFIC phase (a merge guided by the Long, a new 16-bit float DNG); flash and torch, a NIGHT mode for tripod shots and focus peaking that can stay on, from apos-fandango's Rawr X14U fork; hot pixel repair for long exposures, pinch zoom while recording, a steadier recording start at 30 fps and below and a near-instant one in RAW video, stacked frames in the Multi-lens camera, the tele's edge controls held sideways, a format list on the codec button and more recording data in the diagnostics bundle. The new features are in testing: feedback is welcome.

- Synced with Ed's main: #183 (CPU alignment, Settings > Multiframe, with Rexture: the companions are aligned on the CPU while the GPU merges; Auto turns it on only on phones whose graphics chip is slow at alignment, learned from your shots). In this fork its value follows HDR+ Bracketed's after-shutter frames in what is sent to the merge.
- New capture screen (on by default; Settings > Display & Control > New capture layout off brings back the previous one). Above the picture, a row of keys with the options chosen before the shot: format, flash, look, film, multiframe and peaking in Photo; resolution, codec, fps, LOG, look, format and STAB in Video. Under the picture, the exposure values, the lenses, the gallery, the shutter and Fn, which opens the other options in a row over the picture's foot. EDIT, at the end of the Fn row, arranges the screen: with it on, a tap on an option moves it between the row above the picture and the Fn row (TORCH up and STAB down in Video, for example); every option, exposure value and lens shows a - to hide it (a + brings it back), and a long press drags it along its row; RESET, beside EDIT, puts the mode back as it came; tap EDIT again to finish. Photo, Video and NIGHT each keep their own choice, also after Rawr is reopened. The shutter, the modes, Fn, EDIT and SETUP don't hide, and the lens in use stays on the row. What a key opens appears over the picture's foot, one at a time, with the values and lenses still in sight: the value tapes, the lists (FORMAT, CODEC, a lens's variants) as a row of keys, now with larger labels, the LOOK / FILM sheet and VIEW. Keys in relief, or flat (Settings > Display & Control > New layout: button style), and a tone for what is in use (New layout: tone: White, Grey, Amber, Red, Green, Blue; Red by default), also in the settings' icons and section titles. Held sideways, with Keep the bottom layout in landscape on, the rows turn with their text upright; with it off, the options run down the picture's side and the rest is a panel beside it. The gallery button now sits beside the shutter in Video too, and gives way while recording. Multi is written as the other lenses, and held sideways with the bottom layout kept the labels fit their keys. STAB (Video) sets the gyro stabilisation (Off, Standard, Strong), and FRONT (Video, in Fn; Settings > Video > Front camera > FRONT button, now on by default) the front camera in the video. NIGHT's row moves up when something opens under it.
- Full screen (Settings > Display & Control, off by default): hides the status bar on the capture screen.
- LOFIC, second phase (in testing; by Anton Tretiakov, @designation-zero, PR #17): where a colour clips in the Long (green first, under daylight), it is rebuilt from the colours still clean in the Long, instead of the Short, whose noise is far higher at high ISO; the merge ramp follows the noise, edges keep their colour, and saturated lights fall back to the Short. The stack and the merge now run in native code for every LOFIC photo, frames are also aligned on the highlights, and the Renderer's denoise counts the frames stacked. The 16-bit float DNG takes Anton's layout: black 8, white 64000, the values clamped under the half-float maximum (the previous float file could overflow at high ISO in the corners, as Anton found). In Anton's measurements on the 17U at ISO 797, 4 frames: the green's noise where the Long clips went from 546-1061 to 248-263 Long DN, and to 263 from 1607 where only red stays clean. debug.rawr.lofic_guided 0 turns the guided merge off for comparisons.
- Flash and torch (in testing; from apos-fandango's rawr-xiaomi14u): a button beside the timer. Photo: OFF / AUTO / ON / TORCH. AUTO and ON let the camera meter with a pre-flash and fire on the photo, which is then a single frame (no merge); TORCH keeps the LED lit, so the merge still works. Video: the torch. The LED also lights a tap to focus as a focus assist. Checked on the 17U: the flash fired on the photo after a 1.1 s pre-flash.
- NIGHT mode (in testing; the planner, stop and Astro from apos-fandango's rawr-xiaomi14u): a third tab, PHOTO / VIDEO / NIGHT, for tripod shots. PLAN (AUTO / LOW LIGHT / ASTRO) and TIME (AUTO, 30 s to 6 min) in a row of chips at the foot of the picture, with the shot it will take and STEADY or TRIPOD from the gyro. The press plans from the viewfinder's exposure and merges frames of up to 8 s (Low light) or 15 s (Astro, short enough to keep stars as points), on any lens up to 30 s without changing its profile; it takes the scene a little brighter than the viewfinder, and more when the viewfinder's exposure was at its limit. During a run the shutter is a stop square (the frames in are merged) and the screen dims. ASTRO moves to the 1x and sets focus to infinity. Checked on the 17U: 4 frames of 8 s at ISO 640 in a dark room.
- Hot pixels in long exposures (in testing): the sensor's hot pixels showed as coloured dots all over NIGHT shots, and merging can't remove them (they sit on the same spot in every frame; the camera reports none). Bursts of frames of 0.5 s or longer now look for pixels far brighter than all their same-colour neighbours in both the first and the last frame (a star moves between them, a hot pixel doesn't) and replace them in every frame before the merge. Checked on the 17U: 5293 found in a 4 x 8 s shot at ISO 640, with about 80% fewer coloured dots in the JPEG than the same room before. Two hot pixels side by side (each the other's brightest neighbour) are now found too: in a dark 8 x 3 s shot at ISO 100, 39 repaired instead of 20.
- LOFIC DNG (at Anton Tretiakov's (Telegram) request): back to 16-bit float by default, in his layout (above), which keeps the finer shadow steps (Anton saw banding in the shadows with 16-bit integers). Ed's 16-bit integer layout stays as an option: Settings, "LOFIC DNG as 16-bit float" off.
- Focus peaking (from apos-fandango's rawr-xiaomi14u): now visible on the normal viewfinder (the edges were measured on a smaller picture and mostly fell under the threshold), and it stays on in manual focus. This fork adds a third state to the PEAKING chip (VIEW > MONITOR): OFF, FOCUS (while focusing, as before) and ALWAYS, which keeps it on in auto focus too, to see what the camera is focusing on; and a PEAK LVL chip (LOW / NORMAL / HIGH, the same setting as Settings > Display).
- Video shutter (from apos-fandango's rawr-xiaomi14u): the flicker-safe speeds 1/50, 1/100, 1/150, 1/200, 1/60 and 1/120 on the dial (at 60 fps: 1/100, 1/150, 1/200). Past 30 fps the dial now also goes to 1/50 and 1/30, which can't fit in a 60 fps frame: picking one records at 30 fps, as the 17 Ultra's camera app does (its 60 fps setting with 1/30 records 29.86 fps).
- Long exposures and flash photos wait for their own frame from the press (from apos-fandango's rawr-xiaomi14u): a viewfinder frame could otherwise be taken as the photo.
- Codec button: a tap opens a list of formats, HEVC, HDR10, DV, APV and RAW (DV and APV on phones with those encoders); a long press still opens Settings > Video > Codec. HDR10 records HEVC with LOG and a PQ profile (PQ ODRT unless a PQ one is in use); DV records Dolby Vision with an HLG profile (HLG ODRT unless HDR HLG is in use), and stays DV; HEVC or APV from HDR10 or DV turn LOG off.
- Pinch while recording (Settings > Display & Control, in testing): HEVC and APV recordings follow the pinch zoom (before, only the zoom set before recording was kept). No gyro stabilisation with it on, and at 4K60 a few frames can drop when the zoom leaves 1x (27 of 660 in our test; zoom inside the 4K60 fast path is still to come).
- Recording start at 30 fps and below: the 17U stopped the camera for about a quarter of a second at the press, because the viewfinder ran another frame rate, and the first frames were lost (gaps of 67 to 267 ms in our Dolby Vision tests). The viewfinder now runs at the recording's frame rate. The Dolby Vision encoder is also prepared while framing, as HEVC's and APV's are.
- Gallery button: shows the newest photo or video, and opens a video in a video player. LOFIC, Multi-lens and the Renderer's JPEGs now show there too (they never did).
- Multi-lens camera (just for fun): LOW ISO now takes four frames per lens and stacks them (aligned, each pixel kept where the frames agree within their noise), so its DNGs are cleaner and say so in their noise profile; the Renderer develops them with RCD. In our tests each lens's JPEG took about half the time.
- Tele held sideways with the bottom layout kept: with Tele Zoom Always On, the Wheel, Dial and Rocker now stay on screen at the picture's edge by the thumb, instead of the TELE tape (0.5.1-17u.24), and give way while Fn, a tape, a list, LOOK or VIEW is open.
- RAW video: a recording starts at once. It waited about 3.2 s at the press while 2 GB of buffers were set aside; they now grow while it records (0.10 to 0.24 s to start in our tests). At 60 fps BUFFER no longer nears 100% in the first seconds (at most 9 frames waiting in our test, 70 before, none dropped), and the start no longer shows the previous recording's last picture.
- Video shutter: the longest is now 0.3 ms shorter than the frame, as a shutter as long as the frame could break the cadence (1/60 at 60 fps, for example). Checked on the 17U at 4K60 in the dark: a frame every 16.64 ms.
- LOFIC: a fix to the native merge test, by Anton Tretiakov (@designation-zero).
- Focus tape in AF: its mark follows the distance the autofocus is at (it stayed at the manual position, often infinity).
- While recording with the controls hidden, the scope moves to the corner of the picture, and back above the controls when they return.
- Diagnostics bundle: it now carries the last five recordings' journals, with a sample a second (dropped frames and why, encoder waits, processing time per stage, denoise / defringe / highlight in use), the video path (the fast path, or why the full one was taken) and the phone's heat (thermal status and battery temperature). The release build can't read its own log, so this is what shows why a recording dropped frames.

## 0.5.2-17u.26

Ed's 0.5.2 (#175, #176, #180), HDR video (HLG, PQ, OpenDRT and Dolby Vision), lens changes while recording, the front camera in the video and a just-for-fun Multi-lens camera. Checked on the Xiaomi 17 Ultra; the new video and Multi-lens features are in testing.

- Synced with Ed's 0.5.2 and main: #175 (faster Rexture and AMaZE; the Ultra HDR gain map fitted on the GPU), #176 (the burst journal is written while the next frame is read back; the base DNG no longer holds the merge back) and #180 (Rexture Long Frames, off by default: up to two longer exposures right after the shutter for cleaner shadows; Settings > Multiframe, with Rexture). The version moves to 0.5.2. From #179 only the lens routes are taken (each lens knows the camera it streams from); its Prototype capture layout is not, nor #182 (lens variants and quick controls in that layout), as this fork has its own capture screen.
- HEVC 4K60: far fewer dropped frames in recordings that follow the zoom, while at 1x (23% were lost on the 1x). Those recordings always took the full processing path, which struggles at 4K60; at 1x they now take the 17U fast path (0 to 1 dropped frames per recording in our tests on the 1x and the 0.6x). Zoomed in, they take the full path. Zoom while recording is now on only while a Photography Kit grip is attached, or with the Leitzphone ring set to Zoom (it stayed on once a grip had been seen).
- Zoom while recording: below 1.03x counts as 1x, so the fast path and the gyro stabilisation come back when the ring or lever returns near 1x.
- Gyro stabilisation: now applies in recordings that follow the zoom while at 1x; zoomed in, the lens OIS takes over.
- OIS: turned off only while the gyro stabilisation is actually applied to the recording. It used to go off whenever Stabilisation was set, also in recordings the gyro stabilisation can't touch (Open Gate, the full processing path), which then had neither (reported by Internet Explorer on Telegram). The recording line shows STAB: GYRO, OIS or OFF (asked for by Internet Explorer).
- HEVC: when the encoder doesn't confirm the end of the file on stop (seen twice at 4K60 10-bit), the clip is now finished and kept with every frame encoded. It used to fail with "HEVC EOS timeout" and stay hidden in DCIM.
- Renderer: EXPORT now offers JPEG or Linear DNG. The Linear DNG is the Rawr demosaic (camera colours, before white balance and tone mapping) with the original's colour data, so Lightroom and other raw developers skip their own demosaic; white balance stays editable. Meant for LOFIC DNGs in Lightroom (suggested by Internet Explorer on Telegram); works on any DNG except 200MP. In testing: feedback from Lightroom users is welcome.
- HEVC 4K60, zoom while recording: the encoder's buffers are now set up when the recording starts, instead of mid-recording at the first zoom, which cost a run of frames. In our tests with 10 s of zoom: 4 frames lost on the 1x (24 before) and 2 on the 0.6x (68 before), at the moment of the switch. Still being worked on.
- RAW video: the .rraw now keeps the camera's lens shading map, and the CinemaDNG conversion applies it (GainMap, as in the photos' DNGs), so the lens vignetting is corrected in DaVinci Resolve and other DNG apps. Readers that don't know it skip it; the format is described in RawVideoWriter.h.
- LOFIC: photos taken in landscape are now saved in landscape (DNG and JPEG). The orientation came from the sensor alone, so every LOFIC photo was tagged as taken upright.
- HDR video (in testing): four new recording profiles in the LOG list (LOG on in the top bar, then the look button), all 10-bit Rec.2020 and recorded with the BT.2020 colour matrix: HDR HLG, HDR PQ (HDR10), and HLG ODRT and PQ ODRT, the same two rendered by OpenDRT. They are ready-to-watch HDR, not log footage for grading. The plain HDR HLG / HDR PQ use a simple curve (scene white at about 203 nits, a soft roll-off near the 1000-nit top); the ODRT ones use OpenDRT v1.1.0 by Jed Smith (GPL-3.0, "Standard" look, 1000-nit peak, scene mid grey at about 36 nits, white at about 275), which rolls highlights off gradually and takes very saturated lights towards white without changing their hue, with deeper shadows. In our tests the plain curves clip bright lamps that the ODRT ones keep. The OpenDRT shader is ported from Klipp's Kotlin port (Flabbjaxaren/klipp), with the HLG output of Klipp Lab. HLG plays as HDR in the gallery and in YouTube; PQ carries HDR10 static metadata (BT.2020 mastering display at 1000 nits, MaxCLL 1000, MaxFALL 400) in the stream and in the MP4. The viewfinder shows the HDR profiles flat, as with LOG: the HDR shows when the clip is played.
- Dolby Vision (in testing): a DV codec (Settings > Video > Codec, or the codec button in the top bar), on phones with a hardware Dolby Vision encoder (c2.qti.dv.encoder on the 17 Ultra). With HDR HLG or HLG ODRT it records Dolby Vision profile 8.4: an HLG picture plus the Dolby Vision data the phone's encoder adds to every frame. Players without Dolby Vision play the HLG. With the PQ and LOG profiles it records HEVC. Checked on the 17U at 4K30: Dolby Vision 8.4 with the data on every frame; one take lost a frame half a second in.
- Change lens while recording (in testing): the lens buttons stay on while recording HEVC or APV, in 1080p, 4K and Open Gate. The recording carries on in the same file; the picture holds still while the camera reopens (0.6 to 0.8 s per switch in our tests), and those frames are not counted in DROP. The front camera can join too, turned to stand as the recording began. In Open Gate the 17U's tele (4080 wide) is resampled up 0.4% to fill the 4096-wide frame. Not in RAW video, and not to the front camera while it is already in the picture (PIP / DUAL). Checked on the 17U: 4K HEVC, 1080p APV and Open Gate with switches among the 0.6x, 1x, 3.2x and front, each part at 30 fps with no dropped frames.
- Front camera in the video (in testing): Settings > Video > Front camera > FRONT button (off by default) adds a FRONT button beside the record button: PIP draws the front camera in a box at the top of the recording (upright, mirrored, rounded corners); DUAL fills half of the picture with it, as the stock dual video (bottom half upright, right half sideways), with the main picture centred in its half. The viewfinder shows it where it is recorded. Drawn on the GPU into the recording, with the picture's own encoding (sRGB, Rec.709, LOG or HDR). Not in RAW video; the front lens as the main camera turns it off. Checked on the 17U at 4K30: 30 fps, no dropped frames.
- Multi-lens camera (just for fun, 17 Ultra): a MULTI button at the end of the photo lens bar (or Settings > Capture > Multi-lens Camera) opens a screen with the 0.6x, 1x and 3.2x live at once in a 2x2 grid; one press saves a DNG from each ticked lens, developed to JPEG by the Renderer in the background after the screen is left (about 11 s per JPEG in our tests). Each lens gives a single frame through the phone's multi-camera stream, with no multiframe merge, so the quality is below a normal photo: it is for having the three views of one moment, not for the best picture. Tap a tile to focus that lens; ISO, shutter, EV and white balance under the grid. The JPEGs follow the camera's own look and brightness (night look from the DNG's exposure, EV kept, manual exposure developed as taken). Idea from Tadi Channel on Telegram (https://t.me/TadiBlog/1130) and Google's android/camera-samples (multi-camera sample).
- Renderer: JPEGs queued in the background (Multi-lens camera, LOFIC) keep rendering when Rawr is left, and coming back to the camera no longer jumps to the Renderer screen. DNGs with a standard NoiseProfile (as the Multi-lens camera's) are denoised; the lens distortion warp and the reading of DNGs with gain maps run on all cores.

## 0.5.1-17u.25

The LOFIC DNG now follows the layout Ed specified: 16-bit integers with black 1024 and white 65535, which Lightroom reads correctly (no more magenta in dark scenes), with the noise under black kept and lens shading corrected in the values. Also: Photo and Video each keep their own lens, the Renderer recognises LOFIC DNGs in either format, and APV in LOG no longer crashes on the vivo X300 Ultra. LOFIC runs on Anton Tretiakov's (designation_zero on Telegram) X17U LOFIC RAW root module and follows his specification: thanks, Anton.

- LOFIC DNG: the deep shadows no longer turn blue/magenta once the exposure is raised (reported by Internet Explorer on Telegram). The merge cut the noise under black at zero, which lifts the darkest values, the blue channel most; that noise now stays, on a pedestal the DNG's BlackLevel declares. Checked against a multi-frame DNG of the same scene, at ISO 50 and 797.
- LOFIC DNG: lens shading corrected, so the corners are no longer darker and orange in the JPEG and in raw developers. The correction is applied to the values themselves: as a separate map on top of the pedestal, raw developers that apply it before subtracting black turned the corners pink (reported by Internet Explorer).
- LOFIC DNG in Ed's layout: Ed (Rawr's developer) specified on Telegram how a LOFIC DNG should be written so every raw developer reads its black level: 16-bit unsigned integers, each value the merge times a fixed scale plus 1024 with no clamp to black, BlackLevel 1024, WhiteLevel 65535, the merge's saturation 800 under the white level, and BaselineExposure and NoiseProfile rescaled to match. It replaces the 16-bit float file, whose fractional black level Lightroom and darktable dropped, which turned dark scenes magenta (reported and tracked down by Internet Explorer, who confirmed in Lightroom that a whole-number black level removes it). Feedback from Lightroom and darktable users is welcome.
- Renderer: LOFIC DNGs are recognised by their camera model, so the 16-bit ones keep the metering, local tone mapping and denoise of the float ones; the denoise of the brightest areas works again (it had stopped in the previous debug).
- Renderer: on a LOFIC or float DNG, the RAW tab's Sensor CFA layout offers only Auto and Bayer. Picking Quad Bayer 2×2 or 4×4 blocks there failed the render with "Block CFA layouts are not supported for float DNGs"; a block layout saved before is put back to Auto.
- Photo and Video each keep their own lens: switching mode brings back the last lens used in that mode (it used to carry the lens across, e.g. 1x DCG or 50MP from Photo into Video), also after the app is reopened; exposure, white balance and focus are still remembered per camera, as before (requested by Lynette on Telegram).
- APV in LOG: no longer crashes on phones whose APV encoder hands out read-only buffers, as the vivo X300 Ultra does (report, diagnostics and the test there from Aleksander Szymczak on Telegram). The LOG colour fields are now rewritten on a copy of each frame.

## 0.5.1-17u.24

Ed's #171 (full-size multiframe takes the sharpest of the first frames as the base, also on the 15 Ultra's 95mm
50MP HR and HR Q), the video shutter as a speed, and a fix for the TELE tape held sideways.

- Multiframe at full size: the merge base is now the sharpest frame of the first 500 ms instead of the first one, which the shutter press can shake (Ed's #171). The 15 Ultra 95mm 50MP HR and HR Q take the same base (in testing).
- Held sideways with the bottom layout kept: with Tele Zoom Always On and an edge style (Wheel, Dial, Rocker), the TELE tape no longer stays over the picture; it opens and closes from the TELE cell.
- Video shutter: reads as a speed by default (1/48 at 24 fps for 180°); Settings > Video > Shutter as an angle shows the angles, in three figures (asked for by itzdfplayer on Telegram). The video shutter tape has a label on every value and shows the value under the index while swiping.

## 0.5.1-17u.23

The 15 Ultra's tele at 50 MP now merges (95mm 50MP HR, and HR Q with Rawr's own remosaic, in testing), the
controls stay under the picture held sideways (asked for by KavasCr), and the settings are reorganised. Checked on
the Xiaomi 17 Ultra and the Xiaomi 15 Ultra.

### Xiaomi 15 Ultra: the 95mm 50MP HR merges (in testing)

- With Rexture on, the **95mm 50MP HR** now merges up to 8 frames at 50 MP instead of taking a single photo. The HAL
  returns each frame in the top-left corner of the 16320x12288 buffer; Ed's full-size burst drops such frames as
  binned fallbacks, so the fork has its own copy of that burst (`session/SessionCornerBurst.cpp`, from the plain path
  of Ed's `prepareFullSizeBurst`) that keeps each 8160x6144 corner and merges the frames at that size. It runs only
  for lenses with the new photo stream field `keepCorner`; every other lens takes Ed's burst unchanged (kept apart
  from his code, as HDR+ Bracketed is).
- Tested on a 15 Ultra (25010PN30G): 4 and 8 frames merged (MF4, MF8) at 8160x6144 with the right colours and the
  full field of view, also handheld and in shade; 4 frames are in within about 0.7 s, and with 8 the viewfinder
  stops for about a second or less, as for a single photo. The 95mm 50>25 stays a single photo.
- **95mm 50MP HR Q** (in testing), a second lens to compare: the same 50 MP and merge, but without `current_mode`
  the HAL returns the tele's raw quad-Bayer in the corner and Rawr remosaics it itself, with Ed's Detail remosaic and
  per-position fit (`photoBlock` 2, `photoPhaseFit`, as his Q85 for the vivo X200 Ultra's tele, the same HP9 sensor).
  Corner-photo lenses keep the photo stream's colour layout for that corner (single photo and burst) instead of the
  viewfinder's. Tested on a 15 Ultra: single and MF8 photos with the right colours and no quad grid; an 8-frame burst
  with the remosaic is in within about 3 s. Which of the two looks better is still to be seen on real scenes.
- Tried and left out: Ed's separate photo session (#136, his suggestion), on the NDK and on Java Camera2 with the
  use case and operating mode; the 15 Ultra's HAL refuses a session holding only the 8160x6144 output.

### Held sideways: the bottom layout kept (asked for by KavasCr on Telegram)

- **Settings > Viewfinder & controls > Keep the bottom layout in landscape** (on by default): held sideways, the
  controls stay under the picture as in portrait and their labels turn (exposure tiles, lens buttons, REXTURE,
  FILM, the look button, the top bar); a long value such as the WB's takes two lines. FILM / LOOK and WB open under
  the picture as in portrait. Off: the panel beside the picture, as before. PHOTO / VIDEO and the small readout
  line under the controls stay upright. Checked on the Xiaomi 17 Ultra, held to either side, photo and video.
- The tele's edge controls (Wheel, Dial, Rocker) would run along the top of the picture there: the TELE cell's tape
  under the picture takes their place. Portrait is unchanged.

### Settings reorganised, About on the home

- The controls for photo and video (tap focus, pinch to zoom, tele zoom, Voice Shutter, Watch Remote, grip, ring)
  move from Photo > Capture to **Viewfinder & controls**; Storage to System, the Renderer to RAW development.
  **About** is on the settings home, with **Credits** for the people behind the fork's additions. Saved choices are
  unchanged.

### Leitzphone ring

- **Reverse the ring** (Settings > Viewfinder & controls) is now on by default. A choice already saved
  stays as it was.

## 0.5.1-17u.22

Ed's main up to #170 (chroma lowlight, merged with the LOFIC noise model), a 50 MP tele with a light viewfinder
on the 15 Ultra (asked for by 柴芜, in testing), the newer texts translated, and a fresh install starting on the main
camera. Checked on the Xiaomi 17 Ultra and the Xiaomi 15 Ultra.

### Xiaomi 15 Ultra: tele at 50 MP with a light viewfinder (in testing)

- **95mm 50MP HR**, a new lens in the 15 Ultra's built-in profile (asked for by 柴芜 on Telegram). The profile's
  95mm 50MP runs the full 8160x6144 RAW as the viewfinder (High-res live), heavy on the viewfinder and on
  processing. The HR lens keeps the binned 4080x3072 RAW10 viewfinder at 30 fps and takes each photo through a
  second output: it asks for the 16320x12288 size, and with `current_mode` 1 on the still the camera returns its
  remosaiced 8160x6144 frame in the corner of that buffer, which Rawr keeps. Each photo stops the viewfinder for
  about a second while the sensor switches mode and back.
  - Credits: the stream use case 0x80103 and the buffer usage 0x100003 come from an Unspektrawesome lens profile
    (Main 23mm 50MP 30 FPS: rawStreamUseCase 524547, rawReaderUsage 1048579; docs/xiaomi-17u-50mp.md);
    `current_mode` 1 from Ed's 95mm 50MP in the same profile (#143).
  - The 50 MP notes for the 17 Ultra (docs/xiaomi-17u-50mp.md) now map each value to the field of the
    Unspektrawesome profile export it was read from.
  - Tested on a 15 Ultra (25010PN30G): the tele's full field of view at 8160x6144, Bayer colours, repeated
    photos and lens switches. Without `current_mode` the corner stays quad-Bayer (purple); an 8160x6144 photo
    output fails every still.
- The viewfinder of such lenses (a photo output plus a fixed companion) no longer stutters: their results come
  after the RAW, and the pairer, holding one waiting image, dropped about 30 frames a second. They now keep up
  to 3 waiting, as the 17 Ultra's LOFIC lens does. The 17 Ultra's Tele 200>50, 200>25 and 200 SF have the same
  shape and take the same change (checked on the 17 Ultra: their viewfinders no worse).
- "Camera skipped full res - saved at 12 MP" no longer shows over these 50 MP photos: only a corner under 25 MP
  (a real fall back to the binned readout) counts.
- **95mm 50>25**: the same lens with the photo resampled to 25 MP (5768x4344), as the 17 Ultra's 1x 50>25. Tested
  on the 15 Ultra. No 200 MP on the 15 Ultra's tele this way: asking the sensor's 16320x12288 mode on the still
  ends in a camera error, so there is no 200>50 or 200>25 there.

### First start and notices

- A first start (fresh install) opens on the main camera, the 1x or 23mm, instead of the profile's first lens,
  the ultra-wide. Once a lens was used, Rawr still starts on the last one.
- The "Camera frames use the CPU copy path" notice shows once per install instead of at every start (on the 15
  Ultra every RAW10 lens takes that path).

### From Ed's main (#170)

- **#170, chroma lowlight:** the RAW denoise takes the lens shading into account (the corners, brightened by the
  shading correction, are no longer under-denoised), a noise gate for the site chroma and a bias test in the
  multi-frame output, with their Vulkan tests. Merged with the fork's two-part noise model of the LOFIC lens:
  both kept. Checked on the Xiaomi 17 Ultra: 1x in normal and low light, Rexture in low light, LOFIC Camera in
  low light and against the light; clean corners, no crash.

### Language: the newer texts translated

- 136 texts added since the translations were made (Photography Kit and Leitzphone ring settings, double tap,
  surfaces, RAW and APV video, HDR+ Bracketed, voice shutter, watch remote, backup, version and licences, among
  others) are now translated in all ten bundled languages, machine-made like the base translations (Turkish and
  Bengali keep their community texts; only what they lacked was added). Corrections welcome through Export / Import
  language file.

## 0.5.1-17u.21

A small update: the lens variant double tap no longer lost, the zoom chip counted from the 1x (asked for by rayfon, who also asked for the grip zoom), the Russian
translation polished by Vete71ROK, and changing exposure, white balance and focus while recording confirmed.
Checked on the Xiaomi 17 Ultra. No sync with Ed's main (still up to #169; his #170, chroma lowlight, waits for a
check against the LOFIC noise model).

### Lens variant double tap: no longer lost at times

The double tap on the lens in use (Settings > Viewfinder & controls > Double tap for the next variant) sometimes
opened the variants instead of stepping to the next one, more often in 16:9 (reported by iG0Lka on a Find X9 Ultra,
seen on the 17U too): the button's own double-tap detection was lost whenever the button was rebuilt between the two
taps. The lens bar now times the taps itself (300 ms) and opens the variants once no second tap came. A double tap
that switches to another lens only switches (it no longer opens that lens's variants), and with the variants open a
double tap on the lens button still steps to the next one; a single tap there closes them. Checked on the 17U (16:9
and Full, the 0.6 and the front variants); not yet on a Find X9 Ultra.

### Zoom chip: counted from the 1x

The zoom chip at the bottom of the picture now reads the zoom against the 1x, as the stock camera does, instead of
the crop of the lens in use (asked for by rayfon, zooming with the Photography Kit grip): it no longer jumps back to
1.0x when the zoom moves onto the 0.6 or the tele. 0.6 x 1.4 reads 0.8x; on the tele that moves its optics it stays
up and starts from the focal length in use (4.3x at 100 mm). Front lenses show the crop alone. Checked on the 17U.

### Exposure, white balance and focus while recording

Checked on the 17U: changing EV, ISO, shutter, white balance or manual focus while recording changes the video from
that moment. LOOK and FILM stay as they were when recording started.

### Language: Russian polished by Vete71ROK

- Russian: the community translation by Vete71ROK (Telegram) rewords 84 texts of the machine-made one so they read
  more naturally (among them FILM, PARAMS, LOOK and MONITORING now in Russian). Texts left empty in the file stay as
  they were.

## 0.5.1-17u.20

The capture screen redesign (portrait, held sideways, recording), the LOFIC lens's own exposure and multi-frame
stacking, digital zoom, zoom like the stock camera (Photography Kit, Leitzphone ring, while recording), the video
codec in the top bar, and the fixes below. Checked on the Xiaomi 17 Ultra. No sync with Ed's main (still up to #169;
his #170 comes next).

### LOFIC lens: its own exposure, four frames stacked, the merged picture in the viewfinder, a stripe fix

For the **1x LOFIC** lens (needs Anton Tretiakov's X17U LOFIC RAW root module; from his specification and his
feedback on the first version: auto exposure, merge point, multi-frame). Anton thanks JohnTheFarmer for MTM (Mod Tile Manager),
which sped up the module's development. Measured and checked on a Xiaomi 17 Ultra, 29-30 Nov.

**Tested on xiaomi.eu HyperOS builds 309 and 312 only.** Users on other builds (HyperOS 4 among them) report that
LOFIC does not work there: on builds other than these it may not work.

- **Measurements** the rest is built on (ISO 50-800): black levels Long 1024 / Short 64; Long read noise 0.88 DN at
  ISO 50 to 7.56 DN at ISO 800 (about 0.45 + 0.45 x gain, gain = ISO / 50); Short read noise 0.72 DN at every ISO (its
  gain is fixed, ISO only moves the Long); Long shot noise 0.43 x gain DN^2 per DN; Long/Short gain 207 x gain; the
  Long is linear up to its clip (ratio to the Short within 0.4% up to 15000 DN at ISO 50, within 1% at ISO 500). The
  DNG's noise profile and the merge gain use these.
- **Merge band 13000-14800** (Long DN above black; was 11000-14000): the Long is used right up to its clip. In the
  12000-13000 zone the noise is 15-20% lower, with no step at the transition.
- **Exposure at the shutter (Auto):** the camera's AE, made for one exposure, left the Short far from full (in
  daylight about 2.9 EV less than it can hold). In Auto the photo now measures the Long/Short pair it has and takes
  its own: the shutter is lengthened until the Short's 99.9th percentile sits 0.75 EV under its clip; ISO goes above
  50 only if the shutter reached its limit, and only until the Long reaches its clip (ISO 800 at most). Window scene:
  1/1244 -> 1/266 at ISO 50 (+2.2 EV). It adds about 0.3 s to the shot. The DNG's BaselineExposure is lowered by the
  same amount, so the photo is as bright as the viewfinder showed. Manual, S and I are as before.
- **The longest shutter comes from the gyroscope** (was a fixed 1/30 s): what keeps the picture within 2 pixels at
  the phone's turn rate in the half second before the shot, never shorter than the camera's own exposure, 1/8 s at
  most. A steady turn (a pan) counts in full; the shake around it is divided by 4 for the lens stabiliser (2 stops:
  a cautious figure, not a measured one). The frames of the photo are then compared by how far the phone turned
  during each one's own exposure, and the steadiest is the one the others are stacked onto (next point).
  Checked with one frame per photo: resting 1/14 s, hand-held 1/20 s and a slow pan shortened to about 1/33 s, all sharp; a shaken phone
  shortened down to the camera's own exposure. (Before the frames were chosen, one hand-held photo at 1/20 s came
  out soft.) `LOFIC_AE` in the log says what was measured, asked for and kept.
- **Multi-frame: four pairs stacked** (Anton's suggestion: the Long and the Short stacked with the same alignment).
  A photo takes 4 consecutive pairs at one exposure (33 ms apart; the burst takes 0.15-0.45 s, in Auto counting its
  change of exposure), in Auto, Manual, S and I. Each frame is aligned to the steadiest one on the Long, in whole
  Bayer cells so every pixel keeps its colour: one shift for the frame, one per 256-pixel zone (a hand turns the
  phone as well as moving it: 16 pixels of difference from corner to corner between frames 0.3 s apart), one per
  64-pixel tile; the Short takes the same shift. A frame joins the average only where it agrees with the reference
  within the noise (over 3x3 cells; on the Short where the Long is clipped), elsewhere the reference stands alone.
  Measured: noise in flat shadows 0.56 of one frame's (0.50 would be all four frames everywhere); a hand moving
  through the frame leaves no ghost; fine detail that does not match to the pixel stays the reference's, so it is not
  softened, and is not denoised either (in a detailed interior about 55% of each extra frame joins). The stack takes
  0.5-0.7 s. The DNG's noise profile is divided by the frames averaged. `debug.rawr.lofic_frames` sets the number
  (1-8; 1 = one frame, as before), `LOFIC_STACK` in the log says what each frame's shift was and how much of it
  joined, and `debug.rawr.lofic_dump 1` keeps the pairs of a photo for analysis. Own code (`imaging/LoficStack.h`),
  no part of the app's multi-frame merge.
- **The viewfinder shows the Long and the Short merged** (GPU, in the RAW14 unpack, same band as the photo), read as
  one exposure with a higher white level: highlights above the Long's clip keep their colour instead of clipping to
  white, up to 3.7 EV above it at ISO 50 (4 EV at most). Still 30 fps (1-4 ms per frame to bring the Short in). The
  scene meter reads the frame as before, so Rawr AE, the key and the WB sampler are unchanged. With a fixed manual
  exposure the screen still clips what is brighter than its white. `debug.rawr.lofic_vf_merge 0` turns the merge off.
- **Fix: faint stripes and a colour cast in deep shadows in the LOFIC viewfinder.** The GPU RAW14 unpack read the six
  low bits wrong on the 17U's Adreno whenever their three bytes spanned two 32-bit words: 29% of the pixels, in
  columns 5, 6, 7, 10 and 11 of every 16. The bits are now read by position; the probe (`debug.rawr.raw10_parity 1`,
  line `RAW14_PARITY`) finds no differing pixel. Photos were never affected (they are unpacked on the CPU).
- The LOFIC DNG is stored on the Short's scale, with its brightness in BaselineExposure: apps that ignore that tag
  show it several EV dark (raise the exposure there; nothing is lost).

### Digital zoom

- **Pinch the viewfinder** for up to 16x on the lens in use (Settings > Photo > Capture > Pinch to zoom). Each lens
  keeps its own zoom; a chip on the viewfinder shows it, and a pinch that ends under 1.05x goes back to 1x. There is
  no automatic lens change (Rawr's lens switches are not seamless).
- **Photos:** the JPEG is the zoomed area, resampled (Catmull-Rom); the DNG stays the whole frame, with the zoom in
  the EXIF DigitalZoomRatio (raw editors treat a DNG crop as the image's edge, so none is written).
- **Video (HEVC and APV):** the zoom set before recording is recorded and stays fixed during the take (1080p and 4K
  from a 1522x856 window at 2.5x, Open Gate from 1624x1218, Lanczos resampling); with the grip's or the ring's
  stock-camera zoom it can also change during the take (below). RAW video is not zoomed (its frames are stored
  whole). Gyro stabilisation is not available while zoomed.
- Tap focus, spot metering and the face boxes follow the zoomed picture.

### Zoom like the stock camera: Photography Kit lever and dial, Leitzphone ring

Asked for by rayfon in the Telegram group: the grip's zoom lever zooming gradually across the lenses, as on the
stock camera. Checked on a Xiaomi 17 Ultra Leitzphone with the grip, 30 Nov.

- **One zoom across every lens**, against the 23 mm main camera: the 0.6x with digital zoom up to 1x, the 1x up to
  the tele, the tele's optics from 75 to 100 mm (3.2x to 4.3x), then digital zoom on the tele up to 16x of it (68x).
  At each lens's own zoom the lens changes (the variant each was last left on, as on the lens bar), so the picture
  jumps a little there, as Rawr's lens changes are not seamless; the lens left behind goes back to 1x.
- **Photography Kit:** Settings > Viewfinder & controls > Photography Kit > Zoom lever "Zoom like the stock camera"
  (the new default; the previous choices stay), and Dial "Zoom (all lenses)". Held, the lever zooms 2% every 60 ms
  (about 6 s from 0.6x to 4.3x); the dial 6% a click. The grip's key events (without USB) follow the same setting.
- **Without digital zoom** (RAW video, or Pinch to zoom off) the lever changes lens at once and moves the tele's
  optics, as "Lenses + tele zoom" does.
- **While recording (HEVC / APV)** the zoom goes on, digitally, on the lens in use (a lens change would restart the
  session and end the take; on the tele the optics move too): Photography Kit > Zoom while recording, on by default.
  A recording made so is built to follow the zoom frame by frame (the whole record area demosaiced 1:1 and
  resampled, each frame's window inside it), so it has no gyro stabilisation and does not take the 17U's fast video
  path. Off, the zoom stays fixed at the start, as before. Checked at 1080p30 on the 0.6x, 1x and tele.
- **Leitzphone ring** (asked for by Psychofedex in the Telegram group): on the 17 Ultra Leitzphone the ring around the camera is read too (an optical tracking
  sensor the system passes only to the stock camera, but any app can read; the same reading as the fork author's
  Tele Zoom, utalpt/x17u-telezoom). Settings > Viewfinder & controls > Focus ring (only on phones that have it):
  Zoom like the stock camera (default, about a turn from 0.6x to 4.3x), Manual focus (a turn across the range), EV,
  Shutter or ISO (12 steps a turn), Tele zoom (half a turn from 75 to 100 mm) or Nothing; speed Fine / Normal /
  Fast, and Reverse the ring for either hand. Read while the viewfinder is in front.
- `STOCK_ZOOM` and `RING` in the log say what each step did.

### Capture screen: values under the picture, a panel beside it held sideways, a recording clock

New layout of the compact capture screen (on by default; feedback welcome). `adb shell setprop
debug.rawr.ui_values_below 0` (then restart the app) brings back the previous layout.

- **Portrait.** The exposure values (ISO, shutter, EV, WB, focus) are **labelled tiles under the picture** instead of
  a row over it; touching one opens its value tape in place of the lens row. **FILM, LOOK and the white balance open
  in the room of those tiles and the lens row**, so the picture stays whole. In video the line under the controls
  holds what a recording needs (sound, real fps, drops, free storage, heat), and while recording the top bar gives
  way to the time code and those figures.
- **Held sideways.** The values, lenses, shutter and PHOTO / VIDEO form **one panel beside the picture**, laid out
  upright for the side the phone is turned to. FILM / LOOK / WB open **over the picture** at its full length; VIEW
  and the top bar's other menus open at the top of the picture; the top bar stays at the phone's top edge with each
  button turned; the compact scope sits in the top corner at the phone's top end.
  - Photo: multiframe, FILM and LOOK in one row, then the gallery and the shutter.
  - **Open Gate video: a large time code**, the recording time the free storage allows at this video's data rate
    (HEVC: the bitrate set; APV: approximate; RAW: the free space), an upright sound meter, the record button and
    LOOK; FPS, DROP and TEMP under them.
  - 16:9 video: the time code at the top of the picture, the read-out in the panel's outer corner.
  - The lens row shows one side's lenses and ends with a **camera switch**; each side remembers its lens, and two or
    more front entries all show.
- **While recording** the controls step aside only when the picture runs behind them (16:9 and narrower); in Open
  Gate they stay.
- **Video codec in the top bar**: HEVC, APV (with a hardware encoder) or RAW at a tap; a long press opens Settings >
  Video Encoder.
- **Lens bar option: a double tap on the lens in use steps to its next variant** (10x, H10x, 20x...), as the Find X9
  Ultra's stock camera does. Settings > Viewfinder & controls > Double tap for the next variant, off by default (with
  it on, a single tap on the lens in use opens its variants a moment later). Asked for by iG0Lka; checked on the
  17U's front variants, not on a Find X9 Ultra.
- **Surfaces**, Settings > Control Style > Surfaces, applied live: **Matte dark** (the default) flat neutral grey, no
  edge; **Matte** the same, lighter; **Glass** slightly lighter at the top with a thin lit edge. A surface already
  chosen is kept. The theme colours are unchanged.
- The top bar names its last three buttons (WB, VIEW, SETUP); the tele's focal-length tape opens in place of the lens
  row.

### Photography Kit settings only while the grip is attached

- The Photography Kit entries (settings home, Viewfinder & controls) show only while a grip is attached (they stayed
  after the first time one was seen), and the Controls group only when the grip is read over USB.

### Xiaomi 15: the 14 mm at 50 MP (RAW16 4080 wide) - the-marox, PR #16

- The 14 mm 50 MP viewfinder is black on the Xiaomi 15 (dada): the driver refuses every RAW16 AHB, and the GLES
  bridge that carries the RAW16 fallback packs zeroed frames in this geometry. That geometry now reads through the
  CPU upload (`RAW_INGRESS_CPU_UPLOAD ... reason=dada_raw16_4080_compat`), the route the debug build has been verifying:
  both GPU ingress branches in FrameSubmitCoordinator::ingestRaw stand down for it, so the frame never reaches the
  bridge. The 23 mm and the 59 mm read 4096 wide and keep the GPU path, and a lens switch re-evaluates it. Backed out by
  `debug.rawr.raw16_cpu_compat=0`, forced on any device with `=1` (pipeline/Raw16CpuCompatPolicy.h). No "CPU copy
  path" notice: this is a validated decision, not a degradation the user can act on.
- `Pipeline/Raw16CpuCompatPolicy.h` ships with its host test (`raw16_cpu_compat_policy_test`).

### MONO theme: PHOTO / VIDEO label readable

- With a light accent (the MONO theme) the active mode in the PHOTO / VIDEO capsule was white text on a white
  fill. It now uses the on-accent colour, as the lens buttons do.

### RAW video: Settings > Video no longer freezes

- With the RAW codec selected, **Settings > Video** could freeze until Android offered to close the app ("isn't
  responding"): the page listed the `.rraw` clips with a query on the main thread, which takes seconds when the
  phone's media provider is busy (after long recordings, conversions or large deletions). The list is now read in
  the background and shows a moment after the page. Seen and checked on the 17U.

### Xiaomi 15 Ultra: 23mm DCG4 lens

- A **23mm DCG4** lens in the built-in 15 Ultra profile, without root: the main camera's sensor mode 24 (DCG, 14-bit,
  fixed levels 1023 / 16383) with session operating mode 37379, the 16:10 picture (4096x2560: the bottom 512 rows
  of the 4096x3072 buffer are left out). From Alessio's lens profile, tested by him on his 15 Ultra; the other
  lenses are unchanged. Not checked on a 17 Ultra (it has no effect there).

## 0.5.1-17u.19

RAW video (testing), long exposures up to 120 s, a separate Video viewfinder resolution, three features from
apos-fandango's Rawr X14U, and the debug-build additions below (LOFIC, 1x 50>25, APV, grip, S/I values, Local dynamic
range). Checked on the Xiaomi 17 Ultra. No sync with Ed's main (still up to #169).

### RAW video (testing)

- **Settings > Video > Codec: RAW.** The camera's RAW frames are kept as the sensor gives them, losslessly compressed
  (lossless JPEG, LJ92, the same coding as compressed CinemaDNG) and written with the sound to one `.rraw` file in
  Documents/Rawr RAW. Each frame carries its black and white levels, neutral (white balance), ISO and shutter.
- What it records: Open Gate. At 30 fps the whole 4:3 sensor (4096x3072 on the 17U's 1x); above 30 fps the 4:3 Open
  Gate area of the faster sensor mode, as HEVC and APV record it (3408x2560). The resolution (OPEN) and aspect (Full)
  buttons are fixed with RAW: crop to 16:9 or any aspect when editing.
- Compression runs on the GPU (Vulkan compute) with the CPU (NEON) as fallback, bit for bit the same; the first frame
  of every take is decoded back and checked. The camera's frames are copied once, straight into GPU memory, and
  written on their own thread.
- While recording, the viewfinder shows the camera's own picture (cheaper than developing every RAW frame), in the
  same place and size as before you press record; scopes are hidden during the take.
- **BUFFER nn%** next to REC: frames are waiting (for compression or storage). It shows before frames are lost.
- Up to 2 GB of frames wait in memory for compression (about 120 at 60 fps) and 256 MB of compressed data for storage;
  the file is flushed to storage every 64 MB as it is written, so the phone's write cache does not fill at once
  (the third 60 s take in a row lost 3.9% of its frames instead of 18%).
- The viewfinder while recording has a gamma 1.8 tone, close to the LOG viewfinder in low light (it is the camera's
  processed picture; colours can still differ from the RAW).
- Test switches, through adb only (nothing changes without them): `debug.rawr.rawvideo.gpu` (0 = CPU compression),
  `debug.rawr.rawvideo.buffermb` (256-4096), `debug.rawr.rawvideo.writeback` (0 = off),
  `debug.rawr.rawvideo.monitorgamma` (10-80, 0 = the camera's own tone), `debug.rawr.stop_close_ms`.
- **Settings > Video > RAW > CinemaDNG:** converts a clip to a folder of DNGs (lossless JPEG as recorded, or
  uncompressed) and a WAV, for DaVinci Resolve and other editors. A frame the camera skipped is filled with the one
  before, so picture and sound keep the clip's length.
- Measured on the 17U: 30 fps Open Gate for 20 min 18 s in one take, 36,420 of 36,420 frames, 205 GB, about 5 W, no
  frame lost. 60 fps: about 2 minutes in a row, then a pause of a few minutes - after about 35 GB written in a row the
  phone's own storage slows down (whatever the temperature: tested with a cooler at 32 C too); BUFFER warns first.
- Size: about 10 GB a minute at 30 fps, about 17 GB a minute at 60 fps.

### Long exposure

- **Longest shutter up to 120 s** (Settings > Lenses > a lens > Advanced; was 25 s; asked for by dvrn.drmz in the
  Telegram group). The 17U takes 30, 60 and 120 s
  exposures in full (120 s: the photo saved 122 s after the press).
- Asked for by dvrn.drmz, who checked that Rawr's 25 s were honoured on the 1x and asked for the stock camera's 30 s.
- The countdown ends with the photo: on the 17U it kept counting about 25 s after a 30 s photo was saved.
- The notification shown from the press reads **Taking photos** (it said "Saving photos - Finishing your queued
  captures" all through the exposure).

### Viewfinder

- **Settings > Display: Viewfinder Resolution (Photo)** and **Viewfinder Resolution (Video)**: Photo keeps High,
  Video is Fast by default (leaves the GPU to the recording). Translated in the 10 languages.
- Coming back to Rawr (from the gallery, the home screen) the viewfinder no longer stays black for up to 4 s: on the
  17U the camera often never reports its session closed when Rawr leaves, and Rawr waited the full 4 s for it
  (now 1.2 s; the camera is closed anyway).
- Phone turned to the right: the controls' text was upside down (reported by @kavascript). It now turns with the
  side the phone is turned to.
- S/I Toggle: the switch no longer flashes for a moment while the camera opens on phones without S/I priority of their
  own; the setting says those phones (the 14 Ultra) need Auto Exposure: Rawr.

### From apos-fandango's Rawr X14U

Taken from [apos-fandango/rawr-xiaomi14u](https://github.com/apos-fandango/rawr-xiaomi14u), credited in the code and
commits:

- **Tap focus holds for** (Settings > Photo > Capture): how long a tapped focus point holds in continuous AF - 2, 4, 6, 10, 20
  or 30 s, or until the next tap (4 s by default, as before). From his dd8556fa; there it sits with his face options,
  here it is a setting of its own.
- **AF-L holds the lens by distance** once it has focused, where the camera reports a calibrated focus distance (some
  Xiaomi cameras drop an AF lock after 3-4 s and refocus). From his f0b4127a (the native part; his Pro "A" button is
  part of his layout).
- **Full-size photos keep the manual white balance** of the viewfinder (the full-size still ran the camera's auto
  white balance). From his 5d963407.


### Dynamic Range: Local (from Steve's v26 patch)

- **Settings > Look > Dynamic Range > Photo > Local** is shown (Ed's main keeps it hidden): region-by-region exposure
  fusion, the local tone mapping Steve tuned HDR+ Bracketed with. Wider ranges (Strength up to 5 EV, Highlight
  protection up to 4 EV; Ed's: 3 and 2) and **Shadow detail** (0.75 by default; 0 = Ed's guided regression, which
  smooths dark flat areas), also in the Renderer. Written by Steve. Off and Global stay as in Ed's main, and Global stays
  the default, so nothing changes unless Local is chosen.

### LOFIC on the main camera (Xiaomi 17 Ultra, needs Anton Tretiakov's X17U LOFIC RAW root module)

From Anton Tretiakov's (@designation_zero on Telegram) X17U LOFIC RAW specification and his LOFIC RAW demo app
(session keys, the 6 outputs and their order, the setups). Without his module the HAL gives a 16:9 readout with no
real LOFIC gain: the lens refuses the shot and says so.

- **Settings > Photo > Capture > LOFIC Lens (1x LOFIC)** (off by default): a "1x LOFIC" lens in the lens bar, main
  camera 4:3 30 (sensor mode 5). The viewfinder shows the Long; a photo takes the Long and Short of the same frame and
  merges them into one float16 DNG (`RAWR_..._LOFIC.dng`, 4096x3072), then a JPEG (Ultra HDR) through the Renderer.
- **Settings > Photo > Capture > LOFIC Camera**: a separate screen on Camera2 like Anton's demo, with his three setups
  (4:3 30, 4:3 59.5, 16:10 60), auto or manual exposure (AE compensation, +3 EV by default), focus, and a status line
  (sensor mode, fps, exposure count, Long/Short rows).
- The merge: the Long/Short ratio k is measured on every photo (model as fallback); the DNG carries the white balance
  (AsShotNeutral), BaselineExposure and a NoiseProfile (Long and k x Short), so the Renderer's profiled denoise runs on it.
- The Renderer opens float DNGs (float kept exact, no 16-bit rounding): gain metered from the scene (within 64x), local
  tone mapping, the brightest part kept at most 2 EV over white. LOFIC JPEGs are queued one after the other.
- After a LOFIC shot the message says the JPEG follows in about 10-15 s; turning the lens on (or opening the LOFIC
  screen) asks for notifications on Android 13+, for the "JPEG saved" notice.
- Without the module the lens now says so when it opens (Long rows below 3072, the 16:9 readout), not only at the
  shutter, and no longer shows the "CPU copy path" notice.
- Smooth viewfinder: it drew 3-9 fps from the camera's 30 because each frame's result arrives about a frame after its
  RAW and the frame was dropped while waiting; up to 3 frames now wait. The packed RAW14 Long is also unpacked on the
  GPU instead of the CPU. Checked on the 17U: 30 fps, as on the other 1x lenses.
- Adaptive exposure (Device AE): sensor mode 5 is LOFIC without DCG, and at the same ISO and shutter its Long is
  about 1 stop noisier than the 1x DCG, so in Auto the lens adds up to +1 EV while the Short's brightest part keeps at
  least 1 EV below its clip (it drops back at once for strong lights); the viewfinder keeps its brightness. Rawr AE
  already exposes the Long about 2 EV above the device AE in low light, so it is left as it is.
- **Settings > Photo > Capture > LOFIC RAW app** opens Anton's own LOFIC RAW app, or the module's post when it is
  not installed.
- Checked on the 17U (daylight window, Long + Short): the lens and the screen give the same results; measured k 94-98% of
  the model, 4.5 to 5.8 stops above the Long clip, the Long always on the same reader, no crash. Video LOFIC: not yet.

### 1x 50>25

- A **1x 50>25** lens (main camera): the 50 MP photo (8192x6144) resampled to 25 MP (5792x4344) before it is stored
  and merged, like the tele's 200>25: faster merges and half-size DNGs; the viewfinder is the 1x 50MP's. New photo
  output **Half (25 MP)** in the lens editor (Bayer photo streams only). Checked on the 17U.

### APV video (Xiaomi 17 Ultra)

- **Settings > Video > Codec: HEVC or APV** (shown on phones with a hardware APV encoder). APV (Advanced Professional
  Video, RFC 9924) records 4:2:2 10-bit, every frame a key frame, on the phone's hardware encoder
  (c2.qti.apv.encoder on the 17 Ultra), through the same image pipeline, audio, stabilisation data and recovery of
  interrupted recordings as HEVC. Files are MP4 ('apv1') and open in DaVinci Resolve, FFmpeg and Klipp.
- **APV bitrate** in bits per pixel per frame (1.0 to 6.0, 3.7 by default), so one value suits 1080p, 4K and Open
  Gate at any frame rate; the row shows what it gives at 4K30 and 4K60 (3.7: about 0.92 and 1.84 Gb/s), at most
  2.1 Gb/s. Files are large: 4K60 at 3.7 is about 13 GB a minute.
- LOG in APV is signalled like LOG in HEVC: colour primaries and transfer "unspecified" in every frame and in the
  codec record, the LOG profile in Rawr's metadata.
- The APV encoder is prepared while you frame in Video, so recording starts without dropped frames.
- Checked on the 17U: 4K30, 4K60 and Open Gate 60 (3408x2560) in LOG; 1 minute of 4K60 at 59.94 fps with no frames
  dropped by Rawr.
- The encoder prepared for Open Gate above 30 fps now has the recording's size (it was sized for 30 fps and never
  used).

### S/I Toggle

- **ISO Priority Value** and **Shutter Priority Value** are menus in third stops (ISO 50 to 6400; 1/8000 to 1/30, with
  1/320, 1/640 and so on) instead of a tap that cycled through full stops (asked for by @iG0Lka_ru).

### Photography Kit grip

Thanks to apos-fandango (Rawr X14U) for the grip's USB reading.

- Rawr reads the Xiaomi Photography Kit grip over USB while its viewfinder is open: the dial turns both ways (as keys
  it was one key for both), the red button works (as keys it never reached apps), and a long shutter press no longer
  opens the system camera. The grip goes back to the system when you leave Rawr. Checked on the 17U kit (P1G).
- By default: the dial moves EV 1/3 per click (right is +); the red button records (in Photo it switches to Video, a
  second press records); the shutter takes the photo or starts/stops recording; the zoom lever moves the tele's optics
  (75 to 100 mm, repeating while held) and, off the tele or pushed wide at 75 mm, changes lens (0.6 / 1x / tele).
- **Settings > Viewfinder & controls > Photography Kit** (also on the settings home once a grip has been attached):
  reading over USB on/off; offering Rawr when the grip is attached (choose "always" there to keep the USB permission);
  what the dial (EV, shutter, ISO, tele zoom, nothing), the lever (lenses + tele zoom, tele zoom only, nothing), the
  red button (record, switch Photo / Video, nothing) and the half press (nothing, focus) do. Not in the settings backup.
- Without USB permission, or with reading over USB off, the shutter and the lever still work as keys.

### Settings

- **Backup & restore** has its own page under System (it was inside About); About keeps the version and licences.

### Shutter

- Manual and shutter priority now offer 1/50, 1/100, 1/125 and the other marked speeds (1/8000 to 1/3, plus 1/120):
  the dial went 1/49 -> 1/51 and 1/99 -> 1/102, so the flicker-safe 1/50 and 1/100 could not be set.

## 0.5.1-17u.18

Ed's main up to #169, HDR+ Bracketed back (Ed's merge, brought back and reworked by Steve, kept apart from Ed's code)
and the S/I Toggle. Checked on the Xiaomi 17 Ultra.

### From Ed's main (#166, #168, #169)

- **#168:** Rexturation no longer draws dotted lines along clipped and very steep edges.
- **#166, #169:** the quad remosaic of 2x2 on-chip-lens sensors (lenses with a 2x2 photo stream and "Correct
  per-position response") loses its blocky soft edges, lattice, patches and thin-line artifacts. The 17U's 200 MP
  tele (4x4 blocks) keeps the fork's fast remosaic, so this does not change its photos.

### S/I Toggle (asked for by iG0Lka_ru on Telegram)

- **Settings > Photo > Capture > S/I Toggle** (Off by default): one tap switches between ISO priority (static scenes)
  and shutter priority (motion), each entered with its own value: **ISO Priority Value** (ISO 50 by default) and
  **Shutter Priority Value** (1/1000 s by default), the nearest the lens offers. Shown as a button in the top bar (long
  press: back to Auto) or as an S / I tab on the fixed exposure cell (in Auto or Manual an S⇄I tab on the shutter cell;
  the cell's own tap, double tap and long press stay as they were). Photo mode only. The mode itself is kept across app restarts, as before.
- Checked on the 17U: the switch enters the saved value of each side; a value set by hand on that side is not kept
  (as asked).

### HDR+ Bracketed (Ed's merge, brought back and reworked by Steve in his v26 patch)

- **Settings > Photo > Multiframe > Merge Algorithm > HDR+ Bracketed** (off by default: the default merge stays
  Rexture). HDR+ Quality on a ZSL burst metered darker so bright areas (sky, lamps) do not clip, brightened back, plus
  frames taken right after the shutter: brighter ones for cleaner shadows and darker ones as a highlight layer (hold
  still until the tick). HDR+ Bracketed was Ed's: he removed it from his main earlier, and Steve brought it back
  on top of Ed's HDR+ Quality.
- Kept apart from Ed's code so HDR+ Quality and Rexture stay as upstream: the bracket merge runs its own recorder
  (`HdrBracketRecorder.cpp`, a copy of Ed's `HdrPlusRecorder.cpp` with Steve's changes), its own burst run
  (`AndroidBurstCoordinatorBracket.cpp`) and its own shaders (`hdrb_*.comp`, including copies of the three alignment
  shaders Steve changed); its extra GPU memory (highlight layer, per-bin weights) is only reserved for a bracketed
  burst. The capture side (headroom metering, post-shutter frames, the DNG lift) only runs with HDR+ Bracketed selected.
- `-Prawr.hdrb=false` builds without it (native code left out, merge hidden in Settings), for when a sync with Ed's
  main breaks it before Steve can update it.
- Left out of the same patch: the HDR+ (spatial) merge, the multiframe resolution presets, the local tone changes
  (Shadow detail, wider ranges, visible controls) and the UI rotation for both landscape postures.
- Checked on the 17U at 1x (12.5 MP), same scene: HDR+ Quality gives the same result, memory (504 MB) and merge time
  in 17u.17 and here; HDR+ Bracketed took its 3 post-shutter frames (1 at -2 EV, 2 at +1 EV), applied the highlight
  layer, used 541 MB (+37 MB), and matched Steve's own build (same merge figures, same look); back on HDR+ Quality the
  memory returns to 504 MB. The 200 MP modes work and take longer.

## 0.5.1-17u.17

A fix for the Shutter Sound switch, two new ways to take a photo (Voice Shutter and Watch Remote, both by
Steve) and the tele opening at 75 mm. Checked on the Xiaomi 17 Ultra. No sync with Ed's main (still up to #165).

### Shutter sound and remote shutters (from Steve's v26 patch)

- **Shutter Sound fix:** on some phones the system reports the shutter sound as required
  (`MediaActionSound.mustPlayShutterSound`) outside the regions it is meant for, and the sound then played
  whatever the switch said. **Settings > Photo > Capture > Follow System Shutter Rule** (on by default, shown
  only on those phones) lets the Shutter Sound switch alone decide when turned off, and the (i) of Shutter
  Sound says what the system asks for. Found and written by Steve.
- **Voice Shutter** (off by default): "Capture", "Cheese" or "Say cheese" takes a photo in Photo mode, with Vosk's small
  English model (Apache-2.0) running offline on the phone while the viewfinder is open (nothing is recorded or
  sent; the first start unpacks the model). Written by Steve. Only the exact word fires, so look-alikes such as
  "cheers" do not. The fork also accepts "captured" (how the model hears "Capture" from some speakers) and the
  phrase "say cheese" (heard exactly where "cheese" alone came out as "cheers" or "geez").
- **Watch Remote** (off by default): the viewfinder on a paired Wear OS watch, which takes photos, through
  **Rawr Remote**, the watch app: `rawr17u-remote-wear-0.5.1-17u.17.apk` on this release, installed on the
  watch and signed with the same key as the phone app. Written by Steve.
- Left out of this release from the same patch: HDR+ Bracketed, the multiframe resolution presets, the local
  tone changes and the UI rotation for both landscape postures. They change the native capture, multiframe
  merge and tonemap paths and need their own test round on the 17 Ultra.
- Checked on the 17U: Shutter Sound off and on, Voice Shutter ("Capture" three times out of three, "Say cheese"). Watch Remote
  as shown working in Steve's test video (not checked on a watch here).

### Tele lenses

- The tele opens at **75 mm (3.2x)** instead of 100 mm, and a double tap on the TELE cell goes back there.
- **Settings > Lenses** lists 7 tele lenses instead of 14: the seven "3.2x ..." lenses were the "4.3x ..." ones
  without the zoom keys (the periscope at its 75 mm rest; spotted by @rifandaadam), so they are gone, and the rest are named **"Tele Normal",
  "Tele DCG", "Tele 50MP", "Tele 200>50", "Tele 200>25", "Tele 200 SF", "Tele ISZ"**. The lens buttons keep
  showing the zoom the optics are at (3.2x to 4.3x).
- A saved or restored "3.2x ..." or "4.3x ..." lens, and the per-lens look and multiframe tuning stored under it,
  move to "Tele ..." (a "3.2x" one at 75 mm). A lens list you edited yourself keeps its entries: use
  **Settings > Lenses > Reset to device default** to get the new list.

## 0.5.1-17u.16

Tape, a fifth look for the tele's zoom control, a see-through Dial, and the settings path fixed in the notes.
Checked on the Xiaomi 17 Ultra. No sync with Ed's main (still up to #165).

### Tele optical zoom

- **Tape**, a fifth look for Tele Zoom Control: only the FOCAL tape above the exposure row, without the preset
  chips (the TELE cell closes it).
- The Dial's disc is see-through black like the Wheel and Rocker panels (it was a near-opaque navy), and the
  ticks and labels of the edge controls are neutral white instead of blue-tinted.
- The settings path in the 0.5.1-17u.15 notes and the README: Shutter Sound, Tele Zoom Control and Tele Zoom
  Always On are in **Settings > Photo > Capture** (not "Settings > Capture").
- Checked on the 17U: Bar, Tape, Wheel, Dial and Rocker on the tele (75 to 100 mm), Tele Zoom Always On.

## 0.5.1-17u.15

The tele's optical zoom from 75 to 100 mm with one tele button and four controls to pick from, the tele's DCG and
ISZ video held at the 30 fps they run, and an optional shutter sound, checked on the Xiaomi 17 Ultra. No sync
with Ed's main in this release (still up to #165).

### Tele optical zoom

- The periscope's optics move to any focal length from 75 to 100 mm (3.2x to 4.3x), through the vendor key the
  4.3x lenses already send (`xiaomi.zoomRatio.debug.setZoomRatioCode`) on the running request, so with no new
  camera session. The vendor tags were found by Anton Tretiakov (@designation_zero); the mm-to-value mapping is
  the one of the Telezoom module ([utalpt/x17u-telezoom](https://github.com/utalpt/x17u-telezoom)).
- One tele button: the 3.2x lenses are the 4.3x ones at 75 mm, so the lens bar keeps only the movable ones and
  names them by the zoom the optics are at (3.2x, 3.6x, 3.8x, 4.3x...). A saved 3.2x choice opens the same mode
  at 75 mm. The 4.3x DCG gets the 3.2x DCG's ISO cap (320), missing from its profile.
- A **TELE** cell in the exposure row on the tele: a tap opens the zoom control, the cell scrubs too, a double
  tap goes back to 100 mm. The focal length is kept between launches and across the tele's modes.
- **Settings > Photo > Capture > Tele Zoom Control** picks the control: **Bar** (a sheet above the exposure row in the WB
  strip's style, with 75 / 85 / 90 / 100 mm presets and a FOCAL tape that slides under a fixed mark), or
  **Wheel**, **Dial** or **Rocker**, vertical on the viewfinder's right edge. The bars are reused from the
  Telezoom module ([utalpt/x17u-telezoom](https://github.com/utalpt/x17u-telezoom), its Wheel, Arc and Rocker),
  redrawn for Rawr.
- **Settings > Photo > Capture > Tele Zoom Always On** (off by default) keeps the control on screen while the tele is
  selected: the Wheel / Dial / Rocker on the edge, or the Bar above the exposure row (it steps aside while
  another slider, the lens modes popup or the WB strip is up).
- EXIF and DNG name the focal length the optics were at (the HAL reports the 75 mm end at every position).
- While recording, a finger on the revealed controls keeps them up (they hid 3 s after the swipe, even under a
  TELE drag).
- Checked on the 17U: framing at 75 / 85 / 90 / 100 mm (the optics move, 4080x3072 every time), 255 zoom
  changes in one session all accepted, EXIF / DNG 19.9 mm (75) and 26.53 mm (100), the four controls, no camera
  error in photo or video.

### Video

- The tele's DCG and ISZ hold the sensor in a 30 fps mode (`current_mode` 6 and 9, 4080x3072@30 in the vendor
  sensor-mode table); asked for 60 fps, the camera HAL aborted and reconnected every few seconds
  (CamxResultExtIFEEPRFail). On the 17 Ultra the sensor-mode fps ceiling from the-marox's PR #3 now also applies
  to lenses held in one mode, so they record at 30 with 60 chosen, and the fps button and the recording monitor
  show 30 there (60 comes back on the other modes). A lens without the chosen rate records at the next one down
  instead of not recording.
- Checked on the 17U: DCG with 60 chosen records 4K30 (1006 frames in 33.5 s, no gaps), no HAL abort; 1x Normal
  still records 60 (59.9 fps).

### Camera sounds

- **Shutter Sound** (Settings > Photo > Capture, off by default): the system's camera sounds through Android's
  MediaActionSound - the shutter click on a photo, and the start and stop tones of a video recording. The start
  tone plays before the microphone opens, so it is not recorded into the video. Where the law asks for the
  shutter sound (MediaActionSound.mustPlayShutterSound, for example Japan and Korea) it plays even when off.
  Asked for by @iG0Lka_ru in the Telegram group. On the debug build since 27 Nov.
- Checked on the 17U: click and both tones heard; the start tone is not in the file (loudest point -41 dB);
  the stop tone is not recorded either.

Not in this release: the-marox's #6 (ToF on the 17 Ultra), #10, #11 and #15.

## 0.5.1-17u.14

A film look read back from any photo taken with Rawr, ALL PARAMS reachable again and laid out like the film
sheet, Ukrainian, Polish, Turkish and Bengali, the-marox's video and build PRs, and Ed's #162 to #165, checked
on the Xiaomi 17 Ultra.

### Synced with Ed's main up to #165

- Ed's #162: Rexture's grain evening works on white-balanced values, so warm light no longer gives purple /
  yellow grain or tinted grey edges.
- Ed's #163: the AgX RAWR look keeps hue and half the purity as it brightens (orange no longer turns yellow, blue
  no longer cyan), mid-grey as RAWR NTRL, contrast 3.1, saturation 1.25.
- Ed's #164: "Correct per-position response" also works on 2x2 quad photo streams; vivo X200 Ultra Q35/Q85. Off
  on the 17U (its 200 MP lenses keep the fork's 4x4 fast remosaic; the 50 MP lenses get Bayer from the camera).
- Ed's #165: full-size bursts (a separate photo session, opened after the press) use their first frame as the
  base, the one closest to the shutter press.
- Checked on the 17U: a Rexture 17-frame shot on a white wall under warm and blue light (no tinted grain), AgX
  RAWR on saturated reds, oranges and blues (hues kept).

### Film

- ALL PARAMS has a way in again: an "ALL PARAMS ›" chip after the film sheet's tabs (since the LOOK button opens
  the sheet in place of FILM and PARAMS, it could not be reached).
- ALL PARAMS is laid out like the film sheet, in the same space above the exposure row: "‹" (back to the sheet) and
  the sections in one sliding row, the section's subsections in a second, and its parameters five across the full
  width. The floating card with FILM and PARAMS beside it, which covered half the viewfinder, is gone.
- ALL PARAMS shows "OFF" under the GRAIN, HALATION, DIFFUSION (and its CAMERA / PRINT tabs), SCANNER and FILTERS
  sections when their switch is off, and dims the values that do nothing until it is on, as the quick card
  already did. They stay editable. Idea from apos-fandango's Rawr X14U fork; the code is the fork's own.
- A photo's film look can be imported as a preset: the film sheet's PRESETS tab ends with "+ FROM PHOTO" (pick a
  JPEG or DNG taken with Rawr; its look is saved as a preset named after the shot's time and film, such as
  "21:32 Velvia 100", and put in use; a look a preset already has is not saved again, that preset is put in use).
  Settings → Look → Film Simulation → Save & manage → "Import look file" also takes such a photo.
- A DNG already carries the full processing recipe (Ed's provenance block); JPEGs now carry it too, in the EXIF
  MakerNote, and so do JPEGs exported from the Renderer, with the edited look. The DNG is unchanged. The idea of
  keeping each shot's recipe comes from apos-fandango's Rawr X14U fork (its StopBath recipe in the DNG); the code
  is the fork's own.
- The Renderer shows in Android's share and open-with list under the build's name ("Rawr 17U Renderer",
  "Rawr 17U Benchmark Renderer"), so several installed Rawr builds can be told apart.
- Checked on the 17U: the OFF marks and dimming per section, the three-row layout (no overlap with the exposure
  row), importing a JPEG-only shot, a DNG + JPEG shot and the same photo twice.

### Language

- Three more languages bundled: Ukrainian, Polish and Turkish, machine-made from the full list of texts.
- Spanish, French, German and Italian now have every text the other languages have (the longer help texts,
  plus words that stay the same, kept as they are so nothing falls back to English).
- Turkish: the community translation by @agabey_42 (Telegram) replaces the machine-made one (711 texts reworded,
  383 more filled, among them chip abbreviations and error messages).
- Bengali (বাংলা): the community translation by @arcticstellar (Telegram), bundled as sent (1869 texts); the
  newest texts stay in English until it is updated.
- A build test checks that every bundled language has every text Portuguese has, so a new text can't be translated
  in one language and forgotten in the others (a community file may have more).
- Checked on the 17U in Turkish and Bengali (settings, top sheet, WB strip, film sheet); no text cut.

### the-marox's PRs

- #7 and #8 (video): split YUV encoder drop counters and logs; the HEVC encoder prepared before the shutter. Both
  change behaviour only on the Xiaomi 15 (dada); on the 17U `debug.rawr.video_encoder_prewarm=1` turns the
  prewarm on.
- #9: the log names the sensor mode behind a lens's fps ceiling (1x DCG at 30); no change in what the 17U asks.
- #13: the native build also configures on a Windows host.
- #14: the GLES bridge unpacks RAW10 on the GPU when Vulkan cannot import the buffer; on by default only on the
  Xiaomi 15, `debug.rawr.gles_bridge=1` elsewhere. The 17U imports its RAW10 directly, so it does not use it.
- The debug build runs the-marox's host policy tests (#7, #8, #9) in one step, skipped with a warning when the
  runner has no host C++ compiler.
- Checked on the 17U: 4K30 (no frame dropped) and 4K60 (a few frames dropped only in the first 0.35 s).
- Not in this release: #6 (17U ToF), still on test with a fork fix for the 0.6x.

## 0.5.1-17u.13

The interface in six languages (with a language file to export, fix and import), the quick and eye panels as
one sheet at the top of the viewfinder, a white balance strip, and Ed's #159 and #160, checked on the Xiaomi 17
Ultra.

### Language

- The interface follows the phone's language when a translation is bundled, or the one chosen in Settings →
  System → Language. Bundled: Portuguese, Spanish, French, German, Italian and Russian, machine-made; anything
  without a translation stays in English (mostly the longer help texts, chip values and abbreviations).
- Export language file writes every text of the app (English as the key) with the current translation; fix or
  fill it and Import language file loads it, so corrections and new languages need no new build. An imported
  file sits on top of the bundled one of the same language (its `@code`), so a correction only needs the texts
  that change; it shows as "name · imported" in the menu. The list of texts is generated from the sources at
  build time, so texts Ed or the fork add later show up in the export by themselves.
- Covers the settings (rows, menus, subtitles, help, dialogs, lens editor), the search (it also finds by the
  translated name), the viewfinder's control help, the FILM / LOOK / top sheet chips and the PHOTO / VIDEO
  capsule.
- Checked on the 17U in Portuguese, Russian, German, Spanish and Italian (settings, lens editor, dialogs, sheets,
  import and export); no crash.

### Viewfinder top sheet

- The swipe-down quick panel and the eye panels (MONITORING, VF CONTROLS) are now one sheet docked at the top of
  the viewfinder, in the FILM / LOOK sheets' format: tabs (✕, EXPO, HIGHL, DETAIL, LENS, MONITOR, SCOPES, VF) and
  one row of chips. It takes about two rows instead of half the viewfinder.
- A swipe down opens it only when it starts in the top third of the viewfinder and travels 96 dp (it was 48 dp
  anywhere, so framing or focusing opened it by accident). It opens on the last tab used; the eye button opens it
  on MONITOR. ✕, a swipe up or a tap outside close it.
- In portrait the compact scopes move down below the sheet while it is open. In landscape the sheet runs along
  the right edge (the top as the phone is held), the swipe works from that edge, and the compact scope sits in
  the top-right corner as the phone is held; when a FILM / LOOK sheet opens there, the scope slides to just
  above it.
- White balance (portrait): a strip in the same format just above the exposure row - ✕, PICK, AUTO, MANUAL, the
  camera's presets, SENSOR, and the TEMP / TINT rails (Ed's rails) - instead of the panel in the middle of the
  viewfinder. The strip and the FILM / LOOK sheet never open together: the one opened last closes the other.
  Landscape keeps Ed's panel.
- Checked on the 17U in portrait and landscape (swipe, eye button, scopes, WB strip with the sheets); no crash.

### Viewfinder

- A changed value in the film, AgX and tone cards shows a small dot in the corner, so it shows in every theme
  (in Mono the colour of a changed value is white, like the others).
- Lens buttons follow the theme: the variant picker marks the variant in use with the theme's soft accent, and
  the selected lens button's second line ("50MP", "Normal") is neutral on the theme colour (both were a fixed
  red / pink, also in the Mono, Steel and Sage themes).
- LOOK button with Film on and no preset in use: the stock's name (e.g. Gold 200) instead of "Custom", and the
  dot as soon as a film value is off its default (EV, push, ...).

### Synced with Ed's main up to #160

- Ed's #159: the burst noise fit no longer reads low, and HDR+ Quality's Wiener merge takes its noise from the
  burst noise model. Checked on the 17U: 17-frame merges in 2.7-3.0 s, the burst noise fit in use; at 100% a
  dark wall stays clean (no colour blotches) and moving people on a TV screen show no ghosts.
- Ed's #160: faster lens start after a device error, RAW-only lenses remembered across launches; OPPO X9U 2x, 6x
  and 20x in-sensor crop lenses. Checked on the 17U: every lens opens in 170-280 ms, no errors.

### Docs

- docs/aux-sensors.md: the rawr XMP fields (ambient light, ToF distance) go in the DNG; an Ultra HDR JPEG keeps
  only the EXIF, so it does not have them. Flicker is released after 16 readings (about two seconds), as the code
  does.

## 0.5.1-17u.12

A clean viewfinder (LOOK next to the shutter), restyled scopes, the settings grouped with a search, and Ed's
#156 and #158, checked on the Xiaomi 17 Ultra.

### Viewfinder

- Clean viewfinder: the LOOK and PARAMS chips left the picture. A LOOK button sits left of the shutter (gallery
  further out, mirroring multiframe and FILM), with the look in use on two lines ("RAWR" over "NTRL") at a fixed
  size and a dot when its parameters changed; a long press opens the Look settings (Film settings while Film is
  on). In video it is alone left of the record button.
- LOOK opens a sheet over the bottom of the viewfinder in the film sheet's format: the looks as swipeable cards
  and the PARAMS groups as tabs (TONE, COLOUR, OUTPUT; for AgX RANGE, CURVE, LOOK and ADV), each opening its
  controls above the sheet, with RESET/UNDO (5 s) for the look's parameters. While Film is on, LOOK opens the
  film sheet; turning Film on opens it. Ed's controls, new layout.
- PHOTO / VIDEO is a capsule with the active mode filled in red. The gallery thumbnail is 52 dp beside the
  other buttons.
- VF CONTROLS (eye panel) and Settings > Viewfinder & controls no longer have the LOOK switch. The look sheet
  still hides with the clean recording view.
- Scopes: translucent, borderless cards (the scope blended over the picture), the mode as a small corner label
  (LUMA, RGB, PARADE, VECTOR), dashed lines at 0, 50 and 100% and the top of the scale in the accent red. New
  waveform mode PARADE (R, G and B side by side); a long press on WAVE cycles LUMA, RGB, PARADE; RGB stays the
  default. The trace itself (Ed's image_scopes rendering) is unchanged.
- Scopes hide while a film card is held for a compare; the compare's left label names the stock in use when
  the tab has no card for it.
- The readout of a scrubbed control is a slim capsule near the top of the viewfinder (title and value on one
  line over a tick ruler).
- Checked on the 17U: looks switched from the cards, RESET/UNDO, AgX tabs and ADV, the film sheet from LOOK,
  the long presses, video; logs with no crash.

### Settings

- Home grouped by intent: Photo, Look, RAW development, Video, Viewfinder & controls, Lenses, System; the hubs
  only link to Ed's pages, so options added upstream show up with no change. Section titles and values are
  grey; the accent red stays for what is on or chosen.
- Search on the home: part of a setting's name (or of its page, e.g. "denoise strength"); a result opens its
  page with the setting highlighted. The index is generated at build time from the settings sources.
- Lens editor: the lens page keeps the basics (name, camera, mirror, capture, DCP profiles); sensor tuning
  (extended exposure, vendor mode and keys, levels, sensor layout, edge crop) is under Advanced, above Ed's
  automatic settings.
- The Look page's LUT Profile row opens the chosen LUT, or Tone & Color when none is chosen (same for a LUT
  search result); Back with no history goes to the page's hub.
- Checked on the 17U: every page reached from the home (a unit test checks it too), search results and the
  highlight, the lens editor saved unchanged.

### From upstream Rawr (Ed): #156 and #158

- #156 HDR+ Quality: a tile where a frame moved keeps merging each frequency bin within 2x its noise, so moving
  subjects are clean with no ghosts (before: the reference alone, with blotchy grain); alignment's upsampling
  correction in one pass, 22% faster in Ed's numbers. Merged without conflicts. Checked on the 17U: 17-frame
  merges of a TV with moving runners - solid subjects, no ghosts or blotches at 100%; merge 2.5-2.9 s. No
  pre-#156 shot of the scene, so the gain was not measured.
- #158 Rexture Native RGB without false colour: red and blue rebuilt from their own CFA sites, green re-estimated
  where few frames merged. Native RGB and Rexturation are on by default for new installs and reset settings;
  saved settings are kept. Merged without conflicts. Checked on the 17U: with Native RGB the JPEG input is
  ready in 0-13 ms against 440-550 ms for AMaZE in the same session; fine textures (wicker, engraving) show no
  false colour or moire at 100%.

## 0.5.1-17u.11

The film stocks as cards, with hold-to-compare and a grain loupe, and Ed's #155, checked on the Xiaomi 17
Ultra.

### Film: stocks as cards

- Turning FILM on opens the film sheet in place of the FILM and PARAMS buttons: one row of tabs - presets,
  negative (Kodak and Fujifilm), cinema (Vision3 and Verita), slide, print paper (hidden for slide film,
  which is scanned directly), filter (none, Glimmerglass, Black Pro-Mist, Pro-Mist, CineBloom, strengths 1/8
  to 2), grain (off, light, medium, strong) and halation (off, 1, 2, 4) - over one row of cards, with the
  tab's own settings above (exposure, diffusion, grain, halation). ✕ closes it; a long press on a tab or a
  setting explains it. The layout follows the film browser of the fork's Klipp Lab.
- Tap a card to use it. Hold it to compare without changing the setting: the viewfinder splits down the
  middle, the look in use on the left and the held card on the right, with a white line and both names on
  top. The held card gets its own film engine, so the look in use is never rebuilt for a hold.
- Halation cards fill the whole viewfinder. Grain cards open a grain loupe: the middle of the frame enlarged
  (x4 at the usual viewfinder size) and rendered at about the pixel size of a 4096-wide photo, passed to the
  film model as an enlarger magnification. The normal viewfinder renders the film at a quarter of its size,
  where grain does not show.
- RESET in the tab row: back to the preset in use as saved (or to the default film look when no preset is in
  use); for 5 seconds the chip reads UNDO and brings the previous look back.
- The viewfinder keeps the last two film engines, so going back to a stock swaps at once instead of
  rebuilding.
- Checked on the 17U: a new stock builds in about 0.15-0.7 s (up to 1.4 s the first time), going back to one of the last two in 6-36 ms;
  the split with Portra 400 against Velvia 100 (card on the right); the grain loupe; RESET and UNDO. Strong
  grain in the JPEG roughly doubles the fine detail measured in a 400 px crop (5.5 -> 10.5).

### From upstream Rawr (Ed): #155

- Rexture (multiframe) chroma denoise on the white-balanced image, with colour thresholds from the noise
  model and a lower edge-stop, against green / magenta blotches in dark merges; the 50 MP strip merge JPEG
  develops the merge's 16-bit codes instead of rounding them back to sensor codes. Merged without
  conflicts. Checked on the 17U: two 17-frame Rexture merges at about 3 lux, ISO 525 - the merged DNGs are
  correct (16-bit scale, black and white levels, metadata) and the JPEG shadows are clean; the gain over
  17u.10 was not measured (Ed's numbers: colour noise left in dark synthetic merges 12-30% -> 3.4-5.3%).

### CI

- Test builds of the private test repository run on a self-hosted runner when its RUNNER variable is set;
  builds of this repository are unchanged.

## 0.5.1-17u.10

Ed's #152 (faster stills with less memory), checked on the Xiaomi 17 Ultra.

### From upstream Rawr (Ed): #152 and #136

- #152 still perf: still render memory down by about a third (Ed's
  numbers: 50 MP 2450 -> 1560 MB), faster UltraHDR gain map fit, gain map
  encoded 4:2:0 (luma stays full resolution), Rexture merge faster on large
  frames (the next frame loads while the GPU merges), faster wavelet
  denoise. Merged without conflicts; the fork's 3:2/16:9 crop of the JPEG
  and gain map is kept.
  Checked on the 17U against 17u.9: three 30-frame 1x 50 MP bursts in a row
  merged 30/30 in 13.0/11.0/10.3 s (was 18.3/15.8/18.0 s), and from the
  first press to the third photo saved 59 s (was 80 s, with the shots taken
  closer together this time). 200 MP single frame 7.2 s (was 7.6 s); 16:9
  crop of the JPEG and gain map unchanged. Android still closes background
  apps for memory during the three bursts (Rawr is not closed).
- #136 vivo X200 Ultra high-res (separate photo session, keepTemplateEntries);
  lenses without these fields, the 17U's included, run as before.

### CI

- Test builds from `yuv-probe` save the Gradle cache too, and the benchmark
  test build skips lint (test builds about 8 min instead of 12).

## 0.5.1-17u.9

Ed's #151 (full-size bursts keep their frames when the camera falls behind)
and 3:2/16:9 photos framed across the full screen width, checked on the
Xiaomi 17 Ultra.

### From upstream Rawr (Ed): #151

- Full-size bursts no longer lose the whole photo when the camera falls
  behind: frame N-1 is written to the journal while frame N is copied and
  remosaiced (two alternating buffers, about 100 MB more for a 50 MP burst;
  200 MP frames keep the one-buffer order). A burst that is flushed, fails or
  times out keeps the frames already delivered and merges them when there
  are two or more (FULL_SIZE_BURST_SALVAGED requested= kept=). Ed's check: a
  vivo where 28 and 30 frame 50 MP quad bursts failed now gets 30/30. On the
  17U this is the 50 MP multiframe (17 frames by default, up to 30). Merged
  without conflicts; capture_job_test passes here.
  Checked on the 17U: three 30-frame 1x 50 MP bursts in a row merged 30/30
  (28-60 s each; the third ran while the first two were still processing,
  and Android closed background apps for memory, not Rawr), a 17-frame one
  17/17, 200>50 6/6, and a 200 MP single frame saved.

### Photo aspect ratio

- 3:2 and 16:9 photos fill the screen width in the viewfinder, running
  behind the shutter cluster like 16:9 video, instead of a narrow box inside
  the 3:4 photo frame. 1:1 and 5:4 still fit the photo frame; 2.39 and XPan
  stay inside it (full width would run past the screen). The bottom controls
  float over it, as in 16:9 video (they hid the last quarter of the frame).
  Checked: JPEG 16:9 4096x2304 and 3:2 4096x2730 from the 4096x3072 frame,
  framing matches the viewfinder and tap-to-focus lands where tapped.

## 0.5.1-17u.8

Sync with Ed's main up to #150, checked on the Xiaomi 17 Ultra, and the
README's full list of what the fork adds.

### From upstream Rawr (Ed): #139 to #150

Ed took this fork's #140 (S23 Ultra), #141 (focus hold) and #142 (Manual WB)
and ported more of it himself: #143 (17 Ultra and 15 Ultra built-in profiles,
lost-companion workaround, 12-character lens names), #144 (200 MP reduced
bursts read RAW10 in place on the GPU), #150 (cropEdges, cropEdgesHighFps,
the-marox's mirrored-preview fix and the 17U front at 60 fps). Merged into
the fork, with Ed's own work since #138:

- #139 Quad Detail remosaic with block moments, in pipelined strips; the
  log shows the OIS mode a still was taken with (CAMERA_STILL_OIS).
- #145 2x2 photo lenses remosaic with Detail: on the 17U the 1x, 3.2x and
  4.3x ISZ lenses (were High).
- #134 (by Mateusz) the recovery of interrupted stills no longer deletes
  photos already published.
- #146 a device kept open for the next lens (S23 Ultra) is closed when that
  lens never opens (closeKeptDevice), instead of staying open unused.
- #148 a lost first frame counts as one failure, not one per callback; a
  camera the service does not list yet (still closing) is retried at once.
- #149 the HEVC encoder asks for realtime priority at the recording's rate
  (already in the fork) and, if refused, is recreated before configuring
  again. Small realtime RAW readers (the 17U's binned lenses) now hold 8
  images with 3 waiting frames: this fork tried the same in 0.5.1-17u.4 and
  reverted it (more drops at the start of a 4K60 take on the 17U), so it is
  checked again in this round.
  First take on the 17U (4K60 10-bit, 1x, ~3 min): 9 RAW frames evicted in
  the first 0.3 s, none later, no encoder drops. Two takes with the fork's
  reader (6 images) before: 4 and 2 at the start, 3 and 2 later. Same total,
  moved to the start. `adb shell setprop debug.rawr.deep_ingress 0` keeps the
  usual reader (6 images, one waiting frame) for an A/B in one build;
  RAW_READER_CREATED_NATIVE shows maxImages=6 or 8.
  A/B on the 17U (4K60 10-bit, 1x, 2 takes of 2 min each, same scene):
  Ed's reader (8) lost no frames in either take; the usual reader (6) lost
  3 at the start, then 2 at the start and 1 later. No encoder drops in any.
  The 6-image takes ran second, about 2 °C warmer (41-43 against 40-41 °C);
  their drops were in the first 0.15 s, as in the fork's earlier takes. Ed's
  deeper reader stays (the default); the property stays for comparisons.
- #147 the host test suite builds again.

Checked on the 17U with the first sync build: 50 MP single and 17-frame
multiframe on 1x, 200>50 on 3.2x (the lost companion buffer ignored, photo
saved), 15 lens switches with no failed open, front 60 fps inside its
4096x2304 area. Seen once: 1x DCG lost 4 frames in a row (HAL ERROR_BUFFER)
about 1 s after opening; the session went on.

Kept from the fork where it does more: Open Gate high-fps sizes and the
recording aspect ratios, the-marox's 1.25x-2x video resample (#5), the
200 MP fast remosaic and JPEG from the blocks, two-plane gain maps, and the
viewfinder/scope throttles while recording. The 17U profile is now Ed's
(the fork's, plus ignoreLostCompanion on every photo-stream lens and Detail
on the ISZ lenses). Ed made the lost-companion rule a per-lens workaround
(ignoreLostCompanion); the fork keeps applying it to every lens, as before,
so lens profiles saved or edited before (without the workaround named) keep
their full-size stills.

Host tests here: everything builds; the merge's own tests pass (crop,
kept area, colour, start ladder, reader ladder, route fixture). The
failures left were there before the merge (camera_profile, camera_result_
state, and still_binned_fallback, which now builds: it expects the generic
remosaic on 4x4 blocks, where the fork takes its fast path).

### README

- "What this fork adds" lists everything the fork adds, also what Ed has
  taken into Rawr since, marked with his pull request.

### CI

- The shader SPIR-V upload (for the AOC analysis) no longer fails the
  build: in the private test repository the account's artifact quota was
  full, after the APK had already gone to the test-build prerelease.

## 0.5.1-17u.7

the-marox's Xiaomi 15 work (PRs #3-#5), checked on the 17U, and the 17U
front camera at 60 fps.

### Xiaomi 15 PRs by the-marox (#3, #4, #5)

Merged as is from the-marox's PRs to this fork; his work, checked by him
on a Xiaomi 15 (dada).

- #3 Xiaomi 15 60 fps only where a sensor mode delivers the RAW stream
  (sensor-mode table ceiling, on only for ro.product.device "dada",
  debug.rawr.sensor_mode_fps), and the preview framing of a mirrored lens
  whose crop window is off the frame centre (centred windows and
  unmirrored lenses unchanged).
- #4 Xiaomi 15 auxiliary sensors into capture: sensed PWM/mains flicker for
  rawr AE (dada only, debug.rawr.sensed_flicker), a TOF cell in the focus
  bar that sets manual focus to the laser distance, and a SENSOR button in
  the WB panel that sets manual WB to the light sensor's colour
  temperature. The TOF and SENSOR controls show on any phone that exposes
  those sensors.
- #5 1080p from the full width of a RAW 1.25x-2x its size (Lanczos-2
  resample), on only for "dada" (debug.rawr.video_resample).
- Checked on the 17U: the TOF cell shows (17U sensor: ST L8, value [0]
  read 1.73 m for a helmet at about 1.70 m, 34 cm for a screen where AF
  read 0.36 m) and the SENSOR WB button shows (rear tcs3448 CCT stream).
  The TOF cell: tap to focus, then long press on the AF target (a long
  press elsewhere starts the AE target). Lens switching across
  0.6x/1x/3.2x/4.3x/front in the same test session: no failed open, no
  errors in the log.

### 17U front camera at 60 fps

- The front 60 fps mode fills only rows 0..2303 of the 4096x3072 RAW10
  (16:9), so the centred UHD window read 312 rows the camera never writes:
  a band on the left of the recording (magenta before #3, black after, with
  stale image in the first second). The Front Normal profile now drops the
  768 rows below at high fps (image.cropEdgesHighFps, the same mechanism
  as #3), so the UHD window sits inside the written rows.
- Checked on the 17U (front, 4K60 HEVC): no band, real image to the left
  edge from the first frame, no stale image at start.

## 0.5.1-17u.6

Galaxy S23 Ultra lens switching and launch (tested by two S23 Ultra users),
and the focus jump after a 1x 50 MP single-frame photo on the 17U.

### Lens switching on the Galaxy S23 Ultra (test)

- Two S23 Ultra users (SM-S918B, Android 17) on 0.5.1-17u.5: about half the
  lens switches took 2.3-4.5 s, the rest ~0.9 s (34 switches in one
  diagnostics bundle). Every rear lens there is logical camera 0; Rawr
  closed and reopened it on each switch, and the HAL refused the reopen
  (-10001) 13-30 times before letting it through. The open retry (#121)
  recovers every time, so no more 10 s switches, but the wait stays.
- Now, on the SM-S918B only, a switch between lenses of the same logical
  camera keeps the device open and only rebuilds the capture session
  (CAMERA_NDK_DEVICE_KEPT / CAMERA_NDK_DEVICE_REUSED in the log). Other
  phones, the 17U included, close and reopen as before.
  `debug.rawr.keep_device=1` opts another device in, `=0` opts out.
- Checked on an S23 Ultra by @NaveenRayala (diagnostics bundles, same
  phone, same kind of back-and-forth switching across 0.6x/1x/3x/10x):
  before 33 switches, median 2.6 s (0.9-4.5 s), 22 with refused reopens;
  with this build 38 switches, median 0.7 s (0.5-1.3 s), no refused reopen,
  every switch logged DEVICE_KEPT/DEVICE_REUSED, photos saved, no device
  errors. (Measured from the switch to the first RAW frame.) The capture
  failures at app launch, retried by the start ladder, were there before.

### App launch on the Galaxy S23 Ultra (test)

- Same bundle: every launch lost ~1.6 s. The RAW10 reader asked for GPU
  buffer usage, which the S23 Ultra's gralloc (before 4.1) can't allocate
  on RAW10, so the first requests failed, the usage ladder demoted to a
  CPU-read reader and the session restarted (first RAW frame 2.6 s after
  the camera start instead of ~0.9 s).
- The RAW10 reader now asks the allocator up front, as Ed's code already
  does for RAW16, and starts CPU-read when the GPU usage can't be
  allocated (RAW_READER_CPU_ONLY_USAGE format=RAW10
  reason=gpu_usage_unallocatable). Same end state as the ladder's, without
  the failed start. Phones that can allocate it are unchanged.
- Checked on the S23 Ultra by @NaveenRayala: from engine start to the
  first RAW frame 2.8-3.6 s before, 0.7-0.9 s now (5 launches, no failed
  first start); "opening in about 2 s, earlier 4 s" by feel. Lens switches
  in the same bundle: 45, median 0.6 s.
- Seen once in that bundle: right after a launch on 0.6x, the first switch
  to 1x on the kept device got a device error and its configure failed
  ("Broken pipe"). Rawr took it for the HAL rejecting the 1x companion
  stream and ran 1x RAW-only for the rest of that launch. Now a failed
  session on a reused device closes it and starts the lens again with a
  fresh open, without the RAW-only penalty (CAMERA_NDK_DEVICE_REUSE_FAILED).
  Seen by a second S23 Ultra user on this build: 3 of 27 reuses failed the
  same way (device error, "Broken pipe"), each time the first reuse after
  a fresh open, and the fresh-open retry then cost ~8 s: the dead device
  drops the camera id for a moment, so the restart was rejected at
  selection (characteristics -10001) and only the stall watchdog brought
  the camera back. The retry now repeats the start every 150 ms for up to
  3.5 s (CAMERA_NDK_DEVICE_REUSE_RECOVERED / _RETRY_GAVE_UP). With this
  build both S23 Ultra users report it as much better, including with
  HDR+Q on (by feel; no bundle of that build yet). Taking a photo and
  switching right away still waits for the HDR+Q processing, as before.

### Focus after a 1x 50 MP single-frame photo (test)

- Close up, the viewfinder jumped after a 1x 50 MP single-frame photo
  ("Restoring preview..."): FOC went 0.17 m -> 20 m -> 1.0 -> 0.29 m, the
  lens restarting from infinity and continuous AF hunting back (focus
  breathing makes it look like a framing jump). Also on 0.5.1-17u.5; not
  with Rexture (it merges the live frames, no sensor mode switch) nor with
  manual focus. The remosaic still switches the sensor mode and the HAL
  resets the lens when the preview mode comes back.
- Now, after a single full-size still in continuous AF, the viewfinder
  holds the lens at the pre-still distance for 20 frames, then hands back
  to continuous AF (CAMERA_FOCUS_HOLD / CAMERA_FOCUS_HOLD_RELEASED in the
  log). A tap to focus or manual focus take over as before.
- Checked on the 17U (1x 50 MP, ~0.2 m, screen recording): one preview frame
  still shows the reset lens (FOC 20 m, ~0.1 s) right as the preview comes
  back, then it is back at 0.20 m and stays there after the hold ends, no
  hunt. Before: ~1 s of hunting (20 m -> 1.0 -> 0.51 -> 0.31 -> 0.29 m).
- Why Rexture never showed it: its 50 MP burst is the same remosaic still
  (same request keys, 17 frames), but the viewfinder stays frozen through
  the countdown and "Restoring preview...", so the lens has settled before
  live frames return. The single-frame path now also keeps the first 4
  preview frames of the hold off the viewfinder, which hides the one frame
  with the reset lens. Checked on the 17U.

## 0.5.1-17u.5

Ed's upstream #137 and #138, then the white balance work. Checks are on a
Xiaomi 17 Ultra.

### From upstream Rawr (Ed): #137, #138

- #137 OPPO Find X8 Ultra (PKJ110) built-in profile, by Ed. Not used on the
  17U. Its refreshed route snapshot is merged into the fork's.
- #138 optional shared debug signing key, by Ed: the Gradle part and
  docs/build.md taken as is (no effect without the key). The fork keeps
  signing debug builds with its own fixed debug.keystore, applied after
  Ed's option, and its own debug.yml (no GitHub secret needed).

### White balance

- WB sampler: WB panel > PICK NEUTRAL, then tap a white or grey area in the
  viewfinder. Rawr measures that area (about 5% of the frame) in the scene
  meter, before the render, and switches to Manual with the temperature and
  tint that make it neutral; the sliders fine-tune from there. A second
  pick refines from the current Manual values. Too dark or clipped areas are
  ignored (logcat tag RawrWbPick). Asked for by Matt in the Rawr group.
- Why: in Auto, Rawr renders with the white balance gains the camera HAL
  gives third-party apps. Checked on a 17U DNG under warm indoor light: the
  HAL neutral (R 0.567, B 0.601) was cooler than the light on a white wall
  (R 0.634, B 0.531), so the wall came out cream/yellow. Matt measured the
  same on a vivo X300 Ultra: Rawr about 100-300 K warmer than the stock app.
- How: the scene meter (image_scopes scene_exposure shaders) also sums the
  RGB inside a sample rectangle; the session turns the measured ratios into
  a Manual temp/tint request on the camera controller.
- First check on the 17U (daylight and shade, 3 picks): the pick lands
  right in camera space - the DNGs read R/G 1.04 / B/G 1.00 and 1.00 / 1.01
  on the picked wall - but the JPEGs came out magenta (a white wall turned
  lilac). Cause, in the render (also in upstream): with AWB off the colour
  matrix took its white from the HAL's neutral point, which in Manual is
  the HAL's own guess, not the requested gains. A raw the Manual gains make
  neutral then rendered with the gap between the two as a cast. Manual WB
  now takes its white from the gains, the same rule the DNG's AsShotNeutral
  already follows (color/ColorCalibration.cpp; native test added).
- Checked on the 17U with the fix (white wall, daylight, Auto then pick):
  the wall read R/G 1.07 / B/G 0.97 in the Auto JPEG and 1.00 / 0.97 after
  the pick (linear, centre of the frame); DNG 0.99 / 0.99. No magenta.
- Warm indoor light (17U, lamps, white wall): Auto JPEG R/G 1.34 / B/G 0.78
  on the picked spot (the yellow cast), after the pick 1.01 / 0.96; DNG
  1.13 / 0.90 -> 1.00 / 0.98. In mixed light the rest of the wall follows
  its own light: a part lit from elsewhere read 0.92 / 1.02 after the pick,
  so it can look slightly blue.
- Picking a cream/beige wall made the picture too cool (the pick makes the
  tapped area grey; a white shelf in the same scene went 0.79 / 1.12). The
  hint now says to tap something truly white or grey. Picking the white
  shelf instead: 1.19 / 0.79 in Auto -> 0.95 / 1.00, still felt too cold
  under warm lamps.
- So a warm pick (one that cools the picture) corrects part of the way
  (in log space), keeping some of the light's warmth like stock cameras do;
  a second pick moves closer to neutral. Cool and tint-only picks stay
  full. Checked on the 17U, same scene: shelf 1.22 / 0.78 in Auto -> 1.01 /
  0.93 at 75%; still read too cold by eye, so now 50% (halfway, in log
  space, between Auto and neutral). Checked on the 17U: the shelf went from
  1.07 / 0.88 in Auto to 1.00 / 0.99; the gains moved about 65-75% of the
  way, not 50%, because Manual keeps only temperature and tint, which can't
  hold the pick's exact red/blue gains. Left as is for now (temporary);
  exact gains are in the TODO. A pick on a napkin changed little: with the
  napkin in frame the HAL's Auto already had it near neutral (1.01 / 0.96).

## 0.5.1-17u.4

Ed's upstream #135 first, then this fork's work since 0.5.1-17u.3. Each
item says how it was checked; checks are on a Xiaomi 17 Ultra unless noted.

### From upstream Rawr (Ed): #135

- #135 Bayer bin 22 MP: the smaller reduced size ("reduced25") on Bayer
  lenses now goes through a direct 3x bin (22 MP from 200 MP) instead of
  the 2x bin then resample; colour kernels refitted. The vivo X300 Ultra
  profile (not the 17U's) also sends vivo's pro-mode vendor key on its
  lenses.
- Rawr AE: a still's gain uses the exposure target in effect when the frame
  was taken (kept per frame timestamp), not the one when the burst is
  processed, which for 200 MP can be seconds later.
- On the 17U: its reduced lenses are 4x4 (block sums, not the Bayer bin),
  so the bin changes don't touch the default profile; the AE change applies
  to every photo. Merged without conflicts on top of this fork (#129 to
  #133 recorded as already merged by hand).
- Checked on the 17U after the merge: 50 MP singles and 17-frame
  multiframe on 1x and 3.2x; single and multiframe came out at matching
  brightness. Leaving the app and shooting right after coming back gave
  the same post gain (1.0) as a shot 3 s later.

### Video

- **Gyro stabilisation** (Settings › Video Encoder › Stabilisation: Off,
  Standard, Strong; off by default). From apos-fandango's Rawr X14U fork
  (github.com/apos-fandango/rawr-xiaomi14u, commit 9bd6bac): the gyro
  integrator with its smoothed path and the timestamped shake track. The
  rest of the stabilisation below (applying it in the fast path, OIS off,
  soft edge, the sub-pixel warp with roll, Level horizon) is this fork's
  own. First version: the shake was taken out by moving the crop window
  inside the sensor's spare area in the recording fast path, so it adds no
  GPU pass. Pitch and yaw only (no roll), 4K and 1080p (Open Gate has no
  spare area), fast path only. The crop moves in 2-pixel steps with
  hysteresis, so it doesn't flicker between steps on a steady hand.
  First test: the slow wander of a handheld shot went from ~70/50 px to
  ~6-16 px over 10 s, no dropped frames.
- Stabilisation turns the lens OIS off while it runs (video mode with
  Stabilisation on); the OIS setting itself is kept. Measured on the 17U:
  with OIS on, the lens already removes most of the hand tremor (3-12 Hz)
  that the gyro still sees, so correcting it again doubled the fine jitter
  (1.6 to 3.3 px). With OIS off the gyro matches the image (correlation
  0.89, gain 0.94, no frame lag) and Standard cut the fine jitter of the
  same take by about half. Not yet better than OIS alone: work in progress.
- Smoothing: Standard 1.0 s (was 0.45 s), Strong 2.0 s (was 1.0 s). Walking
  test on the 17U, same route, separate takes (x / y, px at 4K): fine jitter
  OIS alone 1.7 / 0.7, Strong (1.0 s) 1.0 / 0.7; slow sway 0.3-1 Hz OIS
  alone 4.2 / 2.8, Strong 1.4 / 1.8. The old Standard (0.45 s) was no
  better than OIS. Standing still, OIS alone still has less fine jitter
  (it also corrects within the frame). Motion blur without OIS not measured.
- Soft edge: past 60% of the crop margin the smoothed path is pulled
  towards the camera progressively, so a turn eases into the margin instead
  of hitting it (a walk with turns reached the hard limit in 15-18% of
  frames). Known limit: the crop moves in 2-pixel steps, which leaves small
  frame-to-frame jumps (~0.4-0.5 px median vs ~0.1 px with OIS alone);
  sub-pixel moves need resampling, the same work as horizon levelling.
- Fast path: lens shading looked up once per 2x2 cell (all four map
  channels at the cell centre) instead of three bilinear lookups per pixel.
  AOC (A840, P010): 2870 -> 2189 instructions, ALU 1188 -> 882, texture
  reads 57 -> 13, exposed memory latency 29% -> 7.6% of cycles; occupancy
  still 25%.
- Fast path: RAW tile cache in half precision (packed pairs), half the
  shared memory of the float cache (6.4 -> 3.2 KB per workgroup), to raise
  occupancy. AOC: occupancy 25% -> 31% (2453 instructions). 3-minute 4K60
  10-bit recording with both changes vs the morning build: average GPU
  clock 348 -> 286 MHz at similar load (busy x clock -21%), no dropped
  frames.
- Tried and dropped: sub-pixel stabilisation (resampling the frame in the
  fast pass instead of moving the crop in 2-pixel steps). On the 17U it cost
  about twice the GPU work of the regular pass in 3-minute 4K60 takes
  (busy x clock 401-440 vs 215, GPU 460-650 MHz vs 286) even after three
  rounds of optimisation, for ~0.3 px less frame-to-frame jitter.
  Standard/Strong keep the free 2-pixel crop steps of the regular pass.
- Level horizon (Settings › Video Encoder › Stabilisation): turns the
  frame by the tilt from the gravity sensor, keeping the horizon level in
  landscape; it fades out past 45 degrees (portrait). It zooms in 1.1x so
  the frame can turn about 10 degrees, and levels before taking out shake.
  It runs a turned, sub-pixel shader variant that costs about twice the
  GPU work of the regular pass (opt-in, said in the setting).
  First test (no zoom yet): the turn's direction is right (in the video the
  applied turn cancelled the camera's roll, -0.81 vs -0.83 per degree), but
  tilts of up to 15 degrees ran past the ~5 degrees the margin allowed.
  Measured with the 1.1x zoom (gyro log against the recorded horizon): tilts
  up to ~5 degrees came out level (a 4 degree tilt stayed at -0.25), a 21
  degree tilt was levelled by only ~5.5 (the horizon showed ~15-16
  degrees), and no frame had empty corners. That matches the 2304-row
  sensor mode's margin, where 1.1x leaves ~5.5 degrees (the ~10 of the
  first estimate assumed 2560 rows). The zoom now follows the recording's
  margins: the smallest of 1.1x and what a 9 degree turn needs, up to 1.25x
  (about 1.2x from 2304 rows, 1.1x from 2560 or more). More zoom upscales
  more (4K from ~3200 px wide at 1.2x). The STAB log line
  (`adb logcat -s RawrStab`) now shows the zoom and the turn room. The zoom
  is chosen on a take's first frame and kept for the take.
  Checked on the 17U with this build: that take ran 2560 rows (margins
  112/192 px, zoom 1.1x, turn room 9.7 degrees): tilts up to ~9 came out
  level, an 11 degree tilt was turned 9.7 (the horizon kept ~1-3). The 1.2x
  path (2304 rows) is not yet checked on a take.
  Release check, Stabilisation Standard, gyro log against the video and
  the RawrStab trace: on 1x (margins 120/192 px) and 3.2x, both at 1.1x
  with 9.7 degrees of turn room, tilts up to ~9 degrees came out level; at
  14 degrees the trace shows 9.74 applied of 14.2 wanted, so ~4.5 stays
  visible. Strong not checked (the turn room doesn't depend on it).
- Tried and reverted: holding the viewfinder on a lens switch until the
  new lens's first frames settle. It hid the HAL's default-exposure flash,
  but AE still searched at 800 ms on every switch, and in video mode Rawr
  AE's first manual requests switch the HAL to the 2560-row sensor mode
  (the viewfinder jumps sideways); waiting for that froze the viewfinder
  too long. Lens switching is as it was.
- Tried and reverted: a deeper realtime RAW reader (8 images) and ingress
  queue (3 frames) against the start-of-take drop, from apos-fandango's
  X14U fix (rawr-xiaomi14u, commits 39a49615 and b2d85abe). On the 17U a
  3-minute 4K60 take still dropped 7 frames at the start (2-4 before) and
  had 6 one-frame sensor gaps (2-3 before), at a higher GPU clock.

### Lenses (17U profile)

- New lenses 3.2x 200>25 and 4.3x 200>25, after the 200>50 ones: the same
  200 MP tele mode with the smaller reduced output (Ed's "reduced25": the
  50 MP result resampled to half its pixels, 25 MP), for smaller files.
  To see them: Settings > Lens > Reset to device default (or clear the
  app's data); it replaces lenses edited by hand.
- Checked on the 17U: after the reset both lenses sit right after their
  200>50, and they shoot and save.

### Renderer

- Sensor CFA (RAW tab): how the DNG's colour filter array is read, saved
  with that edit only. Layout Auto, Bayer, Quad Bayer 2x2 or 4x4 blocks;
  order as tagged or RGGB, GRBG, GBRG, BGGR. Some apps write a sensor's
  block mosaic tagged as 2x2 Bayer, which renders magenta: a 50 MP Xiaomi
  15 Ultra DNG from Unspektrawesome holds a Quad Bayer (2x2 sites equal,
  RRGG/RRGG/GGBB/GGBB in 4x4). Auto finds that from the data (Rawr's own
  DNGs are always Bayer) and remosaics it to Bayer once, into the raw
  cache, with the remosaic the camera already uses for block sensor modes
  (CfaRemosaic.h). Checked off-device on that DNG: detection picks 2x2 with
  a wide margin and the remosaiced raw renders with correct colour; a true
  Bayer raw stays Bayer.
- Large uncompressed DNGs: the Auto detection now runs on the full decode
  that builds the raw cache (named -auto<n>, so a later open doesn't decode
  again). Reading a region first made tinydng decode the whole strip inside
  its 128 MiB cap, and that 50 MP DNG failed to open ("memory cap
  exceeded"). Checked on the 17U: it opens, detected as Quad 2x2, with
  correct colour; the CFA section shows in the RAW tab.
- Optional Renderer icon in the app drawer (Renderer › options › Icon in
  app drawer), for launchers that don't show app shortcuts. Off by default.
  The Renderer now runs in its own task, so opening it from a launcher
  doesn't bring up the camera.
- Settings › Renderer: opens the Renderer and holds the same app drawer
  icon switch, so it can be found without a launcher shortcut or the long
  press on the gallery thumbnail.
- Checked on the 17U: Settings > Renderer opens it; the drawer icon opens
  the Renderer. Known: sharing a DNG from Google Photos doesn't offer the
  Renderer (it registers for the exact DNG types only).

### Exposure controls

- Manual ISO shows the standard numbers on the third stops: 80, 160, 320,
  640, 1250, 2500 instead of 79, 159, 317, 635, 1270, 2540 (the exact
  values rounded). The 1/24 EV fine steps between them stay; full and third
  stops keep their snapping. Fork change to Ed's scale
  (NativeCapabilityProjection.kt). Checked on the 17U.

### RAW ingress (PR #2 by the-marox)

- GLES bridge for RAW16 on the Xiaomi 15 (by the-marox, commits f3e8c96
  and 8e053d9): where the Vulkan driver refuses the camera's RAW16 buffers,
  the frame is read through a GLES pbuffer context into a buffer Vulkan
  imports, instead of the CPU upload. On only for ro.product.device "dada"
  (Xiaomi 15); `debug.rawr.gles_bridge=1` opts another device in, `=0` opts
  out. Off, the RAW16 ingress is the previous one: on the 17U nothing of
  the bridge runs (no probe, no EGL context); the app only links EGL and
  GLESv3. Merge into yuv-probe: the link line conflict resolved by hand.
- Checked on the 17U: viewfinder normal, a 200 MP tele photo (the case
  that reached the RAW16 fallback before), no GLES_BRIDGE line in the log.
  Tested on the Xiaomi 15 by the-marox.

## 0.5.1-17u.3

Goal of this round: 4K60 10-bit recording without dropped frames on the 17U.

Test conditions for the figures below: Xiaomi 17 Ultra, HEVC at 120 Mbps,
viewfinder quality High, 10-bit unless noted.

### How the GPU work was found

- The video shaders were compiled to SPIR-V by CI (artifact
  `shaders-spv-<sha>`) and analysed with Qualcomm's Adreno Offline
  Compiler (`aoc -arch=a840 -api=Vulkan -dump=stats_perf`). It showed the
  tonemap uber-shader at ~12k instructions with almost no fp16, and the
  quad demosaic at 25% occupancy.
- That is why the fast path replaces the per-pixel tonemap with a 65³ LUT
  baked once per frame and fuses demosaic, colour and YUV output into one
  dispatch. The demosaic occupancy is not addressed yet. AOC is an
  analysis tool only: nothing from Qualcomm ships in the app.

### Video pipeline

- **17U fast path (RAW to YUV in one GPU pass).** Demosaic, lens shading,
  white balance, the render look and the YUV conversion run in a single
  compute dispatch that writes the encoder buffer directly (P010 for 10-bit,
  NV12 for 8-bit). The render look is baked each frame into a 65³ LUT.
  - Measured on the 17U at 4K60 10-bit: 0 dropped frames over 3 minutes with
    the GPU at ~342 MHz; phone power ~4-5 W (earlier builds: ~8-12 W).
  - 4K60 8-bit (NV12) also measured: no encoder buffer drops over ~3 min.
  - Rechecked after this round's changes: 4K60 10-bit, ~3.5 min, ~12,960
    frames to the encoder, none missing.
  - Used only when the recording needs nothing the fast path doesn't do:
    YUV output, highlight recovery off, no denoise, no false-colour or
    defringe correction, no DCP profile, no distortion correction, no
    mirror, quad demosaic at sensor scale 1:1. Otherwise the previous path
    runs (no change in output, higher GPU load).
  - `debug.rawr.video.fast=0` turns it off.
- **Encoder feed.** Finished frames are handed to the encoder before
  waiting on the GPU, and the encoder keeps more buffers in reserve
  (16 writer images, 4 ready). This removed the systematic "no buffer"
  drops on a warm phone.
- Encoder input is P010/NV12 written by the GPU (ImageWriter), no platform
  RGBA conversion.
- Viewfinder refreshes every other frame while recording above 30 fps
  (the recorded video keeps every frame).
- On-screen monitor written at half resolution while recording.
- Scopes recompute at most every 300 ms per frame slot while recording
  (monitor stage ~3.0 ms to ~1.1 ms).
- Idle viewfinder runs at the recording fps above 30 so the sensor mode
  doesn't switch at record start.
- Hardware trilinear render LUT by default on Adreno 840.

### 60 fps sensor modes (blank rows)

- The 17U's 60 fps modes deliver 3072 rows of which only 2560 hold image.
  New per-lens setting `image.cropEdgesHighFps`; the 17U profile drops the
  512 blank bottom rows on 0.6x, 1x, 3.2x and 4.3x. Viewfinder, metering
  and recording use the same area, so there's no blank strip and no
  reframe at record start.
- **Open Gate above 30 fps records 3408x2560 (4:3)** (was 4096x3072,
  which the encoder refused). The 60 fps sensor mode only has 2560 image
  rows, so the frame keeps the 30 fps 4:3 aspect with a centred crop. The
  viewfinder keeps the same 4:3 box; switching 30 to
  60 fps looks like a ~1.2x zoom, and the recording matches what the
  viewfinder shows. At 30 fps Open Gate stays 4096x3072.

### Recording UI

- **Clean recording view:** while recording, the top bar, lens and mode
  selectors, look strip and exposure row fade out. A swipe in any
  direction on the viewfinder shows them for 3 s; a tap still focuses.
  While they're shown, swipes work as before (quick panel).
- Scopes keep their rounded corners while recording (the scope was
  letterboxed to the video aspect and the black bars hid the corners).
- **Do not disturb while recording** (Settings › Video Encoder › While
  recording, off by default). Turns on Do Not Disturb with the user's
  priority rules at record start and restores the previous mode at stop.
  Left alone if Do Not Disturb is already on or changed meanwhile; undone
  on the next launch if the app closed mid-recording. Needs Do Not Disturb
  access (asked the first time).
- Timing row hides SHORT/GPU/LAT/GOP while recording.

### From upstream Rawr (Ed): #129 to #133

- #129 multiframe follows the lens photo remosaic (Detail on quad lenses,
  High elsewhere); full-size quad remosaic runs on the GPU in strips.
- #130 Rexturation; #131 and #132 Rexture fixes around moving subjects
  (blotches, grain patches, moving water).
- #133 Bayer reduced output.
- Merged by hand into the 17U code: the 200 MP fast remosaic (single
  stills and bursts on 4x4 blocks) and the 200 MP JPEG from the blocks
  stay; the zero-copy reduced burst stays for 4x4 blocks, Bayer reduced
  frames take the upload path.
- Checked on the 17U after the merge: 50 MP singles and 17-frame
  multiframe on 1x and 3.2x (DNG and JPEG); 200 MP singles on the tele
  (fast remosaic ~0.8-0.9 s, JPEG ~8.5 s after the press); 4K60 10-bit
  recording with no encoder drops.

### Auxiliary sensors (PR #1 by the-marox)

- **Light meter** (Settings › Display › Light meter, off by default): lux,
  incident EV, colour temperature, mains flicker and laser AF distance from
  the sensors beside the rear cameras, with a warning when the shutter
  speed will band. Values checked on the 17U against another app. Hidden
  in the clean recording view, like the other viewfinder controls. Sits
  at the top centre as the phone is held, in portrait and landscape (in
  landscape it used to spill over the top bar).
- **Antibanding** in Auto follows the phone's flicker sensor when it has
  one.
- **Gyroflow gyro log** (Settings › Video Encoder › Motion data, off by
  default): gyroscope and accelerometer in a .gcsv named like the video
  (the 17U delivers ~238 Hz). Videos in DCIM get it in
  Download/RAWR/Gyroflow; in a picked folder it sits beside the video.
  Not tested in Gyroflow yet: the file format, timing and units were
  checked, the stabilisation itself was not.
- Sensor readings also go into the photo/video metadata (EXIF/XMP).

### Removed for now

- **120 fps** is out of the fps button until the video pipeline records it
  without drops. A saved 120 falls back to 30.

### Fixes

- **Tap-to-focus in the bottom third of the viewfinder.** The exposure /
  look strip swallowed taps across its whole width; now only its buttons
  take taps and the empty space focuses.
- **Scopes ignore the blank rows of the 60 fps modes.** The idle
  waveform/vectorscope sampled the whole frame, padding included, so in
  Open Gate at 60 fps the waveform showed an empty band. They now sample
  only the image area (bottom/right padding).

### Known issues

- One frame can still drop in the first second of a recording; one
  mid-recording drop was seen once in Open Gate at 60 fps.
- The app's main thread uses ~24% of a core while recording.

### Build

- CI "Debug build" workflow: `variant` (debug / benchmark) and
  `skip_tests` inputs; the benchmark variant installs as
  `x17u.rawr.camera.benchmark` ("Rawr 17U Benchmark") beside the debug
  app. Shader SPIR-V uploaded as an artifact.

## 0.5.1-17u.2

- Photo: aspect ratio crop of the JPEG (the DNG stays full), picker in the
  top bar; plane-aware gain map edge crop.
- RAW import cache: 32 entries; a full cache is transient.

## 0.5.1-17u.1

- First signed release of the fork.
