package com.rawr.camera.settings.model

/** Stable native IDs; paired gamut and transfer are inseparable recording profiles. */
enum class VideoLogProfile(val label: String, val nativeId: Int, val gamut: LutGamut, val transfer: LutTransfer) {
    LogC3("ARRI LogC3 EI800", 4, LutGamut.ArriWideGamut3, LutTransfer.LogC3),
    SLog3("Sony S-Log3", 5, LutGamut.SonySGamut3Cine, LutTransfer.SLog3),
    VLog("Panasonic V-Log", 6, LutGamut.PanasonicVGamut, LutTransfer.VLog),
    FLog2C("FUJIFILM F-Log2 C", 7, LutGamut.FujifilmFGamutC, LutTransfer.FLog2C),
    DaVinciIntermediate("DaVinci Intermediate", 8, LutGamut.DaVinciWideGamut, LutTransfer.DaVinciIntermediate),
    // Rawr 17U fork: HDR video, HLG in Rec.2020 (native render profile 11), 10-bit like the LOG profiles.
    Hlg("HDR HLG", 11, LutGamut.Rec2020, LutTransfer.Hlg),
    // Rawr 17U fork: HDR10, PQ (ST 2084) in Rec.2020 (native render profile 12), 10-bit.
    Pq("HDR PQ", 12, LutGamut.Rec2020, LutTransfer.Pq),
    // Rawr 17U fork (labels short enough for the look chips): the same HDR video rendered by OpenDRT (Jed Smith, GPL-3; native profiles 13/14), signalled
    // as HLG / PQ like the two above.
    HlgOpenDrt("HLG ODRT", 13, LutGamut.Rec2020, LutTransfer.Hlg),
    PqOpenDrt("PQ ODRT", 14, LutGamut.Rec2020, LutTransfer.Pq)
}
