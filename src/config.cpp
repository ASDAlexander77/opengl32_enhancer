// See config.h. Reads opengl32_enhancer.ini (INI-style key=value lines, ';'/'#' comments,
// inline ';' comments) next to this DLL.
//
// The `effect` key is an ordered, comma-separated list of stage names - membership decides
// what runs and position decides when. The older `enableXxx=true/false` booleans are still
// honored for config files written before that (see ApplyEnableOverrides below), but they
// can only say whether a stage runs, not where in the chain it lands.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "config.h"

// Same no-<windows.h> discipline as the rest of this DLL - see wrapper.cpp's header
// comment / generators/gen_wrapper_cpp.py: <windows.h> declares dllimport wgl*/gl* names
// that collide with wrapper.cpp's dllexport definitions of the same names.
typedef unsigned long DWORD;
typedef int BOOL;
typedef void* HMODULE;

extern "C" {
    __declspec(dllimport) BOOL __stdcall GetModuleHandleExA(DWORD dwFlags, const char* lpModuleName, HMODULE* phModule);
    __declspec(dllimport) DWORD __stdcall GetModuleFileNameA(HMODULE hModule, char* lpFilename, DWORD nSize);
}

namespace {

const DWORD GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS = 0x00000004;
const DWORD GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT = 0x00000002;

// Any function defined in this module works as the address anchor for
// GetModuleHandleExA(..._FROM_ADDRESS, ...) below - it identifies "the module this code
// is running as", which is this DLL when linked into the proxy, or the test .exe itself
// when linked into config_test.
void AddressAnchor() {}

bool GetIniPathNextToThisModule(char* outPath, size_t outPathSize) {
    HMODULE hModule = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<const char*>(&AddressAnchor), &hModule)) {
        return false;
    }
    char modulePath[512];
    DWORD len = GetModuleFileNameA(hModule, modulePath, sizeof(modulePath));
    if (len == 0 || len >= sizeof(modulePath)) {
        return false;
    }
    char* lastSlash = nullptr;
    for (char* p = modulePath; *p; ++p) {
        if (*p == '\\' || *p == '/') {
            lastSlash = p;
        }
    }
    if (lastSlash == nullptr) {
        return false;
    }
    *(lastSlash + 1) = '\0';
    return snprintf(outPath, outPathSize, "%sopengl32_enhancer.ini", modulePath) > 0;
}

void Trim(char* s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
    size_t start = 0;
    while (s[start] == ' ' || s[start] == '\t') {
        ++start;
    }
    if (start > 0) {
        memmove(s, s + start, strlen(s + start) + 1);
    }
}

