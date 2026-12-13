#!/usr/bin/env sh
# Regenerates shaders/spv/<pass>.spv (float32 scratch) and shaders/spv/<pass>_h.spv (float16 scratch, used when the
# device has 16-bit storage buffers) from shaders/amaze.wgsl with naga, then validates each module for Vulkan 1.1.
# The _h variant is the same source with `alias SE=f32;` replaced by f16 and `enable f16;` prepended. Requires `naga` (cargo install naga-cli)
# and spirv-dis/spirv-as/spirv-val on PATH, or NAGA / SPIRV_* set explicitly.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
NAGA=${NAGA:-naga}
SPIRV_VAL=${SPIRV_VAL:-spirv-val}
SPIRV_DIS=${SPIRV_DIS:-spirv-dis}
SPIRV_AS=${SPIRV_AS:-spirv-as}
SRC="$ROOT/shaders/amaze.wgsl"
OUT="$ROOT/shaders/spv"
mkdir -p "$OUT"
HALF_SRC="$OUT/.amaze_h.wgsl"
{ echo "enable f16;"; sed 's/^alias SE=f32;/alias SE=f16;/' "$SRC"; } > "$HALF_SRC"
grep -q '^alias SE=f16;' "$HALF_SRC" || { echo "alias SE=f32; not found in $SRC" >&2; exit 1; }
# Order matters: src/Pipeline.cpp records the passes in this sequence.
for VARIANT in "" "_h"; do
  if [ -z "$VARIANT" ]; then VSRC="$SRC"; else VSRC="$HALF_SRC"; fi
  for PASS in amaze_gradients amaze_candidates amaze_choose amaze_weights \
              amaze_nyquist amaze_nyquist_vote amaze_area amaze_hvwt_seq amaze_green \
              amaze_refine amaze_diagonal amaze_pmwt_seq amaze_rbint amaze_correct \
              amaze_chroma amaze_finish; do
    FILE="$OUT/$PASS$VARIANT.spv"
    "$NAGA" --entry-point "$PASS" --shader-stage compute "$VSRC" "$FILE"
    # naga decorates every array with ArrayStride; Vulkan forbids explicit layout
    # on Workgroup storage. Drop it from fixed-size arrays no struct references
    # (here: only the var<workgroup> rows).
    TMP="$OUT/$PASS$VARIANT.spvasm"
    "$SPIRV_DIS" --raw-id "$FILE" -o "$TMP"
    awk 'NR == FNR {
           if ($2 == "=" && $3 == "OpTypeArray") arr[$1] = 1
           if ($2 == "=" && $3 == "OpTypeStruct") for (i = 4; i <= NF; i++) used[$i] = 1
           next
         }
         !($1 == "OpDecorate" && $3 == "ArrayStride" && ($2 in arr) && !($2 in used))' "$TMP" "$TMP" > "$TMP.new"
    "$SPIRV_AS" --target-env vulkan1.1 "$TMP.new" -o "$FILE"
    rm -f "$TMP" "$TMP.new"
    "$SPIRV_VAL" --target-env vulkan1.1 "$FILE"
  done
done
rm -f "$HALF_SRC"
echo "AMaZE SPIR-V regenerated: $("$NAGA" --version)"
