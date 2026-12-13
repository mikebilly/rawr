# Capture sharpening

GPU port of RawTherapee's Capture Sharpening (`rtengine/capturesharpening.cc`,
`rt_algo.cc`, `boxblur.cc`, `gauss.cc` at RT `b2ee504`): Richardson-Lucy
deconvolution of luminance with a Gaussian PSF, gated by a contrast/clip blend
mask and applied to RGB as a luminance ratio. Auto radius (diagonal green
ratios) and auto contrast (flat-tile search) run on the GPU; nothing is read
back.

API: `include/capture_sharpening/CaptureSharpening.h`. Create from a
`rawr::vk::GpuContext`, then `record()` into the caller's command buffer. The
image is the demosaiced pre-white-balance camera RGB (RGBA16F, white = 1),
sharpened in place. Run it right after demosaic, before denoise and white
balance (RT's order). Native CFA samples must be intact (AMaZE, RCD, VNG and the
merge keep them): the radius and the fallback clip mask read them back.

## Passes

| Pass | Shader |
|---|---|
| Auto radius (max accepted green ratio, one atomic per workgroup) | `cs_radius` |
| Radius finalize, deconvolution dispatch sizes, contrast-search selects | `cs_select` |
| Auto contrast: 10x10 block stats, 80/40 px tile scans, refine, threshold | `cs_luma_blocks`, `cs_tile_stats`, `cs_contrast` |
| Blend mask: clip x contrast sigmoid, then RT's Young-van Vliet blur (rows on a transposed copy, columns) | `cs_blend_raw`, `cs_iir`, `cs_transpose` |
| Original luminance copy | `cs_yold` |
| Richardson-Lucy on 32x32 tiles in shared memory, applied in place (radius above 0.84, more than 12 iterations, corner offset) | `cs_deconv` |
| Richardson-Lucy in row bands on fp16 planes, four pixels per invocation (radius up to 0.84) | `cs_rl` |
| Strip mode: saves originals an earlier strip has sharpened | `cs_apron` |

`cs_deconv` is specialized per kernel size (3/5/7/9/13); `cs_select` writes
indirect dispatch sizes so only the size matching the GPU-side radius runs.
Tiles follow RT's row-major order: the last tile of a row/column overlaps its
predecessors and blends over their result, so the deconvolution runs as four
phases (interior, row ends, bottom row, corner).

Viewfinder friendliness: `RecordInfo::deconvBandRows` with
`setTileBoundary()` lets the caller submit between bands of tile rows. Memory:
images above `maxStripPixels` (default 24 Mpx, ~150 MB of scratch) run in
horizontal strips; radius and contrast are still chosen over the whole frame
and the output matches a whole-frame run (50 MP: byte-identical in 3 strips).

## Banded Richardson-Lucy (radius up to 0.84)

Real captures pick radii of 0.6-0.8, the 3 and 5 tap kernels, where the tiled deconvolution is dominated by per-tile
overhead (a 32x32 core in a 42x42 window is blurred 1.7 times, and the edge tiles run in four sequential phases).
`cs_rl` runs the same iteration (RT's disc-truncated Gaussian, as a separable pass plus the four corner taps with
renormalised weights) on bands of rows with a halo of 4 rows per iteration, on fp16 planes holding four horizontal
pixels per invocation and a 16x16 workgroup. The GPU-chosen sigma gates it: `cs_select` gives the tiled variants no
work for sigma <= 0.84 and `cs_rl` returns at once for larger sigma, so both are recorded and one runs.
Device (V2562, 12.5 MP, 2 iterations): deconvolution 31 -> 20 ms (3 taps) and 43 -> 21 ms (5 taps); 3 / 5 / 10
iterations at radius 0.75: 57 -> 26, 84 -> 36, 151 -> 61 ms. One band, 16-row bands and six strips give the same
output (bit-identical across bands). Against the tiled path at 2 iterations: 71.5 dB, 0.011 % of pixels differ by
more than 0.01 (fp16 storage only). Without RT's iteration check the difference grows with iterations (57.6 dB at 5,
50.2 dB at 10) and strong edges overshoot slightly more; the image border is sharpened too (RT leaves the outer
5 px alone). Not used with a corner offset or more than 12 iterations (the halo must stay inside the strip context).
`CS_RL=0` in the validator selects the tiled path for comparison.

