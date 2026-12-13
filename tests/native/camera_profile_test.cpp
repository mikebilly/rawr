#include <cassert>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "camera/CameraProfileJson.h"
#include "camera/SessionRecipe.h"
#include "camera/CameraRouting.h"
#include "geometry/RawGeometry.h"

using rawrcam::geometry::isSupportedRawGeometry;
using rawrcam::geometry::negotiateRawStream;
using rawrcam::geometry::RawPixelFormat;
using rawrcam::geometry::RawStreamOption;
using rawrcam::geometry::RawStreamPreference;
using PropertyReaderFn = rawrcam::camera::PropertyReader;

namespace {

void testGeometryGate() {
    assert(isSupportedRawGeometry(4080, 3064));
    assert(isSupportedRawGeometry(4096, 3072));
    assert(isSupportedRawGeometry(4000, 3000));
    assert(isSupportedRawGeometry(8192, 6144));
    assert(isSupportedRawGeometry(12288, 4096));
    assert(!isSupportedRawGeometry(4081, 3064));   // odd width
    assert(!isSupportedRawGeometry(4080, 3065));   // odd height
    assert(!isSupportedRawGeometry(640, 480));     // below multiframe minimum
    assert(!isSupportedRawGeometry(16386, 4096));  // above maxImageDimension2D
}

void testNegotiation() {
    const std::vector<RawStreamOption> x200u = {
        {RawPixelFormat::Raw16, 4096, 3072},
        {RawPixelFormat::Raw10, 4096, 3072},
    };
    // Preferred size missing (dev-phone 4080x3064 route on another phone) -> largest RAW16.
    auto chosen = negotiateRawStream(x200u, {RawPixelFormat::Raw16, 4080, 3064});
    assert(chosen && *chosen == (RawStreamOption{RawPixelFormat::Raw16, 4096, 3072}));

    // Exact preferred size is kept even when a larger one exists.
    const std::vector<RawStreamOption> devPhone = {
        {RawPixelFormat::Raw16, 4080, 3072},
        {RawPixelFormat::Raw16, 4080, 3064},
    };
    chosen = negotiateRawStream(devPhone, {RawPixelFormat::Raw16, 4080, 3064});
    assert(chosen && *chosen == (RawStreamOption{RawPixelFormat::Raw16, 4080, 3064}));

    // "Negotiate" preference picks the largest area.
    chosen = negotiateRawStream(devPhone, {});
    assert(chosen && chosen->height == 3072);

    // RAW10-only device falls back to RAW10.
    const std::vector<RawStreamOption> raw10Only = {{RawPixelFormat::Raw10, 4000, 3000},
                                                    {RawPixelFormat::Raw10, 2000, 1500}};
    chosen = negotiateRawStream(raw10Only, {});
    assert(chosen && *chosen == (RawStreamOption{RawPixelFormat::Raw10, 4000, 3000}));

    // An explicit RAW10 preference wins over available RAW16.
    chosen = negotiateRawStream(x200u, {RawPixelFormat::Raw10, 0, 0});
    assert(chosen && chosen->format == RawPixelFormat::Raw10);

    // Unusable sizes are skipped: odd, too large, RAW10 width not a multiple of 4.
    const std::vector<RawStreamOption> awkward = {{RawPixelFormat::Raw16, 4081, 3064},
                                                  {RawPixelFormat::Raw16, 20000, 15000},
                                                  {RawPixelFormat::Raw10, 4002, 3000},
                                                  {RawPixelFormat::Raw16, 3264, 2448}};
    chosen = negotiateRawStream(awkward, {});
    assert(chosen && *chosen == (RawStreamOption{RawPixelFormat::Raw16, 3264, 2448}));

    assert(!negotiateRawStream({}, {}));
    assert(!negotiateRawStream({{RawPixelFormat::Raw16, 640, 480}}, {}));
}

// Every camera/profiles/*.json must parse strictly (the app silently drops a
// broken one), with a unique id.
void testEmbeddedProfiles() {
    using namespace rawrcam::camera;
    static const char* const sources[] = {
#include "camera/BuiltInCameraProfiles.inc"
    };
    std::vector<std::string> ids;
    for (const char* source : sources) {
        std::string error;
        const auto parsed = parseBuiltInProfile(source, &error);
        if (!parsed) std::cerr << "built-in profile rejected: " << error << '\n';
        assert(parsed);
        for (const auto& id : ids) assert(id != parsed->profile.id);
        ids.push_back(parsed->profile.id);
    }
    assert(builtInProfiles().size() == ids.size());
}

PropertyReaderFn props(std::map<std::string, std::string> values) {
    return [values](const std::string& name) {
        const auto it = values.find(name);
        return it == values.end() ? std::string() : it->second;
    };
}

void testProfileMatching() {
    using namespace rawrcam::camera;
    // Global X300 Ultra: exact, tested model.
    auto m = matchBuiltInProfile(props({{"ro.product.model", "V2562"}, {"ro.vivo.product.model", "PD2547F_EX"}}));
    assert(m.profileId == "vivo_x300_ultra" && m.rule == "model" && m.verified);
    // China variants: listed but untested.
    for (const char* model : {"V2547A", "V2547DA"}) {
        m = matchBuiltInProfile(props({{"ro.product.model", model}}));
        assert(m.profileId == "vivo_x300_ultra" && m.rule == "model" && !m.verified);
    }
    // An unlisted variant is caught by vivo's project code.
    m = matchBuiltInProfile(props({{"ro.product.model", "V2547X"}, {"ro.vivo.product.model", "PD2547"}}));
    assert(m.profileId == "vivo_x300_ultra" && m.rule == "property:ro.vivo.product.model" && !m.verified);
    // X300 Pro (Dimensity 9500 / Mali): exact, tested model.
    m = matchBuiltInProfile(props({{"ro.product.model", "V2514"}}));
    assert(m.profileId == "vivo_x300_pro" && m.rule == "model" && m.verified);
    // Chinese standard and satellite variants are recognized, but not device-tested.
    for (const auto* model : {"V2502A", "V2502DA"}) {
        m = matchBuiltInProfile(props({{"ro.product.model", model}}));
        assert(m.profileId == "vivo_x300_pro" && m.rule == "model" && !m.verified);
    }
    // OPPO Find X8 Ultra (PKJ110): listed, not device-tested as a built-in.
    m = matchBuiltInProfile(props({{"ro.product.model", "PKJ110"}}));
    assert(m.profileId == "oppo_x8u" && m.rule == "model" && !m.verified);
    const auto x8u = builtInCameraProfile("oppo_x8u");
    assert(x8u.lenses.size() == 9);
    assert(routeForLens(x8u, "1x")->cameraId == "0" && routeForLens(x8u, "1x")->physicalCameraId == "2");
    assert(routeForLens(x8u, "F1x")->cameraId == "1" && routeForLens(x8u, "F1x")->mirror);
    const auto x8uMain50 = routeForLens(x8u, "H1x");
    assert(x8uMain50 && x8uMain50->photoStream && x8uMain50->photoStream->width == 8192 &&
           x8uMain50->photoStream->height == 6144);
    const auto pro = builtInCameraProfile("vivo_x300_pro");
    assert(pro.lenses.size() == 3);
    assert(routeForLens(pro, "UW")->cameraId == "4" && routeForLens(pro, "1x")->cameraId == "2");
    assert(routeForLens(pro, "3.5x")->cameraId == "3");
    // Camera 5 is the same telephoto sensor as camera 3, so it is not offered as a fourth lens.
    assert(!routeForLens(pro, "8x"));
    // Xiaomi 17 Ultra (nezha) and 15 Ultra (xuanyuan): listed models are exact, other variants match by codename.
    m = matchBuiltInProfile(props({{"ro.product.model", "25128PNA1G"}}));
    assert(m.profileId == "xiaomi_17_ultra" && m.rule == "model" && m.verified);
    m = matchBuiltInProfile(props({{"ro.product.model", "2512BPNDAG"}}));
    assert(m.profileId == "xiaomi_17_ultra" && m.rule == "model" && !m.verified);
    m = matchBuiltInProfile(props({{"ro.product.model", "25128PNAXX"}, {"ro.product.device", "nezha"}}));
    assert(m.profileId == "xiaomi_17_ultra" && m.rule == "property:ro.product.device" && !m.verified);
    m = matchBuiltInProfile(props({{"ro.product.model", "25010PN30G"}}));
    assert(m.profileId == "xiaomi_15_ultra" && m.rule == "model" && !m.verified);
    const auto x17 = builtInCameraProfile("xiaomi_17_ultra");
    for (const char* id : {"1x 50MP", "0.6x 50MP", "Tele 50MP", "Tele 200>50", "Tele 200>25"}) {
        const auto lens = routeForLens(x17, id);
        assert(lens && lens->photoStream);
    }
    const auto x17Tele200 = routeForLens(x17, "Tele 200>50");
    assert(x17Tele200->photoStream->width == 16320 && x17Tele200->photoStream->height == 12288 && x17Tele200->photoReduced);
    // The 60 fps video modes pad blank rows at the bottom of the frame (image.cropEdgesHighFps); stills keep every row.
    for (const char* id : {"0.6 Normal", "1x Normal", "Tele Normal"}) {
        const auto lens = routeForLens(x17, id);
        assert(lens && lens->highFpsCropBottom == 512 && lens->highFpsCropTop == 0 && lens->highFpsCropLeft == 0 &&
               lens->highFpsCropRight == 0 && lens->cropBottom == 0);
    }
    assert(routeForLens(x17, "Front Normal")->highFpsCropBottom == 768);
    assert(routeForLens(x17, "1x 50MP")->highFpsCropBottom == 0);
    {
        // Padded edges survive a profile round trip, and a value that would break the colour order is refused.
        const auto json = serializeCameraProfile(x17);
        assert(json.find("\"cropEdgesHighFps\"") != std::string::npos);
        const auto again = parseCameraProfile(json);
        assert(again && routeForLens(*again, "1x Normal")->highFpsCropBottom == 512);
        const auto lensJson = [](const char* crop) {
            return std::string(R"({"id":"t","schema":2,"lenses":[{"id":"a","camera":{"id":"0"},
                "streams":{"raw":{"format":"RAW16","width":4000,"height":3000}},"image":{)") + crop + "}}]}";
        };
        std::string error;
        assert(parseCameraProfile(lensJson(R"("cropEdges":{"bottom":512,"right":16})"), &error));
        assert(!parseCameraProfile(lensJson(R"("cropEdges":{"bottom":513})"), &error) &&
               error.find("multiple of") != std::string::npos);
        assert(!parseCameraProfile(lensJson(R"("cropEdgesHighFps":{"top":-2})"), &error) &&
               error.find("invalid cropEdgesHighFps") != std::string::npos);
        assert(!parseCameraProfile(lensJson(R"("cropEdges":{"bottom":2.5})"), &error));
        const auto quad = R"({"id":"t","schema":2,"lenses":[{"id":"q","camera":{"id":"0"},
            "streams":{"raw":{"format":"RAW16","width":4000,"height":3000}},
            "image":{"sensorLayout":{"block":2},"cropEdges":{"bottom":2}}}]})";
        assert(!parseCameraProfile(quad, &error) && error.find("multiple of 4") != std::string::npos);
    }
    // X200 Ultra: the Chinese V2454DA is device-tested; the other variants are listed, and vivo's project code
    // catches unlisted ones.
    m = matchBuiltInProfile(props({{"ro.product.model", "V2454DA"}}));
    assert(m.profileId == "vivo_x200_ultra" && m.rule == "model" && m.verified);
    for (const char* model : {"V2454A", "V2454"}) {
        m = matchBuiltInProfile(props({{"ro.product.model", model}}));
        assert(m.profileId == "vivo_x200_ultra" && m.rule == "model" && !m.verified);
    }
    m = matchBuiltInProfile(props({{"ro.product.model", "V2454X"}, {"ro.vivo.product.model", "PD2454"}}));
    assert(m.profileId == "vivo_x200_ultra" && m.rule == "property:ro.vivo.product.model" && !m.verified);
    const auto x200u = builtInCameraProfile("vivo_x200_ultra");
    // The 200 MP telephoto: 4x4 photo stream reduced to 50 MP Bayer, binned Bayer viewfinder.
    const auto f85 = routeForLens(x200u, "F85");
    assert(f85 && f85->cameraId == "5" && f85->photoStream && f85->photoStream->width == 16320);
    assert(f85->sensorLayoutBlock == 1 && f85->photoSensorLayoutBlock == 4 && f85->photoReduced);
    assert(f85->vendorGate == "vivoFullSize" && !photoOutputDngOnly(*f85));
    // Every X200 Ultra full-size lens takes its photos in a session of their own.
    for (const char* id : {"H14", "Q35", "Q85", "F85"}) {
        const auto lens = routeForLens(x200u, id);
        assert(lens && lens->separatePhotoSession && lens->workarounds.keepTemplateEntries);
        assert(stillStrategyFor(*lens, true) == StillStrategy::SeparateSession);
    }
    assert(!routeForLens(x200u, "35")->separatePhotoSession);
    // The plain UW and front lenses exist next to the full-size ones.
    assert(routeForLens(x200u, "14")->cameraId == "4" && !routeForLens(x200u, "14")->photoStream);
    assert(routeForLens(x200u, "SELF")->cameraId == "1");
    // The 50 MP main and tele hand over 2x2 quads: Detail remosaic with the per-position gain field.
    for (const char* id : {"Q35", "Q85"}) {
        const auto lens = routeForLens(x200u, id);
        assert(lens->photoRemosaic == 3u && lens->photoSensorLayoutBlock == 2 && lens->photoPhaseFit);
        assert(lens->colourOrder && *lens->colourOrder == 3u);
    }
    assert(!routeForLens(x200u, "H35") && !routeForLens(x200u, "H85"));
    {
        bool mode4 = false;
        const auto q35 = routeForLens(x200u, "Q35");
        for (const auto& k : q35->vendorKeys)
            mode4 |= k.tag == "vivo.control.forceSensorMode" && k.scope == CameraKeySetting::Scope::Still &&
                     k.values.size() == 1 && k.values[0] == 4.0;
        assert(mode4);
    }
    {
        // A separate photo session needs a photo stream, and runs on the native API only.
        std::string error;
        const char* noPhoto = R"({"id":"t","schema":2,"lenses":[{"id":"a","camera":{"id":"0"},
            "streams":{"raw":{"format":"RAW16","width":4000,"height":3000}},"session":{"separatePhotoSession":true}}]})";
        assert(!parseCameraProfile(noPhoto, &error) && error.find("separatePhotoSession") != std::string::npos);
        const char* java = R"({"id":"t","schema":2,"lenses":[{"id":"a","camera":{"id":"0"},
            "streams":{"raw":{"format":"RAW16","width":4000,"height":3000},"photo":{"format":"RAW16","width":8000,"height":6000}},
            "session":{"cameraApi":"java","separatePhotoSession":true}}]})";
        assert(!parseCameraProfile(java, &error) && error.find("separatePhotoSession") != std::string::npos);
    }
    // Other phones and missing properties get generic.
    m = matchBuiltInProfile(props({{"ro.product.model", "V2408A"}, {"ro.vivo.product.model", "PD2408"}}));
    assert(m.profileId == "generic" && m.rule == "none" && !m.verified);
    assert(matchBuiltInProfile(props({})).profileId == "generic");

    assert(isBuiltInProfileId("vivo_x300_ultra") && isBuiltInProfileId("vivo_x300_pro") && isBuiltInProfileId("generic"));
    assert(isBuiltInProfileId("vivo_x200_ultra"));
    assert(!isBuiltInProfileId("") && !isBuiltInProfileId("user") && !isBuiltInProfileId("v2562"));

    // Every overlapping model has one explicit default; single legacy profiles need no marker.
    for (const auto& profile : builtInProfiles()) {
        for (const auto& model : profile.match.models) {
            const auto property = props({{"ro.product.model", model}});
            const auto candidates = matchingBuiltInProfiles(property);
            assert(!candidates.empty());
            size_t defaults = 0;
            for (const auto* candidate : candidates) defaults += candidate->isDefault;
            assert(candidates.size() == 1 || defaults == 1);
            const auto selected = matchBuiltInProfile(property);
            assert(selected.profileId != "generic");
            for (const auto* candidate : candidates)
                if (candidate->isDefault) assert(selected.profileId == candidate->profile.id);
        }
    }

    // Rejected built-ins: reserved id, no match rules.
    const std::string lens = R"("lenses":[{"id":"1x","cameraId":"0"}])";
    assert(!parseBuiltInProfile(R"({"id":"generic","match":{"models":["X"]},)" + lens + "}"));
    assert(!parseBuiltInProfile(R"({"id":"x","match":{"models":[]},)" + lens + "}"));
    const auto ok = parseBuiltInProfile(R"({"id":"x","version":3,"match":{"propertyPrefixes":{"a":"b"}},)" + lens + "}");
    const auto variant = parseBuiltInProfile(R"({"id":"variant","default":true,"description":"Requires root","match":{"models":["X"]},)" + lens + "}");
    assert(variant && variant->isDefault && variant->description == "Requires root");
    assert(ok && !ok->isDefault);
    assert(!parseBuiltInProfile(R"({"id":"bad","default":"true","match":{"models":["X"]},)" + lens + "}"));
    assert(ok && ok->version == 3 && ok->name == "x" && ok->match.propertyPrefixes.size() == 1);
}