char LowerChar(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

// Stage names in the ini are matched case-insensitively so `effect=AcesToneMap` and
// `effect=acestonemap` both work - the canonical spelling (EffectNameFor) is the readable
// mixed-case-free lowercase form, but nobody should have to remember that.
bool EqualsIgnoreCase(const char* a, const char* b) {
    while (*a != '\0' && *b != '\0') {
        if (LowerChar(*a) != LowerChar(*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

struct StageName {
    EffectKind kind;
    const char* name;
};

// The canonical name for each stage, in EffectKind order. EffectNameFor() indexes this
// directly, so it must stay in sync with the enum.
const StageName kStageNames[] = {
    {EffectKind::None,                "none"},
    {EffectKind::Invert,              "invert"},
    {EffectKind::Bilinear,            "bilinear"},
    {EffectKind::NVScaler,            "nvscaler"},
    {EffectKind::AcesToneMap,         "acestonemap"},
    {EffectKind::Bloom,               "bloom"},
    {EffectKind::Sharpen,             "sharpen"},
    {EffectKind::LutGrading,          "lutgrading"},
    {EffectKind::Vignette,            "vignette"},
    {EffectKind::ChromaticAberration, "chromaticaberration"},
    {EffectKind::Taa,                 "taa"},
    {EffectKind::Dither,              "dither"},
    {EffectKind::Smaa,                "smaa"},
    {EffectKind::Fsr,                 "fsr"},
    {EffectKind::Cas,                 "cas"},
    {EffectKind::Nr,                  "nr"},
    {EffectKind::LocalContrast,       "localcontrast"},
    {EffectKind::DepthVignette,       "depthvignette"},
    {EffectKind::Ssao,                "ssao"},
    {EffectKind::Dof,                 "dof"},
    {EffectKind::Fog,                 "fog"},
    {EffectKind::LightShafts,         "lightshafts"},
    {EffectKind::Ssr,                 "ssr"},
    {EffectKind::MotionBlur,          "motionblur"},
    {EffectKind::Gamma,               "gamma"},
    {EffectKind::Dlss5,               "dlss5"},
    {EffectKind::Dlaa,                "dlaa"},
};
const int kStageNameCount = (int)(sizeof(kStageNames) / sizeof(kStageNames[0]));

// Names that older config files used for stages that have since been renamed. Accepted on
// input, but never written back out by EffectNameFor().
const StageName kStageAliases[] = {
    {EffectKind::AcesToneMap, "hdrlook"},    // was a primary effect named "hdrlook"
    {EffectKind::Sharpen,     "nvsharpen"},  // was a primary effect named "nvsharpen"
};
const int kStageAliasCount = (int)(sizeof(kStageAliases) / sizeof(kStageAliases[0]));

bool ParseStageName(const char* value, EffectKind& outKind) {
    for (int i = 0; i < kStageNameCount; ++i) {
        if (EqualsIgnoreCase(value, kStageNames[i].name)) {
            outKind = kStageNames[i].kind;
            return true;
        }
    }
    for (int i = 0; i < kStageAliasCount; ++i) {
        if (EqualsIgnoreCase(value, kStageAliases[i].name)) {
            outKind = kStageAliases[i].kind;
            printf("[opengl32_enh_cpp] config: effect '%s' is now called '%s', treating as such\n",
                   value, EffectNameFor(outKind));
            return true;
        }
    }
    return false;
}

void AppendStage(AnaxConfig& config, EffectKind stage) {
    if (stage == EffectKind::None) {
        return;  // "none" is how a config says "no stages here", not a stage of its own.
    }
    if (config.stageCount >= kMaxEffectStages) {
        printf("[opengl32_enh_cpp] config: more than %d effects listed, ignoring '%s' and "
               "anything after it\n", kMaxEffectStages, EffectNameFor(stage));
        return;
    }
    config.stages[config.stageCount++] = stage;
}

void RemoveStage(AnaxConfig& config, EffectKind stage) {
    int write = 0;
    for (int read = 0; read < config.stageCount; ++read) {
        if (config.stages[read] != stage) {
            config.stages[write++] = config.stages[read];
        }
    }
    config.stageCount = write;
}

// Parses the comma-separated `effect` value into config.stages, replacing whatever was there
// before (the key is authoritative - a second `effect=` line wins over the first, and over
// any stages a legacy enableXxx flag had already contributed, which is why the enable flags
// are collected during parsing and applied only once the whole file has been read).
void ParseEffectList(AnaxConfig& config, char* value) {
    config.stageCount = 0;

    char* cursor = value;
    while (cursor != nullptr && *cursor != '\0') {
        char* comma = strchr(cursor, ',');
        if (comma != nullptr) {
            *comma = '\0';
        }
        Trim(cursor);
        if (*cursor != '\0') {
            EffectKind kind = EffectKind::None;
            if (ParseStageName(cursor, kind)) {
                AppendStage(config, kind);
            } else {
                printf("[opengl32_enh_cpp] config: unrecognized effect '%s', skipping it\n", cursor);
            }
        }
        cursor = (comma != nullptr) ? comma + 1 : nullptr;
    }
}

void CopyStringValue(char* dest, size_t destSize, const char* value, const char* key) {
    if (strlen(value) >= destSize) {
        printf("[opengl32_enh_cpp] config: '%s' value '%s' is too long (max %zu chars), ignoring\n",
               key, value, destSize - 1);
        return;
    }
    strcpy(dest, value);
}

bool ParseBool(const char* value, bool fallback, const char* key) {
    if (strcmp(value, "true") == 0 || strcmp(value, "1") == 0) return true;
    if (strcmp(value, "false") == 0 || strcmp(value, "0") == 0) return false;
    printf("[opengl32_enh_cpp] config: '%s' value '%s' is not a bool, using default %s\n",
           key, value, fallback ? "true" : "false");
    return fallback;
}

float ParseClampedFloat(const char* value, float minValue, float maxValue, float fallback, const char* key) {
    char* end = nullptr;
    float parsed = strtof(value, &end);
    if (end == value) {
        printf("[opengl32_enh_cpp] config: '%s' value '%s' is not a number, using default %.3f\n", key, value, fallback);
        return fallback;
    }
    if (parsed < minValue || parsed > maxValue) {
        float clamped = parsed < minValue ? minValue : maxValue;
        printf("[opengl32_enh_cpp] config: '%s' value %.3f out of range [%.3f, %.3f], clamping to %.3f\n",
               key, parsed, minValue, maxValue, clamped);
        return clamped;
    }
    return parsed;
}

// base is strtol's: 10 for ordinary counts, 0 for values conventionally written in hex (a
// virtual-key code), where it accepts a 0x prefix and plain decimal alike.
int ParseClampedInt(const char* value, int minValue, int maxValue, int fallback, const char* key,
                     int base = 10) {
    char* end = nullptr;
    long parsed = strtol(value, &end, base);
    if (end == value) {
        printf("[opengl32_enh_cpp] config: '%s' value '%s' is not an integer, using default %d\n", key, value, fallback);
        return fallback;
    }
    if (parsed < minValue || parsed > maxValue) {
        int clamped = parsed < minValue ? minValue : maxValue;
        printf("[opengl32_enh_cpp] config: '%s' value %ld out of range [%d, %d], clamping to %d\n",
               key, parsed, minValue, maxValue, clamped);
        return clamped;
    }
    return (int)parsed;
}

// One legacy enableXxx=true/false key that a config file set. Collected while parsing and
// applied afterwards (see ApplyEnableOverrides) so the result doesn't depend on whether the
// `effect` line happened to come before or after the enable flags in the file.
struct EnableOverride {
    bool seen = false;
    bool value = false;
};

struct EnableKey {
    EffectKind kind;
    const char* key;
};

// The legacy enableXxx keys, listed in the order the pipeline used to hard-code. A config
// file that only uses these keys therefore reproduces exactly the old fixed ordering, which
// is the point: such a file never got to express an order, so the order it used to get is
// the only correct thing to give it.
const EnableKey kEnableKeys[] = {
    {EffectKind::Bloom,               "enableBloom"},
    {EffectKind::AcesToneMap,         "enableAcesToneMap"},
    {EffectKind::LutGrading,          "enableLutGrading"},
    {EffectKind::Vignette,            "enableVignette"},
    {EffectKind::ChromaticAberration, "enableChromaticAberration"},
    {EffectKind::Taa,                 "enableTaa"},
    {EffectKind::Sharpen,             "enableSharpen"},
    {EffectKind::Dither,              "enableDither"},
};
const int kEnableKeyCount = (int)(sizeof(kEnableKeys) / sizeof(kEnableKeys[0]));

void ApplyEnableOverrides(AnaxConfig& config, const EnableOverride* overrides) {
    bool warned = false;
    for (int i = 0; i < kEnableKeyCount; ++i) {
        if (!overrides[i].seen) {
            continue;
        }
        if (!warned) {
            printf("[opengl32_enh_cpp] config: 'enableXxx' keys still work but can't express "
                   "ordering - prefer listing stages in 'effect=' instead\n");
            warned = true;
        }
        bool present = HasEffectStage(config, kEnableKeys[i].kind);
        if (overrides[i].value && !present) {
            AppendStage(config, kEnableKeys[i].kind);
        } else if (!overrides[i].value && present) {
            RemoveStage(config, kEnableKeys[i].kind);
        }
    }
}

// Renders config.stages as "bilinear, bloom, dither" for the summary log line.
void FormatStageList(const AnaxConfig& config, char* out, size_t outSize) {
    if (config.stageCount == 0) {
        snprintf(out, outSize, "none");
        return;
    }
    size_t used = 0;
    out[0] = '\0';
    for (int i = 0; i < config.stageCount && used + 1 < outSize; ++i) {
        int written = snprintf(out + used, outSize - used, "%s%s",
                               i == 0 ? "" : ", ", EffectNameFor(config.stages[i]));
        if (written <= 0) {
            break;
        }
        used += (size_t)written;
    }
}

AnaxConfig LoadConfig() {
    AnaxConfig config;

    char iniPath[512];
    if (!GetIniPathNextToThisModule(iniPath, sizeof(iniPath))) {
        printf("[opengl32_enh_cpp] config: FAILED to determine module directory, using defaults (effect=none)\n");
        return config;
    }
    return ParseConfigFile(iniPath);
}

}  // namespace

bool HasEffectStage(const AnaxConfig& config, EffectKind stage) {
    for (int i = 0; i < config.stageCount; ++i) {
        if (config.stages[i] == stage) {
            return true;
        }
    }
    return false;
}

// See config.h for why this (and AnyStageNeedsWorldCapture below) live here rather than beside
// StageNeedsDepth in post_effects.h.
bool StageNeedsWorldCapture(EffectKind stage) {
    switch (stage) {
        case EffectKind::MotionBlur:
        case EffectKind::Taa:
        // The scene-space stages below need it for the HUD mask (see hud_mask.h): they act on
        // the 3D world, and a HUD or menu drawn over it must come out of them untouched -
        // otherwise fog tints the HUD, ssr reflects into it and lightshafts streak across it.
        case EffectKind::Ssao:
        case EffectKind::Dof:
        case EffectKind::Fog:
        case EffectKind::Ssr:
        case EffectKind::LightShafts:
        case EffectKind::DepthVignette:
        // dlss5 runs over the whole frame, HUD included; the HUD restore puts those pixels back.
        case EffectKind::Dlss5:
        // So does dlaa, whose temporal history would otherwise smear HUD edges.
        case EffectKind::Dlaa:
            return true;
        default:
            return false;
    }
}

bool AnyStageNeedsWorldCapture(const AnaxConfig& config) {
    for (int i = 0; i < config.stageCount; ++i) {
        if (StageNeedsWorldCapture(config.stages[i])) {
            return true;
        }
    }
    return false;
}

const char* EffectNameFor(EffectKind stage) {
    int index = (int)stage;
    if (index < 0 || index >= kStageNameCount) {
        return "unknown";
    }
    return kStageNames[index].name;
}

AnaxConfig ParseConfigFile(const char* path) {
    AnaxConfig config;
    EnableOverride overrides[kEnableKeyCount];

    FILE* f = fopen(path, "r");
    if (f == nullptr) {
        printf("[opengl32_enh_cpp] config: no config file at '%s', using defaults (effect=none)\n", path);
        return config;
    }

    char line[256];
    while (fgets(line, sizeof(line), f) != nullptr) {
        Trim(line);
        if (line[0] == '\0' || line[0] == ';' || line[0] == '#') {
            continue;
        }
        char* eq = strchr(line, '=');
        if (eq == nullptr) {
            continue;
        }
        *eq = '\0';
        char* key = line;
        char* value = eq + 1;
        char* comment = strchr(value, ';');
        if (comment != nullptr) {
            *comment = '\0';
        }
        Trim(key);
        Trim(value);

        // `effects` is accepted alongside `effect` purely because the value is a list now and
        // the plural is the spelling people reach for.
        if (strcmp(key, "effect") == 0 || strcmp(key, "effects") == 0) {
            ParseEffectList(config, value);
            continue;
        }

        bool handledAsEnableKey = false;
        for (int i = 0; i < kEnableKeyCount; ++i) {
            if (strcmp(key, kEnableKeys[i].key) == 0) {
                overrides[i].seen = true;
                overrides[i].value = ParseBool(value, true, kEnableKeys[i].key);
                handledAsEnableKey = true;
                break;
            }
        }
        if (handledAsEnableKey) {
            continue;
        }

        if (strcmp(key, "sharpness") == 0) {
            config.sharpness = ParseClampedFloat(value, 0.0f, 1.0f, config.sharpness, "sharpness");
        } else if (strcmp(key, "scale") == 0) {
            config.scale = ParseClampedFloat(value, 0.5f, 1.0f, config.scale, "scale");
        } else if (strcmp(key, "taaBlend") == 0) {
            config.taaBlend = ParseClampedFloat(value, 0.0f, 1.0f, config.taaBlend, "taaBlend");
        } else if (strcmp(key, "taaJitter") == 0) {
            config.taaJitter = ParseBool(value, config.taaJitter, "taaJitter");
        } else if (strcmp(key, "acesStrength") == 0) {
            config.acesStrength = ParseClampedFloat(value, 0.0f, 1.0f, config.acesStrength, "acesStrength");
        } else if (strcmp(key, "bloomThreshold") == 0) {
            config.bloomThreshold = ParseClampedFloat(value, 0.0f, 1.0f, config.bloomThreshold, "bloomThreshold");
        } else if (strcmp(key, "bloomIntensity") == 0) {
            config.bloomIntensity = ParseClampedFloat(value, 0.0f, 2.0f, config.bloomIntensity, "bloomIntensity");
        } else if (strcmp(key, "enableHdrLook") == 0) {
            // Renamed to enableAcesToneMap, which is itself now legacy - fold it onto the
            // same override slot so both spellings behave identically.
            printf("[opengl32_enh_cpp] config: 'enableHdrLook' is now the 'acestonemap' effect, treating as such\n");
            for (int i = 0; i < kEnableKeyCount; ++i) {
                if (kEnableKeys[i].kind == EffectKind::AcesToneMap) {
                    overrides[i].seen = true;
                    overrides[i].value = ParseBool(value, true, "enableHdrLook");
                    break;
                }
            }
        } else if (strcmp(key, "hdrStrength") == 0) {
            printf("[opengl32_enh_cpp] config: 'hdrStrength' is now 'acesStrength', treating as such\n");
            config.acesStrength = ParseClampedFloat(value, 0.0f, 1.0f, config.acesStrength, "hdrStrength");
        } else if (strcmp(key, "lutPath") == 0) {
            CopyStringValue(config.lutPath, sizeof(config.lutPath), value, "lutPath");
        } else if (strcmp(key, "lutStrength") == 0) {
            config.lutStrength = ParseClampedFloat(value, 0.0f, 1.0f, config.lutStrength, "lutStrength");
        } else if (strcmp(key, "vignetteIntensity") == 0) {
            config.vignetteIntensity = ParseClampedFloat(value, 0.0f, 1.0f, config.vignetteIntensity, "vignetteIntensity");
        } else if (strcmp(key, "vignetteRadius") == 0) {
            config.vignetteRadius = ParseClampedFloat(value, 0.0f, 1.0f, config.vignetteRadius, "vignetteRadius");
        } else if (strcmp(key, "chromaticAberrationStrength") == 0) {
            config.chromaticAberrationStrength = ParseClampedFloat(value, 0.0f, 1.0f, config.chromaticAberrationStrength, "chromaticAberrationStrength");
        } else if (strcmp(key, "fsrDenoise") == 0) {
            config.fsrDenoise = ParseBool(value, config.fsrDenoise, "fsrDenoise");
        } else if (strcmp(key, "fsrFilmGrain") == 0) {
            config.fsrFilmGrain = ParseClampedFloat(value, 0.0f, 1.0f, config.fsrFilmGrain, "fsrFilmGrain");
        } else if (strcmp(key, "gamma") == 0) {
            // The low clamp is 0.5, not 0: the shader divides by this, so 0 would be an
            // infinity sprayed across the whole frame. See gamma.h.
            config.gamma = ParseClampedFloat(value, 0.5f, 3.0f, config.gamma, "gamma");
        } else if (strcmp(key, "brightness") == 0) {
            config.brightness = ParseClampedFloat(value, 0.0f, 2.0f, config.brightness, "brightness");
        } else if (strcmp(key, "ditherStrength") == 0) {
            config.ditherStrength = ParseClampedFloat(value, 0.0f, 1.0f, config.ditherStrength, "ditherStrength");
        } else if (strcmp(key, "dlss5Intensity") == 0) {
            config.dlss5Intensity = ParseClampedFloat(value, 0.0f, 1.0f, config.dlss5Intensity, "dlss5Intensity");
        } else if (strcmp(key, "dlss5ToneStrength") == 0) {
            config.dlss5ToneStrength = ParseClampedFloat(value, 0.0f, 1.0f, config.dlss5ToneStrength, "dlss5ToneStrength");
        } else if (strcmp(key, "dlss5StructureStrength") == 0) {
            config.dlss5StructureStrength = ParseClampedFloat(value, 0.0f, 1.0f, config.dlss5StructureStrength, "dlss5StructureStrength");
        } else if (strcmp(key, "dlss5Model") == 0) {
            config.dlss5Model = ParseClampedInt(value, 0, 2, config.dlss5Model, "dlss5Model");
        } else if (strcmp(key, "dlss5AutoMask") == 0) {
            config.dlss5AutoMask = ParseBool(value, config.dlss5AutoMask, "dlss5AutoMask");
        } else if (strcmp(key, "dlss5SkinStrength") == 0) {
            config.dlss5SkinStrength = ParseClampedFloat(value, 0.0f, 1.0f, config.dlss5SkinStrength, "dlss5SkinStrength");
        } else if (strcmp(key, "dlss5HostPath") == 0) {
            CopyStringValue(config.dlss5HostPath, sizeof(config.dlss5HostPath), value, "dlss5HostPath");
        } else if (strcmp(key, "dlss5TimeoutMs") == 0) {
            config.dlss5TimeoutMs = ParseClampedInt(value, 5, 2000, config.dlss5TimeoutMs, "dlss5TimeoutMs");
        } else if (strcmp(key, "nrIntensity") == 0) {
            config.nrIntensity = ParseClampedFloat(value, 0.0f, 1.0f, config.nrIntensity, "nrIntensity");
        } else if (strcmp(key, "nrPasses") == 0) {
            config.nrPasses = ParseClampedInt(value, 1, 4, config.nrPasses, "nrPasses");
        } else if (strcmp(key, "nrColorStrength") == 0) {
            config.nrColorStrength = ParseClampedFloat(value, 0.0f, 1.0f, config.nrColorStrength, "nrColorStrength");
        } else if (strcmp(key, "nrTonePreservation") == 0) {
            config.nrTonePreservation = ParseClampedFloat(value, 0.0f, 1.0f, config.nrTonePreservation, "nrTonePreservation");
        } else if (strcmp(key, "nrGrainPreservation") == 0) {
            config.nrGrainPreservation = ParseClampedFloat(value, 0.0f, 1.0f, config.nrGrainPreservation, "nrGrainPreservation");
        } else if (strcmp(key, "localStructureStrength") == 0) {
            config.localStructureStrength = ParseClampedFloat(value, 0.0f, 2.0f, config.localStructureStrength, "localStructureStrength");
        } else if (strcmp(key, "localToneStrength") == 0) {
            config.localToneStrength = ParseClampedFloat(value, 0.0f, 2.0f, config.localToneStrength, "localToneStrength");
        } else if (strcmp(key, "shimmerSuppression") == 0) {
            config.shimmerSuppression = ParseClampedFloat(value, 0.0f, 1.0f, config.shimmerSuppression, "shimmerSuppression");
        } else if (strcmp(key, "depthVignetteIntensity") == 0) {
            config.depthVignetteIntensity = ParseClampedFloat(value, 0.0f, 1.0f, config.depthVignetteIntensity, "depthVignetteIntensity");
        } else if (strcmp(key, "depthVignetteThreshold") == 0) {
            config.depthVignetteThreshold = ParseClampedFloat(value, 0.0f, 1.0f, config.depthVignetteThreshold, "depthVignetteThreshold");
        } else if (strcmp(key, "dofFocusDistance") == 0) {
            // 0 is meaningful here (auto-focus), so the lower bound is 0 rather than a minimum
            // sensible distance. The upper bound matches ssaoRadius's world-unit scale.
            config.dofFocusDistance = ParseClampedFloat(value, 0.0f, 16384.0f, config.dofFocusDistance, "dofFocusDistance");
        } else if (strcmp(key, "dofFocusRange") == 0) {
            config.dofFocusRange = ParseClampedFloat(value, 0.1f, 16384.0f, config.dofFocusRange, "dofFocusRange");
        } else if (strcmp(key, "dofBlurStrength") == 0) {
            config.dofBlurStrength = ParseClampedFloat(value, 0.0f, 1.0f, config.dofBlurStrength, "dofBlurStrength");
        } else if (strcmp(key, "fogStart") == 0) {
            config.fogStart = ParseClampedFloat(value, 0.0f, 65536.0f, config.fogStart, "fogStart");
        } else if (strcmp(key, "fogEnd") == 0) {
            config.fogEnd = ParseClampedFloat(value, 0.0f, 65536.0f, config.fogEnd, "fogEnd");
        } else if (strcmp(key, "fogIntensity") == 0) {
            config.fogIntensity = ParseClampedFloat(value, 0.0f, 1.0f, config.fogIntensity, "fogIntensity");
        } else if (strcmp(key, "fogColorR") == 0) {
            config.fogColorR = ParseClampedFloat(value, 0.0f, 1.0f, config.fogColorR, "fogColorR");
        } else if (strcmp(key, "fogColorG") == 0) {
            config.fogColorG = ParseClampedFloat(value, 0.0f, 1.0f, config.fogColorG, "fogColorG");
        } else if (strcmp(key, "fogColorB") == 0) {
            config.fogColorB = ParseClampedFloat(value, 0.0f, 1.0f, config.fogColorB, "fogColorB");
        } else if (strcmp(key, "shaftsIntensity") == 0) {
            config.shaftsIntensity = ParseClampedFloat(value, 0.0f, 1.0f, config.shaftsIntensity, "shaftsIntensity");
        } else if (strcmp(key, "shaftsDensity") == 0) {
            config.shaftsDensity = ParseClampedFloat(value, 0.0f, 1.0f, config.shaftsDensity, "shaftsDensity");
        } else if (strcmp(key, "shaftsDecay") == 0) {
            config.shaftsDecay = ParseClampedFloat(value, 0.0f, 1.0f, config.shaftsDecay, "shaftsDecay");
        } else if (strcmp(key, "shaftsThreshold") == 0) {
            config.shaftsThreshold = ParseClampedFloat(value, 0.0f, 1.0f, config.shaftsThreshold, "shaftsThreshold");
        } else if (strcmp(key, "ssrIntensity") == 0) {
            config.ssrIntensity = ParseClampedFloat(value, 0.0f, 1.0f, config.ssrIntensity, "ssrIntensity");
        } else if (strcmp(key, "ssrMaxDistance") == 0) {
            // World units, like dofFocusDistance - see config.h. A ray longer than the map is
            // just wasted marching, so the ceiling matches the other world-unit distances.
            config.ssrMaxDistance = ParseClampedFloat(value, 1.0f, 16384.0f, config.ssrMaxDistance, "ssrMaxDistance");
        } else if (strcmp(key, "ssrThickness") == 0) {
            config.ssrThickness = ParseClampedFloat(value, 0.1f, 4096.0f, config.ssrThickness, "ssrThickness");
        } else if (strcmp(key, "ssrUpThreshold") == 0) {
            config.ssrUpThreshold = ParseClampedFloat(value, 0.0f, 1.0f, config.ssrUpThreshold, "ssrUpThreshold");
        } else if (strcmp(key, "motionBlurStrength") == 0) {
            config.motionBlurStrength = ParseClampedFloat(value, 0.0f, 4.0f, config.motionBlurStrength, "motionBlurStrength");
        } else if (strcmp(key, "motionBlurMaxRadius") == 0) {
            config.motionBlurMaxRadius = ParseClampedFloat(value, 0.0f, 0.5f, config.motionBlurMaxRadius, "motionBlurMaxRadius");
        } else if (strcmp(key, "ssrWorldUpAxis") == 0) {
            // Deliberately not ParseClampedInt: clamping "w" to a valid axis would silently pick
            // one, and the wrong axis is not a subtle degradation - it puts reflections on walls
            // instead of floors. An unrecognised name keeps the default and says so.
            if (EqualsIgnoreCase(value, "x")) {
                config.ssrWorldUpAxis = 0;
            } else if (EqualsIgnoreCase(value, "y")) {
                config.ssrWorldUpAxis = 1;
            } else if (EqualsIgnoreCase(value, "z")) {
                config.ssrWorldUpAxis = 2;
            } else {
                printf("[opengl32_enh_cpp] config: 'ssrWorldUpAxis' value '%s' is not one of "
                       "x/y/z, keeping default\n", value);
            }
        } else if (strcmp(key, "ssaoRadius") == 0) {
            // World units, so the upper bound is deliberately far above the 0..1 most values
            // here use - see config.h. 512 is well past useful for a Quake II-scale map and
            // exists only to catch a typo'd order of magnitude.
            config.ssaoRadius = ParseClampedFloat(value, 0.1f, 512.0f, config.ssaoRadius, "ssaoRadius");
        } else if (strcmp(key, "ssaoIntensity") == 0) {
            config.ssaoIntensity = ParseClampedFloat(value, 0.0f, 1.0f, config.ssaoIntensity, "ssaoIntensity");
        } else if (strcmp(key, "ssaoBias") == 0) {
            config.ssaoBias = ParseClampedFloat(value, 0.0f, 16.0f, config.ssaoBias, "ssaoBias");
        } else if (strcmp(key, "windowWidth") == 0) {
            config.windowWidth = ParseClampedInt(value, 0, 16384, config.windowWidth, "windowWidth");
        } else if (strcmp(key, "windowHeight") == 0) {
            config.windowHeight = ParseClampedInt(value, 0, 16384, config.windowHeight, "windowHeight");
        } else if (strcmp(key, "dpiAware") == 0) {
            config.dpiAware = ParseBool(value, config.dpiAware, "dpiAware");
        } else if (strcmp(key, "borderlessFullscreen") == 0) {
            config.borderlessFullscreen =
                ParseBool(value, config.borderlessFullscreen, "borderlessFullscreen");
        } else if (strcmp(key, "keepAspect") == 0) {
            config.keepAspect = ParseBool(value, config.keepAspect, "keepAspect");
        } else if (strcmp(key, "widescreen") == 0) {
            config.widescreen = ParseBool(value, config.widescreen, "widescreen");
        } else if (strcmp(key, "renderWidth") == 0) {
            config.renderWidth = ParseClampedInt(value, 0, 16384, config.renderWidth, "renderWidth");
        } else if (strcmp(key, "renderHeight") == 0) {
            config.renderHeight = ParseClampedInt(value, 0, 16384, config.renderHeight, "renderHeight");
        } else if (strcmp(key, "renderFloatBuffer") == 0) {
            config.renderFloatBuffer = ParseBool(value, config.renderFloatBuffer, "renderFloatBuffer");
        } else if (strcmp(key, "srgbCorrect") == 0) {
            config.srgbCorrect = ParseBool(value, config.srgbCorrect, "srgbCorrect");
        } else if (strcmp(key, "frameDumpKey") == 0) {
            // A Windows virtual-key code, so the sensible way to write it in an ini is hex
            // (0x7B = F12). strtol with base 0 accepts both that and plain decimal.
            config.frameDumpKey = ParseClampedInt(value, 0, 0xFE, config.frameDumpKey, "frameDumpKey", 0);
        } else if (strcmp(key, "screenshotKey") == 0) {
            config.screenshotKey = ParseClampedInt(value, 0, 0xFE, config.screenshotKey, "screenshotKey", 0);
        } else if (strcmp(key, "frameDumpPath") == 0) {
            CopyStringValue(config.frameDumpPath, sizeof(config.frameDumpPath), value, "frameDumpPath");
        } else if (strcmp(key, "cameraLogInterval") == 0) {
            config.cameraLogInterval = ParseClampedInt(value, 0, 100000, config.cameraLogInterval,
                                                       "cameraLogInterval");
        } else if (strcmp(key, "fxIndicator") == 0) {
            config.fxIndicator = ParseBool(value, config.fxIndicator, "fxIndicator");
        } else if (strcmp(key, "debugStats") == 0) {
            config.debugStats = ParseBool(value, config.debugStats, "debugStats");
        } else if (strcmp(key, "anisotropy") == 0) {
            config.anisotropy = ParseClampedFloat(value, 0.0f, 16.0f, config.anisotropy, "anisotropy");
        } else if (strcmp(key, "autoMipmap") == 0) {
            config.autoMipmap = ParseBool(value, config.autoMipmap, "autoMipmap");
        } else if (strcmp(key, "textureSharpen") == 0) {
            // Pre-textureEffect spelling: textureSharpen=1/0 meant sharpen/off.
            bool on = ParseBool(value, config.textureEffect == EffectKind::Sharpen, "textureSharpen");
            printf("[opengl32_enh_cpp] config: 'textureSharpen' is now 'textureEffect=sharpen/none', treating as such\n");
            config.textureEffect = on ? EffectKind::Sharpen : EffectKind::None;
        } else if (strcmp(key, "textureEffect") == 0) {
            EffectKind kind;
            if (!ParseStageName(value, kind) ||
                (kind != EffectKind::None && kind != EffectKind::Sharpen &&
                 kind != EffectKind::Cas && kind != EffectKind::Invert)) {
                printf("[opengl32_enh_cpp] config: 'textureEffect' value '%s' is not one of "
                       "none/sharpen/cas/invert, keeping default\n", value);
            } else {
                config.textureEffect = kind;
            }
        }
    }
    fclose(f);

    ApplyEnableOverrides(config, overrides);

    char stageList[512];
    FormatStageList(config, stageList, sizeof(stageList));
    printf("[opengl32_enh_cpp] config: loaded from '%s' (effect=%s; scale=%.3f, acesStrength=%.3f, "
           "bloomThreshold=%.3f, bloomIntensity=%.3f, sharpness=%.3f, lutPath='%s', lutStrength=%.3f, "
           "vignetteIntensity=%.3f, vignetteRadius=%.3f, chromaticAberrationStrength=%.3f, "
           "taaBlend=%.3f, taaJitter=%s, ditherStrength=%.3f, fsrDenoise=%s, fsrFilmGrain=%.3f, "
           "nrIntensity=%.3f, nrPasses=%d, nrColorStrength=%.3f, nrTonePreservation=%.3f, "
           "nrGrainPreservation=%.3f, localStructureStrength=%.3f, localToneStrength=%.3f, "
           "shimmerSuppression=%.3f, depthVignetteIntensity=%.3f, depthVignetteThreshold=%.3f, "
           "ssaoRadius=%.3f, ssaoIntensity=%.3f, ssaoBias=%.3f, "
           "dofFocusDistance=%.3f, dofFocusRange=%.3f, dofBlurStrength=%.3f, "
           "fogStart=%.3f, fogEnd=%.3f, fogIntensity=%.3f, fogColor=%.2f/%.2f/%.2f, "
           "shaftsIntensity=%.3f, shaftsDensity=%.3f, shaftsDecay=%.3f, shaftsThreshold=%.3f, "
           "ssrIntensity=%.3f, ssrMaxDistance=%.3f, ssrThickness=%.3f, ssrUpThreshold=%.3f, "
           "ssrWorldUpAxis=%c, "
           "motionBlurStrength=%.3f, motionBlurMaxRadius=%.3f, "
           "gamma=%.3f, brightness=%.3f, "
           "windowWidth=%d, windowHeight=%d, "
           "frameDumpKey=0x%02X, frameDumpPath='%s', cameraLogInterval=%d, "
           "fxIndicator=%s, anisotropy=%.3f, textureEffect=%s, srgbCorrect=%s)\n",
           path, stageList, config.scale, config.acesStrength,
           config.bloomThreshold, config.bloomIntensity, config.sharpness,
           config.lutPath, config.lutStrength,
           config.vignetteIntensity, config.vignetteRadius, config.chromaticAberrationStrength,
           config.taaBlend, config.taaJitter ? "true" : "false",
           config.ditherStrength, config.fsrDenoise ? "true" : "false",
           config.fsrFilmGrain,
           config.nrIntensity, config.nrPasses, config.nrColorStrength, config.nrTonePreservation,
           config.nrGrainPreservation, config.localStructureStrength, config.localToneStrength,
           config.shimmerSuppression, config.depthVignetteIntensity, config.depthVignetteThreshold,
           config.ssaoRadius, config.ssaoIntensity, config.ssaoBias,
           config.dofFocusDistance, config.dofFocusRange, config.dofBlurStrength,
           config.fogStart, config.fogEnd, config.fogIntensity,
           config.fogColorR, config.fogColorG, config.fogColorB,
           config.shaftsIntensity, config.shaftsDensity, config.shaftsDecay, config.shaftsThreshold,
           config.ssrIntensity, config.ssrMaxDistance, config.ssrThickness, config.ssrUpThreshold,
           "xyz"[config.ssrWorldUpAxis],
           config.motionBlurStrength, config.motionBlurMaxRadius,
           config.gamma, config.brightness,
           config.windowWidth, config.windowHeight,
           config.frameDumpKey, config.frameDumpPath, config.cameraLogInterval,
           config.fxIndicator ? "true" : "false", config.anisotropy,
           EffectNameFor(config.textureEffect), config.srgbCorrect ? "true" : "false");
    bool dlss5Listed = false;
    for (int i = 0; i < config.stageCount; ++i) {
        dlss5Listed = dlss5Listed || config.stages[i] == EffectKind::Dlss5 ||
                      config.stages[i] == EffectKind::Dlaa;
    }
    if (dlss5Listed) printf("[opengl32_enh_cpp] config: dlss5Intensity=%.3f, dlss5ToneStrength=%.3f, "
           "dlss5StructureStrength=%.3f, dlss5Model=%d, dlss5AutoMask=%s, dlss5SkinStrength=%.3f, "
           "dlss5HostPath='%s', dlss5TimeoutMs=%d\n",
           config.dlss5Intensity, config.dlss5ToneStrength, config.dlss5StructureStrength,
           config.dlss5Model, config.dlss5AutoMask ? "true" : "false", config.dlss5SkinStrength,
           config.dlss5HostPath, config.dlss5TimeoutMs);
    return config;
}

AnaxConfig& GetMutableAnaxConfig() {
    static AnaxConfig config = LoadConfig();
    return config;
}

const AnaxConfig& GetAnaxConfig() {
    return GetMutableAnaxConfig();
}
