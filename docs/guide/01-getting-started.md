# 1. Getting started

## Install

1. Download the APK: the release `rawr17u-<version>.apk` from the
   [latest release](https://github.com/utalpt/rawr/releases/latest), or the debug
   [rawr-debug.apk](https://github.com/utalpt/rawr/releases/download/debug/rawr-debug.apk).
2. Open it on the phone and allow installing from that app (browser or file manager) when Android asks.
3. A newer version installs over the previous one and keeps your settings.

The lens setup (50 MP, 200 MP, vendor keys) is built into the app. If you restored an old backup or edited
lenses and something looks wrong, **Settings > Lenses > Reset to device default** (at the bottom of the list)
puts the current setup back.

Optional: a set of recommended settings, [`presets/Rawr17U-recommended.zip`](../../presets/Rawr17U-recommended.zip),
imported with **Settings > System > Backup & restore > Import Backup** (settings only, no lenses).

## Permissions

Android asks for each permission the first time something needs it, not all at once. Only the camera is needed to
take photos.

| Permission | When it is asked | What it is for |
|---|---|---|
| Camera | First start | Taking photos and video |
| Microphone | First video, or turning on Voice Shutter | Sound in videos; listening for Voice Shutter |
| Photos | Opening your photos in the Renderer | Developing photos that are already on the phone |
| Notifications | Developing photos in the Renderer | Showing the progress while they are developed |
| Location | Turning on **Settings > Photo > Capture > Location Tagging** | Where a photo was taken, saved in its file |
| Do Not Disturb access | Turning on **Settings > Video > Do not disturb** | Silencing calls and notifications while you record |

## The first-start card

The first time the app opens (and once after updating from a version without it) a card asks you to
**choose your capture screen**. The real camera runs under it and its buttons work, so you can try each one:

- Swipe on the card, or tap its arrows, to go through **Studio**, **Minimal**, **Classic** and **Original**
  (Ed's own screen).
- The dots pick the screen's colour.
- **Use this** keeps both.

You can change it any time in **Settings > Viewfinder & controls > Layout**. In Studio and Minimal, **Fn > EDIT**
arranges the buttons. Part 2 describes each screen.

## Your first photo

1. Keep **PHOTO** selected at the bottom.
2. Pick a lens in the lens row: **1x** is the main camera. A lens can have variants (Normal, 50MP, and others);
   Normal is the everyday one.
3. Leave the values (ISO, shutter, EV, WB, focus) on auto: by default the camera sets them.
4. Press the shutter. Some modes merge several frames, so hold the phone still until the shutter is ready again.
5. The gallery button beside the shutter opens the photo.

Photos are saved in **DCIM/Camera** (or the folder chosen in **Settings > System > Storage**) as `RAWR_<date>_<time>.dng` (the RAW) and `.jpg`; the **FILE** key
(Studio and Minimal) or Settings choose DNG, JPEG or both.

Next: [2. Capture screen](02-capture-screen.md).
