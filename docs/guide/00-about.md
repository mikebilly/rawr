# 0. About

## Rawr

Rawr is a RAW camera app for Android written by Ed (adityawarmanfw). It takes the sensor's RAW frames straight
from the camera and develops them itself: merging several frames for less noise, its own colour and tone, film
looks, and DNG files you can edit later. Ed's app: [github.com/adityawarmanfw/rawr](https://github.com/adityawarmanfw/rawr).

## Rawr 17U (this fork)

Rawr 17U is an unofficial modified version of Rawr, made for the Xiaomi 17 Ultra by Paulo Gonçalves. It follows
Ed's app closely (each of his changes is taken in, credited to him) and adds what the 17 Ultra's cameras can do:
50 MP on the main, ultra-wide and tele cameras, 200 MP on the tele, LOFIC on the main camera, RAW and log
video, its own capture screens and more. Every addition is listed in the
[README](../../README.md#what-this-fork-adds-xiaomi-17-ultra), and every change, with how it was tested, in the
[CHANGELOG](../../CHANGELOG.md).

It is not affiliated with or endorsed by Ed. Questions about this fork go to its
[GitHub page](https://github.com/utalpt/rawr) or the Rawr group on Telegram
([t.me/comrawr](https://t.me/comrawr)), not to Ed directly.

## Which phones

- **Xiaomi 17 Ultra:** the phone the fork is made and tested on. Its lens setup (every lens and its variants)
  is built into the app.
- **Xiaomi 15 Ultra:** some features are made for it too, tested by people in the community rather than on the
  17 Ultra; the CHANGELOG says which.

## Release and debug builds

There are two builds, and they install side by side:

| | Release | Debug |
|---|---|---|
| App name | Rawr 17U | Rawr Debug |
| Where | [Latest release](https://github.com/utalpt/rawr/releases/latest) | [Debug page](https://github.com/utalpt/rawr/releases/tag/debug) |
| What it has | Tested on the 17 Ultra | The release plus what is still being tested, often things that need more phones |
| How often | When a batch of changes is ready | Every change to the fork |

Use the release for your photos. Install the debug as well if you want to try new things early and send
feedback; each release page and the debug page say what is new.

Next: [1. Getting started](01-getting-started.md).