## Deviations from RT

- Kernels of 9 and 13 taps (sigma above 1.15) convolve as two 1-D Gaussian passes
  instead of RT's disc-truncated 2-D kernel. The square kernel keeps the corner taps,
  0.6 % of the weight at sigma 1.9; on a 12.5 MP frame the result matches the disc kernel
  to fp16 rounding (Mac, fixed radius 1.9: max abs 1.2e-4). The 3 / 5 / 7 kernels stay
  exact. On Adreno 840 the register-blocked 2-D path gave wrong odd columns (a period-2
  vertical stripe) at 9 taps and wrong values at 13 even with one column per thread, so
  the separable path is also the correct one there. Device (V2562, 12.5 MP, radius 1.9,
  2 iterations): deconvolution 77 -> 30 ms, whole pass 120 -> 65 ms.
- Scalar float on the GPU instead of RT's float/double mix: ~1 ulp per value.
- The tile scratch ring is reset per tile; RT reuses it per OpenMP thread, which
  only changes results with a corner offset (and is schedule-dependent in RT).
- Lab L uses the exact formula instead of RT's 65536-entry LUT.
- The 0.95 clip threshold comes from the sensor clip state when bound.

## Validation

Tools in `tools/` (generated files go to `tmp/capture_sharpening/`):

1. `rt_harness/build.sh` compiles RT's functions verbatim (scalar, single
   thread, no FP contraction) into `cs_ref`; `parity.py` checks
   `capsharp_reference.py` (NumPy port) against it: bit-identical on 9
   synthetic cases covering every kernel size, auto radius/contrast, the
   iteration check, the corner offset and clipped highlights.
2. Host validator (`-DCAPTURE_SHARPENING_BUILD_TESTS=ON`, MoltenVK) plus
   `compare_gpu.py`: GPU vs NumPy on a DNG (decoded with the gain maps and RT's
   AMaZE from `rt_amaze/`) or a synthetic scene. 50 MP and 12.5 MP: radius and
   contrast exact, ~82 dB RGB, sharpening-delta correlation 0.99995+.
3. `run_dng.py` renders iteration-count comparison crops.

Device (V2562, Adreno 840, standalone validator, thermal status 0):

| Level | 12.5 MP | 50 MP |
|---|---|---|
| 3 iterations | 80 ms | 338 ms |
| 5 iterations | 105 ms | 451 ms |
| 10 iterations | 165 ms | 725 ms |

Validator switches: `CS_BAND_ROWS=16` runs the deconvolution in bands as the app does, `CS_CLIP_STATE=1` binds an
all-unclipped sensor clip state (the app always has one) and `=2` a sparse random one that exercises the clip mask. It
prints each run's wall time and per-pass GPU time; compare `md5sum gpu_rgb.f32` between builds for bit-identity.

Exact speed-ups (V2562, 12.5 MP, sensor clip state bound, output md5 unchanged on a frame with clipped sites):
the blend-mask clip test keeps per-row bit masks dilated by 2 and by 1, so a pixel reads 5 words instead of 21 flags
(`blendRaw` 12.8 -> 9.0 ms); the Young-van Vliet passes load 4 samples ahead of each group (`iirRows` 7.4 -> 6.8,
`iirCols` 5.3 -> 5.1; 8 and 16 gave no more). Real captures pick radius 0.6-0.8 (3 and 5 tap kernels), where the
analysis passes before the deconvolution cost about as much as the 2-3 iterations themselves.

Tried and slower on Adreno 840: 8-row register blocks, skipping the zero
disc-corner taps through a specialization-constant branch, and reading the
original luminance from global memory to halve shared memory.
