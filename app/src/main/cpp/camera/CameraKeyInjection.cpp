#include "camera/CameraKeyInjection.h"

#include <camera/NdkCameraMetadataTags.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <vector>

#include "camera/CameraKeyAttempts.h"
#include "camera/CameraKeyResult.h"
#include "camera/CameraKeySubmission.h"
#include "camera/CameraMetadataTags.h"

namespace rawrcam::camera {
namespace {

std::optional<uint32_t> resolveTag(const ACameraMetadata* characteristics, const char* cameraId, const std::string& tag, std::string* error) {
    if (!tag.empty() && tag[0] >= '0' && tag[0] <= '9') {
        char* end = nullptr;
        const unsigned long value = std::strtoul(tag.c_str(), &end, 0);
        if (end && *end == '\0') return static_cast<uint32_t>(value);
        if (error) *error = "invalid_numeric_tag";
        return std::nullopt;
    }
    return resolveMetadataTagByNameCompat(characteristics, cameraId, tag.c_str(), error);
}

using KeyType = CameraKeySetting::Type;

RequestStatus setEntryAs(CameraRequest* request, uint32_t tag, KeyType type, const std::vector<double>& values) {
    const auto n = static_cast<uint32_t>(values.size());
    switch (type) {
        case KeyType::Byte: {
            std::vector<uint8_t> v(values.begin(), values.end());
            return request->setU8(tag, n, v.data());
        }
        case KeyType::Int32: {
            std::vector<int32_t> v(values.begin(), values.end());
            return request->setI32(tag, n, v.data());
        }
        case KeyType::Int64: {
            std::vector<int64_t> v(values.begin(), values.end());
            return request->setI64(tag, n, v.data());
        }
        case KeyType::Float: {
            std::vector<float> v(values.begin(), values.end());
            return request->setFloat(tag, n, v.data());
        }
        case KeyType::Double:
            return request->setDouble(tag, n, values.data());
    }
    return kRequestInvalidParameter;
}

const char* keyTypeName(KeyType t) {
    switch (t) {
        case KeyType::Byte: return "byte";
        case KeyType::Int32: return "int32";
        case KeyType::Int64: return "int64";
        case KeyType::Float: return "float";
        case KeyType::Double: return "double";
    }
    return "?";
}

bool representable(KeyType t, const std::vector<double>& values) {
    for (const double v : values) {
        if (t == KeyType::Float || t == KeyType::Double) continue;
        if (v != std::floor(v)) return false;
        if (t == KeyType::Byte && (v < 0 || v > 255)) return false;
        if (t == KeyType::Int32 && (v < INT32_MIN || v > INT32_MAX)) return false;
    }
    return true;
}

// Vendor tags have one HAL-defined type and the metadata layer rejects any
// other ("Mismatched tag type"). Profiles are written by hand and default to
// int32, so a key the HAL declares as byte (OPLUS engineercamera tags, ...)
// fails for no visible reason. Try the declared type first, then the others
// that can hold the values, and remember what the HAL accepted per tag.
RequestStatus setEntry(CameraRequest* request, uint32_t tag, const CameraKeySetting& key, KeyType* usedType,
                         std::vector<KeyAttempt>* attempts) {
    static std::mutex mutex;
    static std::unordered_map<uint32_t, KeyType> accepted;
    std::vector<KeyType> order;
    const auto push = [&](KeyType t) {
        if (std::find(order.begin(), order.end(), t) == order.end()) order.push_back(t);
    };
    std::optional<KeyType> cached;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (const auto it = accepted.find(tag); it != accepted.end()) cached = it->second;
    }
    if (cached) push(*cached);
    push(key.type);
    for (const KeyType t : {KeyType::Byte, KeyType::Int32, KeyType::Int64, KeyType::Float, KeyType::Double}) push(t);

    RequestStatus first = ACAMERA_OK;
    for (const KeyType t : order) {
        if (!representable(t, key.values)) continue;
        const RequestStatus status = setEntryAs(request, tag, t, key.values);
        if (attempts) attempts->push_back({keyTypeName(t), int(status), cached && *cached == t && attempts->empty()});
        if (status == ACAMERA_OK) {
            *usedType = t;
            std::lock_guard<std::mutex> lock(mutex);
            accepted[tag] = t;
            return status;
        }
        if (first == ACAMERA_OK) first = status;
    }
    return first == ACAMERA_OK ? kRequestInvalidParameter : first;
}

}  // namespace