// The X300 Ultra defaults, as exported from the dev phone's release build:
// L* = RAW10 with dynamic levels, D* = RAW16 DCG readout modes with static
// levels, Z* = ISZ crop modes (10-bit) on the tele camera.
void testProfiles() {
    using namespace rawrcam::camera;
    const auto& dev = builtInCameraProfile("vivo_x300_ultra");
    struct Expected {
        const char* lens;
        const char* camera;
        RawPixelFormat format;
        uint32_t width, height;
        int mode;
        bool isStatic;
        float black, white;
    };
    const Expected table[] = {
        {"L14", "4", RawPixelFormat::Raw10, 4096, 3072, 17, false, 0, 0},
        {"D14", "4", RawPixelFormat::Raw16, 4096, 3072, 23, true, 1024, 8712},
        {"L35", "3", RawPixelFormat::Raw10, 4080, 3064, 31, false, 0, 0},
        {"D35", "3", RawPixelFormat::Raw16, 4080, 3064, 17, true, 1024, 8712},
        {"L85", "5", RawPixelFormat::Raw10, 4080, 3072, 23, false, 0, 0},
        {"D85", "5", RawPixelFormat::Raw16, 4080, 3072, 19, true, 1024, 16383},
        {"Z170", "5", RawPixelFormat::Raw10, 4080, 3072, 31, true, 64, 1023},
        {"Z340", "5", RawPixelFormat::Raw10, 4080, 3072, 6, true, 64, 1023},
    };
    // The binned lenses, then the 50 MP H14 / H35 / H85 and 200 MP F35 / F85 (checked in testProfileJson).
    assert(dev.lenses.size() == std::size(table) + 5);
    assert(dev.lenses[std::size(table)].lensId == "H14" && dev.lenses[std::size(table) + 1].lensId == "H35" &&
           dev.lenses[std::size(table) + 2].lensId == "H85");
    assert(dev.lenses[std::size(table) + 3].lensId == "F35" && dev.lenses[std::size(table) + 4].lensId == "F85");
    for (size_t i = 0; i < std::size(table); ++i) {
        const auto& e = table[i];
        const auto& r = dev.lenses[i];  // Profile order is the capture-screen order.
        assert(r.lensId == e.lens && r.cameraId == e.camera && r.physicalCameraId.empty());
        assert(r.preferredStream.format == e.format);
        assert(r.preferredStream.width == e.width && r.preferredStream.height == e.height);
        assert(r.vendorKeys.size() == 1 && r.vendorKeys[0].tag == "vivo.control.forceSensorMode");
        assert(r.vendorKeys[0].type == CameraKeySetting::Type::Int32 && r.vendorKeys[0].scope == CameraKeySetting::Scope::Session);
        assert(r.vendorKeys[0].values == std::vector<double>{double(e.mode)} && r.vendorKeys[0].enabled);
        assert(r.levels.isStatic == e.isStatic && r.levels.white == e.white);
        for (float b : r.levels.blackRggb) assert(b == e.black);
    }

    const auto& generic = builtInCameraProfile("generic");
    assert(generic.lenses.size() == 1);
    const auto only = routeForLens(generic, "1x");
    assert(only && only->cameraId == "0" && only->vendorKeys.empty() && !only->levels.isStatic);
    assert(only->preferredStream.width == 0 && only->preferredStream.height == 0);
    // Unknown ids fall back to the generic profile.
    assert(builtInCameraProfile("nope").id == "generic");

    // Camera-id override: known id keeps its first tuned route, unknown id gets a negotiated one.
    assert(routeForCameraId(dev, "5").lensId == "L85");
    const auto adHoc = routeForCameraId(dev, "7");
    assert(adHoc.cameraId == "7" && adHoc.vendorKeys.empty() && adHoc.preferredStream.width == 0);
}

