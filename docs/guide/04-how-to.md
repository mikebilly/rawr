# 4. How-to

Short recipes for common situations. Each one uses only what parts 2 and 3 describe.

## A cleaner photo in low light
1. Turn **MULTI-F** on: several frames are merged into one, with less noise.
2. Hold the phone still until the shutter is ready again.
3. On a tripod or a steady surface, use **NIGHT** instead: it plans long frames for you.

## Keep a bright sky from clipping
1. **MULTI-F**, merge **HDR+ Bracketed** (in testing): a burst exposed darker for the highlights, brightened back,
   plus frames for the shadows.
2. Hold still a moment longer, until the shutter is ready.

## The most detail
1. Pick the **50MP** variant of the lens (tap the lens in use, then 50MP).
2. On the tele, **200>50** merges up to 6 frames of 200 MP into a 50 MP DNG; **200 SF** keeps one full 200 MP
   DNG (about 200 MB, no JPEG).

## Set the exposure yourself
1. Tap **SHUTTER** and drag its ruler: the camera still picks the ISO.
2. Tap **ISO** too for full manual; **EV** then shows how far you are from the camera's exposure.
3. A double tap on a value gives it back to the camera.

## Focus by hand with peaking
1. Drag on **AF**: right or up is farther.
2. In **VIEW**, set **PEAKING** to FOCUS (or ALWAYS): the sharp edges are outlined.
3. A double tap on AF returns to autofocus.

## Log video for grading
1. **VIDEO**, then **LOG** on.
2. Codec **APV** for the highest quality (large files), or **HEVC** for smaller ones.
3. **Open Gate** records the whole 4:3 sensor, so you can reframe to any shape later.

## Use a DCP colour profile
1. Tap **DCP**: in Studio and Minimal it is in the Fn row; in Classic it is in the top bar, between WB and VIEW
   (with **Settings > Viewfinder & controls > DCP Quick Select** on). It lists the lens's profiles.
2. Pick one, or the camera's own colour (DEFAULT). The key shows the profile in use; a long press opens the lens
   settings.

## Open Rawr from the lock screen's camera shortcut (HyperOS)
HyperOS's double press on the power button always opens Xiaomi's camera, but the camera shortcut on the lock screen
can open Rawr. It is set once from a Windows computer with adb (Google's
[platform-tools](https://developer.android.com/tools/releases/platform-tools), unzipped anywhere):
1. On the phone, in **Settings > Additional settings > Developer options**, turn on **USB debugging** and
   **USB debugging (Security settings)** (Xiaomi may ask for the Mi account and a SIM card). Connect the phone and
   allow the computer when the phone asks.
2. On the computer, open a Command Prompt and download the script and its two files into one folder:
   ```
   mkdir %USERPROFILE%\Downloads\rawr-hyperos
   cd /d %USERPROFILE%\Downloads\rawr-hyperos
   curl -LO https://raw.githubusercontent.com/utalpt/rawr/xiaomi-17u/tools/hyperos/lock-screen-camera.bat
   curl -LO https://raw.githubusercontent.com/utalpt/rawr/xiaomi-17u/tools/hyperos/lock-screen-camera-release.json
   curl -LO https://raw.githubusercontent.com/utalpt/rawr/xiaomi-17u/tools/hyperos/lock-screen-camera-debug.json
   ```
3. Tell the script where adb is (change the path to where you unzipped platform-tools) and run it with `release`
   (or `debug` for the test build):
   ```
   set ADB=%USERPROFILE%\Downloads\platform-tools\adb.exe
   lock-screen-camera.bat release
   ```
   It saves the current shortcut to `lock-screen-camera-backup.txt` first, then shows the new one: its
   `targetPackage` should be `x17u.rawr.camera` (`x17u.rawr.camera.debug` for the test build).
4. Turn **USB debugging (Security settings)** off again: the shortcut stays.
5. On the lock screen, drag the camera icon: the phone asks to unlock, then Rawr opens in Photo. The icon is still
   Xiaomi's camera icon.

To put Xiaomi's camera back, run `lock-screen-camera.bat stock` from the same folder. Editing the lock screen
shortcuts in HyperOS's own menu, or a system update, may also put it back.

## Save settings you use often
1. Show **MEM** (**Fn > EDIT**, the **+** on MEM, DONE).
2. Set the exposure, white balance, focus, look and file type, then long press a MEM place to save them.
3. Later, tap MEM and the place: the settings come back. **BACK** undoes it.

Next: [5. Problems and reporting](05-problems.md).