CameraKeyInjectionResult applyCameraKeySettings(CameraRequest* request, const ACameraMetadata* characteristics,
                                                const std::vector<CameraKeySetting>& keys, const char* cameraId,
                                                CameraKeySetting::Scope scope, const char* origin,
                                                const std::function<void(const std::string&)>& diag) {
    CameraKeyInjectionResult result;
    const bool session = scope == CameraKeySetting::Scope::Session;
    for (const auto& key : keys) {
        if (!key.enabled || !keyAppliesIn(key.scope, scope)) continue;
        std::string error;
        const auto tag = resolveTag(characteristics, cameraId, key.tag, &error);
        KeyType usedType = key.type;
        std::vector<KeyAttempt> attempts;
        const auto submission = submitCameraKey(
            tag.has_value(), !key.values.empty(),
            session && tag && !containsI32Tag(characteristics, ACAMERA_REQUEST_AVAILABLE_SESSION_KEYS, *tag),
            error, [&] {
                if (!key.tag.empty() && !(key.tag[0] >= '0' && key.tag[0] <= '9')) request->noteTagName(*tag, key.tag);
                return setEntry(request, *tag, key, &usedType, &attempts);
            });
        const auto& skip = submission.failure;
        std::ostringstream line;
        line << "CAMERA_KEY_INJECTION scope="
             << (session                                       ? "session"
                 : scope == CameraKeySetting::Scope::Request  ? "request"
                 : scope == CameraKeySetting::Scope::Decision ? "decision"
                                                              : "still")
             << " origin=" << origin
             << " tag=" << key.tag;
        if (tag) {
            line << " id=0x" << std::hex << *tag << std::dec;
            // Where the HAL lists the tag. A session-only value reaches a HAL that reads it per request
            // only if the tag is also a request key; the log makes that visible instead of guessable.
            line << " advertised=";
            bool any = false;
            for (const auto& [name, list] : {std::pair{"session", uint32_t(ACAMERA_REQUEST_AVAILABLE_SESSION_KEYS)},
                                             std::pair{"request", uint32_t(ACAMERA_REQUEST_AVAILABLE_REQUEST_KEYS)},
                                             std::pair{"result", uint32_t(ACAMERA_REQUEST_AVAILABLE_RESULT_KEYS)}}) {
                if (!containsI32Tag(characteristics, list, *tag)) continue;
                line << (any ? "," : "") << name;
                any = true;
            }
            if (!any) line << "none";
        }
        line << " values=";
        for (size_t i = 0; i < key.values.size(); ++i) line << (i ? "," : "") << key.values[i];
        if (skip.empty()) {
            ++result.applied;
            line << " applied=true";
            if (submission.warnUnlistedSession)
                line << " warning=framework_may_drop_unadvertised_session_key";
            if (usedType != key.type)
                line << " type=" << keyTypeName(usedType) << " declared=" << keyTypeName(key.type);
        } else {
            result.failures.push_back(key.tag + ":" + skip);
            line << " applied=false reason=" << skip;
        }
        line << " attempts=" << describeKeyAttempts(attempts);
        diag(line.str());
    }
    return result;
}

int clearCameraKeySettings(CameraRequest* request, const ACameraMetadata* characteristics,
                           const std::vector<CameraKeySetting>& keys, const std::vector<CameraKeySetting>& keep,
                           const char* cameraId, CameraKeySetting::Scope scope) {
    if (!request) return 0;
    int cleared = 0;
    for (const auto& key : keys) {
        if (!key.enabled || !keyAppliesIn(key.scope, scope)) continue;
        const bool kept = std::any_of(keep.begin(), keep.end(), [&](const CameraKeySetting& k) {
            return k.enabled && k.tag == key.tag && keyAppliesIn(k.scope, scope);
        });
        if (kept) continue;
        const auto tag = resolveTag(characteristics, cameraId, key.tag, nullptr);
        if (!tag) continue;
        RequestEntry entry{};
        if (request->get(*tag, &entry) != kRequestOk) continue;
        if (request->set(*tag, entry.type, 0, nullptr) == kRequestOk) ++cleared;
    }
    return cleared;
}

void logCarriedKeys(const CameraRequest* sessionParameters, const CameraRequest* repeating,
                    const ACameraMetadata* characteristics, const std::vector<CameraKeySetting>& keys,
                    const char* cameraId, const std::function<void(const std::string&)>& diag) {
    const auto carries = [](const CameraRequest* request, uint32_t tag) {
        RequestEntry e{};
        return request && request->get(tag, &e) == ACAMERA_OK;
    };
    for (const auto& key : keys) {
        if (!key.enabled) continue;
        std::string error;
        const auto tag = resolveTag(characteristics, cameraId, key.tag, &error);
        if (!tag) continue;
        diag("CAMERA_KEY_CARRIED tag=" + key.tag + " session=" + (carries(sessionParameters, *tag) ? "yes" : "no") +
             " repeating=" + (carries(repeating, *tag) ? "yes" : "no"));
    }
}