void testProfileJson() {
    using namespace rawrcam::camera;
    // Round trip keeps every field of the built-in profiles.
    for (const char* id : {"vivo_x300_ultra", "generic"}) {
        const auto& original = builtInCameraProfile(id);
        const auto json = serializeCameraProfile(original);
        std::string error;
        const auto parsed = parseCameraProfile(json, &error);
        assert(parsed && error.empty());
        assert(serializeCameraProfile(*parsed) == json);
    }

    // A user profile: escaped name, physical camera, RAW10 stream, mixed key scopes.
    const std::string user = R"({"id":"user","lenses":[{"id":"W\"1","cameraId":"2","physicalCameraId":"5",
        "stream":{"format":"RAW10","width":4000,"height":3000},
        "levels":{"static":true,"black":[64],"white":1023},
        "keys":[{"tag":"0x80020000","type":"int64","scope":"request","values":[1,2],"enabled":false},
                {"tag":"com.vendor.mode","type":"byte","scope":"session","values":[3]}],
        "unknown":{"nested":[null,true]}}]})";
    std::string error;
    const auto parsed = parseCameraProfile(user, &error);
    assert(parsed && parsed->lenses.size() == 1);
    const auto& r = parsed->lenses[0];
    assert(r.lensId == "W\"1" && r.cameraId == "2" && r.physicalCameraId == "5");
    assert(r.preferredStream.format == RawPixelFormat::Raw10 && r.preferredStream.width == 4000);
    assert(r.levels.isStatic && r.levels.white == 1023 && r.levels.blackRggb[3] == 64);
    assert(r.vendorKeys.size() == 2 && !r.vendorKeys[0].enabled && r.vendorKeys[0].scope == CameraKeySetting::Scope::Request);
    assert(r.vendorKeys[0].type == CameraKeySetting::Type::Int64 && r.vendorKeys[0].values.size() == 2);
    assert(r.vendorKeys[1].enabled && r.vendorKeys[1].scope == CameraKeySetting::Scope::Session);
    // The escaped name survives a second round trip.
    assert(parseCameraProfile(serializeCameraProfile(*parsed))->lenses[0].lensId == "W\"1");

    const auto trimmed = parseCameraProfile(R"({"lenses":[{"id":"a","cameraId":"0","keys":[{"tag":" \tvendor.mode\n","values":[7]}]}]})");
    assert(trimmed && trimmed->lenses[0].vendorKeys[0].tag == "vendor.mode");
    assert(!parseCameraProfile(R"({"lenses":[{"id":"a","cameraId":"0","keys":[{"tag":"vendor.mode\nInt32\n7","values":[7]}]}]})", &error));
    assert(error == "Key name cannot contain whitespace; enter type and value in their separate fields");

    // A lens camera profile (.dcp) loads from its path; a missing or unusable
    // file keeps the lens (camera colour) and says why.
    {
        const auto path = (std::filesystem::temp_directory_path() / "camera_profile_test.dcp").string();
        std::vector<uint8_t> dcp = {'I', 'I', 0x52, 0x43, 8, 0, 0, 0, 2, 0};
        const auto put16 = [&](uint16_t v) { dcp.insert(dcp.end(), {uint8_t(v), uint8_t(v >> 8)}); };
        const auto put32 = [&](uint32_t v) {
            dcp.insert(dcp.end(), {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)});
        };
        put16(50721), put16(10), put32(9), put32(8 + 2 + 2 * 12 + 4);
        put16(50778), put16(3), put32(1), put16(21), put16(0);
        put32(0);
        for (int i = 0; i < 9; ++i) put32(i % 4 == 0 ? 1 : 0), put32(1);
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(dcp.data()), long(dcp.size()));
        const auto json = R"({"lenses":[{"id":"a","cameraId":"0","dcp":{"path":")" + path +
                          R"("}},{"id":"b","cameraId":"0","dcp":{"path":"/nonexistent/x.dcp"}}]})";
        const auto withDcp = parseCameraProfile(json, &error);
        assert(withDcp && withDcp->lenses.size() == 2);
        const auto& a = withDcp->lenses[0];
        assert(a.dcp && a.dcp->illuminant1 == 21 && a.dcpPath == path && a.dcpError.empty());
        const auto& b = withDcp->lenses[1];
        assert(!b.dcp && !b.dcpError.empty());
        assert(serializeCameraProfile(*withDcp).find(R"("dcp":{"path":")" + path + "\"}") != std::string::npos);
        std::filesystem::remove(path);
    }

    // vivo ultrawide lenses carry the stock app's distortion calibration (OpenCV rational,
    // 4096x3072); the DNG warp fit reproduces it on the binned and the 50 MP frame.
    {
        const auto& x300 = builtInCameraProfile("vivo_x300_ultra");
        for (const char* lensId : {"L14", "D14", "H14"}) {
            const auto r = routeForLens(x300, lensId);
            assert(r && r->distortion && r->distortion->width == 4096 && r->distortion->height == 3072);
            assert(std::abs(r->distortion->k[0] + 0.051307) < 1e-9 && std::abs(r->distortion->k[7] - 0.014256) < 1e-9);
            assert(std::abs(r->distortion->outputScale - 0.975811) < 1e-9);
        }
        for (const char* lensId : {"L35", "D35", "H35", "H85", "F85"}) assert(!routeForLens(x300, lensId)->distortion);
        const auto h14 = routeForLens(x300, "H14");
        const auto& d = *h14->distortion;
        // Fit verified against the stock JPEG (Python reference: kr0 1.0243256, kr1 -0.1207707).
        const auto binned = rawrcam::geometry::fitWarpRectilinear(d, 4096, 3072);
        const auto full = rawrcam::geometry::fitWarpRectilinear(d, 8192, 6144);
        assert(binned && full);
        assert(std::abs(binned->kr[0] - 1.0243256) < 1e-3 && std::abs(binned->kr[1] + 0.1207707) < 5e-3);
        assert(binned->meanErrorPx < 0.2 && binned->maxErrorPx < 3.0);
        for (size_t i = 0; i < 4; ++i) assert(std::abs(full->kr[i] - binned->kr[i]) < 1e-6);
        assert(full->maxErrorPx < 6.0);
        // Rejects another aspect; scaling keeps pixel-index centres consistent.
        assert(!rawrcam::geometry::scaledTo(d, 8160, 6144));
        const auto big = rawrcam::geometry::scaledTo(d, 8192, 6144);
        assert(big && std::abs(big->cx - ((d.cx + 0.5) * 2 - 0.5)) < 1e-9 && std::abs(big->fx - 2 * d.fx) < 1e-9);
        // Viewfinder UV mapping: resolution independent, matches the pixel mapping, inverts.
        for (const auto [u, v] : {std::pair{0.5, 0.5}, std::pair{0.02, 0.03}, std::pair{0.97, 0.6}, std::pair{0.3, 0.99}}) {
            const auto s = rawrcam::geometry::sourceUv(d, u, v);
            const auto p = rawrcam::geometry::sourcePixel(d, u * d.width - 0.5, v * d.height - 0.5);
            assert(std::abs(s[0] - (p[0] + 0.5) / d.width) < 1e-12 && std::abs(s[1] - (p[1] + 0.5) / d.height) < 1e-12);
            const auto s2 = rawrcam::geometry::sourceUv(*big, u, v);
            assert(std::abs(s2[0] - s[0]) < 1e-9 && std::abs(s2[1] - s[1]) < 1e-9);
            const auto back = rawrcam::geometry::correctedUv(d, s[0], s[1]);
            assert(std::abs(back[0] - u) < 1e-7 && std::abs(back[1] - v) < 1e-7);
        }
        // Video undistorts only its 16:9 record crop: the contained scale zooms just enough
        // that every output pixel samples inside the crop.
        {
            const auto binned = *rawrcam::geometry::scaledTo(d, 4096, 3072);
            const double crop = rawrcam::geometry::containedOutputScale(binned, 128, 456, 3840, 2160);
            assert(crop > binned.outputScale && crop < 1.2);
            auto m = binned;
            m.outputScale = crop;
            for (const auto [x, y] : {std::pair{128.0, 456.0}, std::pair{3967.0, 456.0}, std::pair{2048.0, 456.0},
                                      std::pair{128.0, 1536.0}, std::pair{3967.0, 2615.0}}) {
                const auto src = rawrcam::geometry::sourcePixel(m, x, y);
                assert(src[0] >= 128.0 - 1e-6 && src[0] <= 3967.0 + 1e-6 && src[1] >= 456.0 - 1e-6 &&
                       src[1] <= 2615.0 + 1e-6);
            }
            // Cached answer is the same; a slightly smaller scale would leave the crop.
            assert(rawrcam::geometry::containedOutputScale(binned, 128, 456, 3840, 2160) == crop);
            m.outputScale = crop * 0.99;
            const auto top = rawrcam::geometry::sourcePixel(m, 2048.0, 456.0);
            const auto side = rawrcam::geometry::sourcePixel(m, 128.0, 1536.0);
            assert(top[1] < 456.0 || side[0] < 128.0);
        }
        // The source of the output centre is the centre; the round trip keeps the block.
        const auto c = rawrcam::geometry::sourcePixel(d, d.cx, d.cy);
        assert(std::abs(c[0] - d.cx) < 1e-9 && std::abs(c[1] - d.cy) < 1e-9);
        const auto again = parseCameraProfile(serializeCameraProfile(x300));
        const auto h14Again = routeForLens(*again, "H14");
        const auto& d2 = *h14Again->distortion;
        assert(std::abs(d2.fx - d.fx) < 1e-5 && std::abs(d2.k[6] - d.k[6]) < 1e-12 && d2.outputScale == d.outputScale);
        assert(!parseCameraProfile(R"({"lenses":[{"id":"a","cameraId":"0","distortion":{"width":4096,"height":3072,
            "intrinsic":[1,1,0],"coefficients":[0,0,0,0,0,0,0,0]}}]})"));
    }

    // vivo 50 MP lenses (seamless route): binned viewfinder stream, full-size capture stream, still-only keys.
    {
        const auto& x300 = builtInCameraProfile("vivo_x300_ultra");
        for (const auto& [lensId, cameraId, w, h] :
             {std::tuple{"H14", "4", 4096u, 3072u}, std::tuple{"H35", "3", 4080u, 3064u},
              std::tuple{"H85", "5", 4080u, 3072u}}) {
            const auto s = routeForLens(x300, lensId);
            assert(s && s->cameraId == cameraId && !s->highResLive && !s->rawBufferUsage);
            assert(s->preferredStream.width == w && s->preferredStream.height == h);
            assert(s->photoStream && s->photoStream->width == 8192 && s->photoStream->height == 6144);
            assert(s->photoStream->format == RawPixelFormat::Raw16 && s->vendorGate == "vivoFullSize");
            bool stillUiModule = false, decisionUiModule = false, sessionUiModule = false, forced = false;
            for (const auto& k : s->vendorKeys) {
                // No forced sensor mode, not even on stills: forcing it gave soft DNGs; the HAL switches by itself.
                forced |= k.tag == "vivo.control.forceSensorMode";
                if (k.tag != "com.vivo.current_ui_module") continue;
                stillUiModule |= k.scope == CameraKeySetting::Scope::Still;
                // The HAL keeps its last full-size/binned choice (e.g. the stock app's binned one) until a frame
                // with this key, so the H lenses send the same decision frame as F35/F85.
                decisionUiModule |= k.scope == CameraKeySetting::Scope::Decision;
                sessionUiModule |= k.scope != CameraKeySetting::Scope::Still && k.scope != CameraKeySetting::Scope::Decision;
            }
            // ui_module 74 on the session or repeating request silences the RAW viewfinder.
            assert(stillUiModule && decisionUiModule && !sessionUiModule && !forced);
        }
        // vivo 200 MP lenses: the same route with the ultra flag and no forced mode (the HAL switches by itself).
        // Both default to queued submission (the reader retry drains stranded images).
        for (const auto& [lensId, cameraId, h, sequential] :
             {std::tuple{"F35", "3", 12256u, false}, std::tuple{"F85", "5", 12288u, false}}) {
            const auto s = routeForLens(x300, lensId);
            assert(s && s->cameraId == cameraId && s->vendorGate == "vivoFullSize" && s->mergeFrameLimit == 3 &&
                   s->mergeFramesOneByOne == sequential);
            assert(s->photoStream && s->photoStream->width == 16320 && s->photoStream->height == h);
            bool ultra = false, aiHighRes = false, forced = false, decisionUiModule = false;
            for (const auto& k : s->vendorKeys) {
                ultra |= k.tag == "vivo.control.ultra_highresolution" && k.values == std::vector<double>{1.0};
                aiHighRes |= k.tag == "vivo.control.ai_highresolution";
                forced |= k.tag == "vivo.control.forceSensorMode";
                // The HAL keeps its last full-size/binned choice until a frame with this key.
                decisionUiModule |= k.tag == "com.vivo.current_ui_module" &&
                                    k.scope == CameraKeySetting::Scope::Decision && k.values == std::vector<double>{74.0};
            }
            assert(ultra && !aiHighRes && !forced && decisionUiModule);
        }
        const auto still = parseCameraProfile(R"({"lenses":[{"id":"a","cameraId":"0",
            "captureStream":{"format":"RAW16","width":8,"height":6},"captureBurst":2,
            "captureBurstSequential":true,"keys":[{"tag":"vendor.still","scope":"still","values":[1]},
            {"tag":"vendor.decision","scope":"decision","values":[2]}]}]})");
        assert(still && still->lenses[0].photoStream && still->lenses[0].photoStream->height == 6);
        assert(still->lenses[0].mergeFrameLimit == 2 && still->lenses[0].mergeFramesOneByOne);
        // Block CFA layout and colour order override.
        const auto cfa = parseCameraProfile(R"({"lenses":[{"id":"q","cameraId":"5","cfa":{"block":4,"order":"GRBG","live":"fast","photo":"standard"}},
            {"id":"o","cameraId":"0","cfa":{"order":"BGGR"}}]})");
        assert(cfa && cfa->lenses[0].sensorLayoutBlock == 4 && cfa->lenses[0].colourOrder == 1u);
        assert(cfa->lenses[0].liveRemosaic == 0u && cfa->lenses[0].photoRemosaic == 3u);  // "standard" reads as Detail
        assert(cfa->lenses[1].sensorLayoutBlock == 1 && cfa->lenses[1].colourOrder == 3u);
        assert(cfa->lenses[1].liveRemosaic == 1u && cfa->lenses[1].photoRemosaic == 3u);  // defaults
        assert(serializeCameraProfile(*parseCameraProfile(serializeCameraProfile(*cfa))) == serializeCameraProfile(*cfa));
        // Detail remosaic (live GPU and single-photo CPU) round-trips.
        const auto detail = parseCameraProfile(
            R"({"lenses":[{"id":"d","cameraId":"5","cfa":{"block":2,"live":"detail","photo":"detail"}}]})");
        assert(detail && detail->lenses[0].liveRemosaic == 3u && detail->lenses[0].photoRemosaic == 3u);
        assert(serializeCameraProfile(*parseCameraProfile(serializeCameraProfile(*detail))) ==
               serializeCameraProfile(*detail));
        // Detail+ (Detail and the thin-feature stage) round-trips.
        const auto detailPlus =
            parseCameraProfile(R"({"lenses":[{"id":"d","cameraId":"5","cfa":{"block":2,"photo":"detail+"}}]})");
        assert(detailPlus && detailPlus->lenses[0].photoRemosaic == 4u);
        assert(serializeCameraProfile(*parseCameraProfile(serializeCameraProfile(*detailPlus))) ==
               serializeCameraProfile(*detailPlus));
        assert(!parseCameraProfile(R"({"lenses":[{"id":"a","cameraId":"0","cfa":{"block":3}}]})"));
        assert(!parseCameraProfile(R"({"lenses":[{"id":"a","cameraId":"0","cfa":{"order":"RGBG"}}]})"));
        // Reduced photo output: 4x4 photo layout only; round-trips through the serializer.
        const auto reduced = parseCameraProfile(R"({"lenses":[{"id":"r","cameraId":"2","cfa":{"photoBlock":4,"photoOutput":"reduced","photoPhaseFit":true}},
            {"id":"f","cameraId":"3","cfa":{"photoBlock":4}}]})");
        assert(reduced && reduced->lenses[0].photoReduced && reduced->lenses[0].photoPhaseFit);
        assert(!reduced->lenses[1].photoReduced && !reduced->lenses[1].photoPhaseFit);
        assert(serializeCameraProfile(*parseCameraProfile(serializeCameraProfile(*reduced))) == serializeCameraProfile(*reduced));
        assert(!parseCameraProfile(R"({"lenses":[{"id":"a","cameraId":"0","cfa":{"photoBlock":2,"photoOutput":"reduced"}}]})"));
        assert(!parseCameraProfile(R"({"lenses":[{"id":"a","cameraId":"0","cfa":{"photoBlock":4,"photoOutput":"half"}}]})"));
        // Bayer photo streams reduce through the natural bin, at 50 or 25 MP; the 4x4 phase fit is dropped there.
        const auto bayer = parseCameraProfile(R"({"lenses":[{"id":"b","cameraId":"5","cfa":{"photoOutput":"reduced"}},
            {"id":"c","cameraId":"5","cfa":{"photoOutput":"reduced25","photoPhaseFit":true}},
            {"id":"h","cameraId":"2","cfa":{"photoBlock":4,"photoOutput":"reduced25"}}]})");
        assert(bayer && bayer->lenses[0].photoReduced && !bayer->lenses[0].photoReduced25);
        assert(bayer->lenses[1].photoReduced && bayer->lenses[1].photoReduced25 && !bayer->lenses[1].photoPhaseFit);
        assert(bayer->lenses[2].photoReduced && bayer->lenses[2].photoReduced25);
        assert(serializeCameraProfile(*parseCameraProfile(serializeCameraProfile(*bayer))) == serializeCameraProfile(*bayer));
        // A single quad stream (1x ISZ) keeps the per-position correction for the stills remosaiced from it.
        const auto isz = parseCameraProfile(R"({"lenses":[{"id":"i","cameraId":"2","cfa":{"block":2,"photoPhaseFit":true}}]})");
        assert(isz && isz->lenses[0].photoPhaseFit);
        assert(serializeCameraProfile(*parseCameraProfile(serializeCameraProfile(*isz))) == serializeCameraProfile(*isz));
        assert(serializeCameraProfile(*bayer).find("\"photoOutput\":\"reduced25\"") != std::string::npos);
        assert(still->lenses[0].vendorKeys[0].scope == CameraKeySetting::Scope::Still);
        assert(still->lenses[0].vendorKeys[1].scope == CameraKeySetting::Scope::Decision);
        assert(serializeCameraProfile(*still).find("\"scope\":\"decision\"") != std::string::npos);
        assert(serializeCameraProfile(*parseCameraProfile(serializeCameraProfile(*still))) ==
               serializeCameraProfile(*still));
        assert(!parseCameraProfile(R"({"lenses":[{"id":"a","cameraId":"0","captureStream":{"width":0}}]})"));
        // Binned lenses keep the ladder's reader usage and no gate.
        const auto l35 = routeForLens(x300, "L35");
        assert(l35 && !l35->highResLive && !l35->rawBufferUsage && l35->vendorGate.empty());

        const auto custom = parseCameraProfile(R"({"lenses":[{"id":"X","cameraId":"5",
            "stream":{"format":"RAW16","width":8160,"height":6144,"unlisted":true},
            "readerUsage":"none","vendorGate":"vivoFullSize"}]})", &error);
        assert(custom && custom->lenses[0].highResLive && custom->lenses[0].rawBufferUsage == 0u);
        const auto again = parseCameraProfile(serializeCameraProfile(*custom));
        assert(again && again->lenses[0].rawBufferUsage == 0u && again->lenses[0].vendorGate == "vivoFullSize");
        assert(!parseCameraProfile(R"({"lenses":[{"id":"X","cameraId":"5","readerUsage":"cpu"}]})", &error));
        assert(error == "unknown raw buffer usage cpu for lens X");
    }

    // Rejected: malformed JSON, no lenses, duplicate ids, unknown key type, static levels without white.
    assert(!parseCameraProfile("{\"lenses\":[", &error) && !error.empty());
    assert(!parseCameraProfile(R"({"lenses":[]})"));
    assert(!parseCameraProfile(R"({"lenses":[{"id":"a","cameraId":"0"},{"id":"a","cameraId":"1"}]})"));
    assert(!parseCameraProfile(R"({"lenses":[{"id":"a","cameraId":"0","keys":[{"tag":"x","type":"half"}]}]})"));
    assert(!parseCameraProfile(R"({"lenses":[{"id":"a","cameraId":"0","levels":{"static":true,"black":[1]}}]})"));
}

