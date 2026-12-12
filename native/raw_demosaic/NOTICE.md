# raw_demosaic — NOTICE

Part of Rawr and distributed with it under **GPL-3.0-only** (see the repository
root `LICENSE` and `NOTICE`).

This module is a GPU port / derivative of GPL-3.0-or-later upstream code.
Copyright in the original code remains with its authors:

- **RCD** demosaic: derived from **librtprocess**
  (<https://github.com/CarVac/librtprocess>), GPL-3.0-or-later, which
  incorporates code from **RawTherapee**
  (<https://github.com/RawTherapee/RawTherapee>). RCD algorithm by Luis Sanz
  Rodríguez; librtprocess and RawTherapee contributors.
- **VNG4** demosaic: derived from **librtprocess** (unclamped variant),
  GPL-3.0-or-later.
- **AMaZE** demosaic: derived from **librtprocess** / RawTherapee `amaze.cc`
  and **darktable** `src/iop/demosaicing/amaze.cc`, GPL-3.0-or-later. AMaZE
  algorithm Copyright (C) 2008-2010 Emil Martinec, optimizations by Ingo
  Weyrich; darktable Copyright (C) 2011-2024 darktable developers. The GPU pass
  structure was adapted from a privately shared GPL-3.0 WGSL implementation
  (2026), whose copyright remains with its author.
- **AMaZE fast path** (`amaze/shaders/fast`, `PipelineConfig::fast`): the twelve passes are derived from
  **PhotonCamera by Eszdman** (<https://github.com/eszdman/PhotonCamera>, branch `vulkan`, commit
  3e68e362eda3484d8269251e8ef51c7678249020, `app/src/main/cpp/shaders/shared/shaders/amaze`), Copyright (C) 2020-2022
  Eszdman, GPL-3.0-or-later (this is not bjzhou's PhotonCamera listed in the root `THIRD_PARTY_NOTICES.md`). The AMaZE
  algorithm credits above apply. Changed for Rawr: runtime CFA layout and white balance, input read straight from
  the packed CFA image or the normalized float buffer, and the final pass writing the RGBA16F output image.
- **Dual** (RCD+VNG4 / AMaZE+VNG4) blend: derived from **RawTherapee**,
  GPL-3.0-or-later.
- **quadfix** pre-filter: original to Rawr.

Files here are modified ports; individual files carry provenance comments naming
the upstream function or pass they reproduce. Full third-party notices are in the
repository root `THIRD_PARTY_NOTICES.md`.