void logKeyResults(const ACameraMetadata* result, const ACameraMetadata* characteristics,
                   const std::vector<CameraKeySetting>& keys, const char* cameraId, const std::string& lensId,
                   const std::function<void(const std::string&)>& diag) {
    if (!result) return;
    const auto joined = [](const std::vector<double>& values) {
        std::ostringstream out;
        for (size_t i = 0; i < values.size(); ++i) out << (i ? "," : "") << values[i];
        return out.str();
    };
    for (const auto& key : keys) {
        // Still and decision keys never ride the repeating request this result answers.
        if (!key.enabled || key.values.empty() || key.scope == CameraKeySetting::Scope::Still ||
            key.scope == CameraKeySetting::Scope::Decision)
            continue;
        std::string error;
        const auto tag = resolveTag(characteristics, cameraId, key.tag, &error);
        if (!tag) continue;
        std::optional<std::vector<double>> got;
        ACameraMetadata_const_entry e{};
        if (ACameraMetadata_getConstEntry(result, *tag, &e) == ACAMERA_OK && e.count > 0) {
            got.emplace();
            for (uint32_t i = 0; i < e.count; ++i) {
                switch (e.type) {
                    case ACAMERA_TYPE_BYTE: got->push_back(e.data.u8[i]); break;
                    case ACAMERA_TYPE_INT32: got->push_back(e.data.i32[i]); break;
                    case ACAMERA_TYPE_INT64: got->push_back(double(e.data.i64[i])); break;
                    case ACAMERA_TYPE_FLOAT: got->push_back(e.data.f[i]); break;
                    case ACAMERA_TYPE_DOUBLE: got->push_back(e.data.d[i]); break;
                    default: break;
                }
            }
        }
        diag("CAMERA_KEY_RESULT lens=" + lensId + " tag=" + key.tag + " sent=" + joined(key.values) +
             " result=" + (got ? joined(*got) : std::string("missing")) + " verdict=" + keyResultVerdict(key.values, got) +
             " listedAsResult=" +
             (containsI32Tag(characteristics, ACAMERA_REQUEST_AVAILABLE_RESULT_KEYS, *tag) ? "yes" : "no"));
    }
}

namespace {
const char* entryTypeName(RequestType type) {
    switch (type) {
        case RequestType::Byte: return "byte";
        case RequestType::Int32: return "int32";
        case RequestType::Float: return "float";
        case RequestType::Int64: return "int64";
        case RequestType::Double: return "double";
        case RequestType::Rational: return "rational";
        default: return "?";
    }
}
}  // namespace

void dumpCaptureRequest(const CameraRequest* request, const char* kind,
                        const std::function<void(const std::string&)>& diag) {
    if (!request) return;
    int32_t count = 0;
    const uint32_t* tags = nullptr;
    if (request->tags(&count, &tags) != ACAMERA_OK || !tags) return;
    std::vector<uint32_t> sorted(tags, tags + count);
    std::sort(sorted.begin(), sorted.end());
    for (const uint32_t tag : sorted) {
        RequestEntry e{};
        if (request->get(tag, &e) != ACAMERA_OK) continue;
        std::ostringstream line;
        line << "CAMERA_REQUEST_DUMP kind=" << kind << " tag=0x" << std::hex << tag << std::dec
             << " type=" << int(e.type) << " count=" << e.count << " values=";
        const uint32_t shown = std::min<uint32_t>(e.count, 16);
        for (uint32_t i = 0; i < shown; ++i) {
            if (i) line << ',';
            switch (e.type) {
                case RequestType::Byte: line << int(e.data.u8[i]); break;
                case RequestType::Int32: line << e.data.i32[i]; break;
                case RequestType::Int64: line << e.data.i64[i]; break;
                case RequestType::Float: line << e.data.f[i]; break;
                case RequestType::Double: line << e.data.d[i]; break;
                case RequestType::Rational: line << e.data.r[i].numerator << '/' << e.data.r[i].denominator; break;
            }
        }
        if (e.count > shown) line << ",...";
        line << " typeName=" << entryTypeName(e.type);
        diag(line.str());
    }
}

}  // namespace rawrcam::camera