void testOppoPhotoStreams() {
    using namespace rawrcam::camera;
    const auto oppo = builtInCameraProfile("oppo_x9u_50mp_native_raw");
    const auto roundTrip = parseCameraProfile(serializeCameraProfile(oppo));
    assert(roundTrip && roundTrip->lenses.size() == 11);
    // In-sensor crops: Quad RAW on the native API, sensor mode on every request, never a companion
    // (the HAL errors the device with one).
    for (const auto& [name, camera, mode] :
         {std::tuple{"2x", "2", 15}, std::tuple{"6x", "4", 45}, std::tuple{"20x", "5", 9}}) {
        const auto lens = routeForLens(*roundTrip, name);
        assert(lens && lens->cameraId == camera && lens->disableCompanion && !lens->photoStream);
        assert(lens->sensorLayoutBlock == 2 && lens->liveRemosaic == 1 && lens->photoRemosaic == 3);  // Standard / Detail
        assert(lens->vendorKeys.size() == 1);
        assert(lens->vendorKeys[0].tag == "com.oplus.engineercamera.agingtest.mode.select");
        assert(keyAppliesIn(lens->vendorKeys[0].scope, CameraKeySetting::Scope::Request));
        assert(lens->vendorKeys[0].values == std::vector<double>{double(mode)});
    }
    for (const auto& [name, camera, mode, width, height, block] : {
             std::tuple{"H0.6", "3", 5, 8192u, 6144u, 2u},
             std::tuple{"H1x", "2", 13, 8160u, 6128u, 2u},
             std::tuple{"H3x", "4", 8, 8192u, 6144u, 2u},
             std::tuple{"H10x", "5", 25, 8192u, 6144u, 2u}}) {
        const auto lens = routeForLens(*roundTrip, name);
        assert(lens && lens->cameraId == camera && lens->photoStream);
        assert(lens->photoStream->width == width && lens->photoStream->height == height);
        assert(lens->sensorLayoutBlock == 1 && lens->photoSensorLayoutBlock == block);
        assert(!lens->photoIncludePreview && lens->photoBufferCount == 2 && lens->photoBufferUsage == 3);
        assert(lens->vendorGate.empty() && lens->vendorKeys.size() == 3);
        size_t stillKeys = 0, sessionKeys = 0;
        for (const auto& key : lens->vendorKeys) {
            assert(!keyAppliesIn(key.scope, CameraKeySetting::Scope::Request));
            if (key.tag == "com.oplus.engineercamera.agingtest.mode.select") {
                ++stillKeys;
                assert(key.scope == CameraKeySetting::Scope::Still && key.values == std::vector<double>{double(mode)});
            } else {
                ++sessionKeys;
                assert(key.scope == CameraKeySetting::Scope::Session);
            }
        }
        assert(stillKeys == 1 && sessionKeys == 2);
    }
    // Root-only 200 MP modes must not ship in the default profile.
    assert(!routeForLens(*roundTrip, "1xF"));
    assert(!routeForLens(*roundTrip, "3xF"));
    for (const auto& lens : roundTrip->lenses) assert(!lens.stopViewfinderForPhotos);
    const auto remosaiced = parseCameraProfile(serializeCameraProfile(builtInCameraProfile("oppo_x9u_50mp_remosaiced")));
    assert(remosaiced && remosaiced->lenses.size() == 7);
    assert(!routeForLens(*remosaiced, "H3x"));
    for (const auto& [name, mode] : {std::pair{"H0.6", 0}, {"H1x", 5}, {"H10x", 0}}) {
        const auto lens = routeForLens(*remosaiced, name);
        assert(lens && lens->photoStream && lens->sensorLayoutBlock == 1 && lens->photoSensorLayoutBlock == 1);
        size_t modeKeys = 0;
        for (const auto& key : lens->vendorKeys) {
            if (key.tag != "com.oplus.engineercamera.agingtest.mode.select") continue;
            ++modeKeys;
            assert(key.scope == CameraKeySetting::Scope::Still && key.values == std::vector<double>{double(mode)});
        }
        assert(modeKeys == 1);
    }
    const auto full = parseCameraProfile(serializeCameraProfile(builtInCameraProfile("oppo_x9u_200mp")));
    assert(full && full->lenses.size() == 6);
    for (const auto& [name, width, height] : {std::tuple{"1xF", 16320u, 12256u}, {"3xF", 16384u, 12288u}}) {
        const auto lens = routeForLens(*full, name);
        assert(lens && lens->photoStream && lens->photoStream->width == width && lens->photoStream->height == height);
        assert(lens->sensorLayoutBlock == 1 && lens->photoSensorLayoutBlock == 4);
        assert(!lens->photoIncludePreview && lens->photoBufferCount == 2 && lens->photoBufferUsage == 3);
        assert(lens->vendorKeys.size() == 2);
        for (const auto& key : lens->vendorKeys) assert(key.scope == CameraKeySetting::Scope::Session);
    }
    for (const auto& lens : full->lenses) assert(lens.lensId.front() != 'H');
    for (const char* name : {"0.6x", "1x", "3x", "10x"}) {
        const auto standard = routeForLens(oppo, name);
        assert(standard);
        assert(serializeCameraProfile({"", {*standard}}) == serializeCameraProfile({"", {*routeForLens(*full, name)}}));
        assert(serializeCameraProfile({"", {*standard}}) == serializeCameraProfile({"", {*routeForLens(*remosaiced, name)}}));
    }
    for (const char* model : {"CPH2841", "PMA110", "PMA120"}) {
        const auto property = props({{"ro.product.model", model}});
        assert(matchingBuiltInProfiles(property).size() == 3);
        assert(matchBuiltInProfile(property).profileId == "oppo_x9u_50mp_native_raw");
    }
    const auto vivo = routeForLens(builtInCameraProfile("vivo_x300_ultra"), "H85");
    assert(vivo && vivo->photoIncludePreview && vivo->photoBufferCount == 0 && vivo->photoSensorLayoutBlock == 1);
    assert(!parseCameraProfile(R"({"schema":2,"lenses":[{"id":"bad","camera":{"id":"5"},"image":{"sensorLayout":{"photoBlock":3}}}]})"));
}

}  // namespace

