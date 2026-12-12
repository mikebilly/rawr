# 5. Problems and reporting

## Common problems

| Problem | What to try |
|---|---|
| A lens or variant is missing, or behaves oddly after an update | **Settings > Lenses > Reset to device default** (bottom of the list). Your own lens changes are lost |
| The picture is black or frozen | Close Rawr completely (swipe it out of the recent apps) and open it again |
| A key you use disappeared (Studio, Minimal) | **Fn > EDIT**: it may be hidden (+ brings it back) or in the other row (tap it) |
| The photo takes a while to appear | Multiframe merges, 50 and 200 MP photos are processed after the shot; the gallery button shows it when done |
| Coloured dots in long exposures | Hot pixels: frames of 1/8 s or longer are repaired; report it if dots remain |
| LOFIC does not work | It needs Anton Tretiakov's root module and was tested only on some xiaomi.eu builds |

## Reporting a problem

1. Right after the problem, open **Settings > System > Debug > Export Diagnostic Bundle** and save the zip.
2. Write down what you did, step by step, and what you expected.
3. Say which build (release or debug, and its version: Settings > About), your phone and its system version.
4. Add a screenshot or a short screen recording if it shows the problem.
5. Send it as an issue on [GitHub](https://github.com/utalpt/rawr/issues) or in the Rawr group on Telegram,
   [t.me/comrawr](https://t.me/comrawr), with the zip.

Feedback on what is **in testing** in the debug build is especially welcome: that is what it is for.

Next: [6. Glossary](06-glossary.md).
