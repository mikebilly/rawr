#pragma once
#include <array>
#include <cstdint>

namespace tonemap::color {

enum class Gamut : uint32_t {
    SRgbRec709 = 0,
    AcesCgAp1 = 1,
    DaVinciWideGamut = 2,
    Rec2020 = 3,
    ArriWideGamut3 = 4,
    SonySGamut3Cine = 5,
    PanasonicVGamut = 6,
    FujifilmFGamutC = 7,
};

enum class TransferFunction : uint32_t {
    Linear = 0,
    SRgb = 1,
    DaVinciIntermediate = 2,
    Rec2020 = 3,
    Gamma22 = 4,
    Gamma24 = 5,
    LogC3 = 6,
    SLog3 = 7,
    VLog = 8,
    FLog2C = 9,
    Rec709 = 10,
    // Rawr 17U fork: HLG (ITU-R BT.2100) for HDR video. Scene-linear with diffuse white at 1.0 lands on the
    // reference-white code 0.75 (BT.2408); above 0.5 of the HLG range it rolls off smoothly instead of clipping.
    Hlg = 11,
    // Rawr 17U fork: PQ (SMPTE ST 2084) for HDR10 video. Scene-linear diffuse white 1.0 is 203 cd/m2 (BT.2408),
    // linear up to 400 cd/m2, then a smooth roll-off towards a 1000 cd/m2 peak instead of clipping.
    Pq = 12,
    // Rawr 17U fork: HLG / PQ video rendered by OpenDRT (Jed Smith, GPL-3; tonemap shader color/opendrt.glsl). As a
    // plain transfer they are the Hlg / Pq curves.
    HlgOpenDrt = 13,
    PqOpenDrt = 14,
};

struct ColorSpace {
    Gamut gamut = Gamut::SRgbRec709;
    TransferFunction transfer = TransferFunction::SRgb;
    bool operator==(const ColorSpace& other) const { return gamut == other.gamut && transfer == other.transfer; }
};

using Mat3 = std::array<float, 9>;  // row-major
using Vec3 = std::array<float, 3>;

float encodeTransfer(float linear, TransferFunction tf);
float decodeTransfer(float encoded, TransferFunction tf);
Vec3 encodeTransfer(Vec3 linear, TransferFunction tf);
Vec3 decodeTransfer(Vec3 encoded, TransferFunction tf);
Mat3 linearGamutMatrix(Gamut source, Gamut destination);
Vec3 applyMatrix(const Mat3& m, Vec3 v);
Vec3 convert(Vec3 rgb, ColorSpace source, ColorSpace destination);

}  // namespace tonemap::color