int main() {
    // Wire values and EXIF composition agree for every rotation and reflection.
    constexpr uint16_t expected[4][8] = {
        {1, 2, 3, 4, 5, 6, 7, 8},
        {2, 1, 4, 3, 8, 7, 6, 5},
        {4, 3, 2, 1, 6, 5, 8, 7},
        {3, 4, 1, 2, 7, 8, 5, 6}};
    const char* names[] = {"none", "horizontal", "vertical", "both"};
    for (uint32_t mirror = 0; mirror < 4; ++mirror) {
        const std::string json = std::string(R"({"lenses":[{"id":"a","cameraId":"0","mirror":")") + names[mirror] + R"("}]})";
        const auto profile = rawrcam::camera::parseCameraProfile(json);
        assert(profile && profile->lenses.front().mirror == mirror);
        const auto again = rawrcam::camera::parseCameraProfile(rawrcam::camera::serializeCameraProfile(*profile));
        assert(again && again->lenses.front().mirror == mirror);
        for (uint16_t orientation = 1; orientation <= 8; ++orientation)
            assert(rawrcam::geometry::mirroredOrientation(orientation, mirror) == expected[mirror][orientation - 1]);
    }
    assert(!rawrcam::camera::parseCameraProfile(R"({"lenses":[{"id":"a","cameraId":"0","mirror":"invalid"}]})"));
    // Output capability follows processing resolution, not just capture size.
    {
        const auto p = rawrcam::camera::parseCameraProfile(R"({"lenses":[{"id":"r","cameraId":"2","captureStream":{"format":"RAW16","width":16320,"height":12288},"cfa":{"photoBlock":4,"photoOutput":"reduced"}}]})");
        assert(p);
        auto route = p->lenses.front();
        assert(!rawrcam::camera::photoOutputDngOnly(route));
        route.photoReduced = false;
        assert(rawrcam::camera::photoOutputDngOnly(route));
        route.photoReduced = true;
        route.photoSensorLayoutBlock = 2;
        assert(rawrcam::camera::photoOutputDngOnly(route));
        route.photoSensorLayoutBlock = 1;  // Bayer natural bin
        assert(!rawrcam::camera::photoOutputDngOnly(route));
        route.photoSensorLayoutBlock = 2;
        route.photoStream->width = 8160;
        route.photoStream->height = 6144;
        assert(!rawrcam::camera::photoOutputDngOnly(route));
        route.photoStream.reset();
        assert(!rawrcam::camera::photoOutputDngOnly(route));
    }
    testGeometryGate();
    testNegotiation();
    testOppoPhotoStreams();
    testEmbeddedProfiles();
    testProfileMatching();
    testProfiles();
    testProfileJson();
    std::cout << "camera_profile_test passed\n";
    return 0;
}
