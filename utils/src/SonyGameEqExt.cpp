/*
 * Game EQ inline trong QTI PAL, port theo cau truc libar-pal 1VII.
 *
 * Duong di (do tu blob 1VII):
 *  - game_eq_stream_start: EffectGetDescriptor + EffectCreate cho 4 equalizer
 *    (uuid d835eeb0 / 83f23ab9 / d88dd21e / 5e2452ed), SET_CONFIG, ENABLE.
 *  - game_eq_stream_pcm_write: goi process() cua tung effect tren buffer PCM.
 *
 * PAL khong tu viet thuat toan biquad; 4 wrapper bundle1..4 da co san tren may.
 * Bat/tat theo somc_eq_enable (SonyDolbyExt giu state) — dung y stock.
 *
 * Day du giao thuc stock (do tu libar-pal 1VII + app SomcGameEnhancer):
 *  set  somc_eq_enable / somc_eq_set_bandlevel=<csv>
 *  get  somc_eq_feature, somc_eq_is_enabled, somc_eq_get_bandnum,
 *       somc_eq_get_max_bandnum, somc_eq_get_centerfreq,
 *       somc_eq_get_bandlevel, somc_eq_get_min_bandlevel,
 *       somc_eq_get_max_bandlevel
 * Stock tra somc_eq_get_max_bandnum = 20 (so o state toi da), con
 * somc_eq_get_bandnum la so band DSP that su bao qua EQ_PARAM_NUM_BANDS.
 */

#define LOG_TAG "SonyGameEq"

#include "SonyGameEqExt.h"

#ifdef SONYGAMEEQ_EXT

#include <cutils/str_parms.h>
#include <dlfcn.h>
#include <hardware/audio_effect.h>
#include <log/log.h>
#include <system/audio_effects/effect_equalizer.h>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

#include "SonyDolbyExt.h"
#include "SonyWindNrExt.h"
#include "Stream.h"

namespace {

/* 4 equalizer ma audio_effects.xml khai cho Game EQ (giong het 1VII) */
constexpr const char *kEqLibPath[4] = {
    "/vendor/lib64/soundfx/libbundlewrapper1.so",
    "/vendor/lib64/soundfx/libbundlewrapper2.so",
    "/vendor/lib64/soundfx/libbundlewrapper3.so",
    "/vendor/lib64/soundfx/libbundlewrapper4.so",
};

const effect_uuid_t kEqUuid[4] = {
    {0xd835eeb0, 0x2d02, 0x4de4, 0x9fe8, {0xe0, 0x56, 0x31, 0xa2, 0x37, 0x10}},
    {0x83f23ab9, 0x7966, 0x4e04, 0x87e0, {0x24, 0x3e, 0x6e, 0xdb, 0xae, 0xf5}},
    {0xd88dd21e, 0xd000, 0x4633, 0x8249, {0x48, 0x92, 0x93, 0x5d, 0xb4, 0x92}},
    {0x5e2452ed, 0xc19e, 0x4b13, 0x92be, {0xfe, 0xf7, 0xa4, 0xb7, 0xd4, 0x9f}},
};

/* So o band toi da trong state, giong stock (sscanf 20 so) */
constexpr int kMaxBands = 20;
/* Ban kinh hieu luc cua EQ bundle tinh bang millibel (-10..+10 dB khop libar-pal 1VII) */
constexpr int32_t kMinBandLevel = -1000;
constexpr int32_t kMaxBandLevel = 1000;
/* App stock gui band level theo don vi dB (seekbar 0..20 -> -10..+10), con AELI
 * dung millibel, nen phai nhan 100 khi ghi xuong effect va chia 100 khi tra ve. */
constexpr int32_t kDbToMillibel = 100;

struct EqLib {
    bool tried = false;
    void *handle = nullptr;
    const audio_effect_library_t *api = nullptr;
};

struct EqStream {
    Stream *stream = nullptr;
    pal_stream_type_t streamType = PAL_STREAM_LOW_LATENCY;
    /* Moi stream giu 1 equalizer rieng (4 libbundlewrapper la 4 instance doc lap).
     * Neu dung chung 4 effect tren cung buffer thi gain bi nhan 4 lan. */
    effect_handle_t handle = nullptr;
    int slot = -1; /* lib 0..3 dang giu effect nay */
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    uint32_t bitWidth = 0;
    /* Dinh dang that cua buffer PAL nhan tu HAL (aud_fmt_id), khong suy tu bitWidth:
     * HAL doi float -> PCM 32-bit truoc khi giao cho PAL nen gap ca S16 lan S32. */
    pal_audio_fmt_t fmt = PAL_AUDIO_FMT_PCM_S16_LE;
    uint32_t bytesPerSample = 2;
    bool enabled = false;
    bool bandDirty = false;
    bool loggedFirst = false;
    uint64_t writeCount = 0;
    /* AELI cua LVM chi nhan PCM float, PAL trao doi PCM int (S16 hoac S32) */
    std::vector<float> pcmIn;
    std::vector<float> pcmOut;
};

std::mutex g_lock;
EqLib g_libs[4];
bool g_slot_in_use[4] = {};
bool g_created = false;
bool g_game_audio_active = false;
bool g_game_enhancer_flag = false;
std::vector<EqStream> g_streams;

/* State band level dung chung cho ca 4 equalizer (giong stock giu 1 mang) */
int32_t g_band_level[kMaxBands] = {};
int g_band_count = 0;          /* so band DSP bao, 0 = chua biet */
int32_t g_center_freq[kMaxBands] = {};

/* Trang thai bat Game EQ: doc tu SonyDolbyExt (somc_eq_enable) */
bool game_eq_enabled_locked() {
    return sony_dolby_get_game_eq_enabled() != 0;
}

/* Chi ap EQ khi cong tac bat va stream dang thuoc GameSpace hoac game_enhancer_active */
bool game_eq_should_run_locked() {
    return game_eq_enabled_locked() && (g_game_audio_active || g_game_enhancer_flag);
}

/* Chi nhan dung 5 loai stream PCM cua libar-pal 1VII (mask 0x08080106) */
bool eq_stream_type_supported(pal_stream_type_t type) {
    switch (type) {
        case PAL_STREAM_LOW_LATENCY:
        case PAL_STREAM_DEEP_BUFFER:
        case PAL_STREAM_GENERIC:
        case PAL_STREAM_ULTRA_LOW_LATENCY:
        case PAL_STREAM_SPATIAL_AUDIO:
            return true;
        default:
            return false;
    }
}

/* Anh xa slot uu tien 1-1 theo loai stream giong libar-pal 1VII */
int preferred_slot_for_type(pal_stream_type_t type) {
    switch (type) {
        case PAL_STREAM_LOW_LATENCY:
            return 0;
        case PAL_STREAM_DEEP_BUFFER:
            return 1;
        case PAL_STREAM_ULTRA_LOW_LATENCY:
            return 2;
        default:
            return 3;
    }
}

/* Dat volume 1.0 (Q8.24) cho L/R giong libar-pal 1VII truoc khi process() */
void set_volume_unity_locked(int idx, effect_handle_t handle) {
    if (!handle || !(*handle)->command) return;
    uint32_t vol[2] = {0x1000000u, 0x1000000u};
    uint32_t volReply[2] = {};
    uint32_t volReplySize = sizeof(volReply);
    int32_t volRet = (*handle)->command(handle, EFFECT_CMD_SET_VOLUME, sizeof(vol), vol,
                                        &volReplySize, volReply);
    if (volRet != 0) {
        ALOGW("effect #%d SET_VOLUME ret=%d", idx + 1, volRet);
    }
}

/* Game EQ chi xu ly PCM; S32 xuat hien khi HAL ha float xuong 32-bit int */
bool eq_format_supported(const EqStream &es) {
    if (es.sampleRate == 0 || es.channels == 0 || es.channels > 2) return false;
    if (es.fmt == PAL_AUDIO_FMT_PCM_S16_LE) return true;
    if (es.fmt == PAL_AUDIO_FMT_PCM_S32_LE && es.bitWidth == 32) return true;
    return false;
}

/* Doi buffer PCM cua PAL sang float [-1, 1] de LVM xu ly */
void pcm_to_float(const EqStream &es, const void *src, size_t samples, float *dst) {
    if (es.fmt == PAL_AUDIO_FMT_PCM_S32_LE) {
        const int32_t *s = static_cast<const int32_t *>(src);
        for (size_t i = 0; i < samples; ++i) {
            dst[i] = static_cast<float>(s[i]) * (1.0f / 2147483648.0f);
        }
        return;
    }
    const int16_t *s = static_cast<const int16_t *>(src);
    for (size_t i = 0; i < samples; ++i) {
        dst[i] = static_cast<float>(s[i]) * (1.0f / 32768.0f);
    }
}

/* Doi nguoc float sang PCM cua PAL, co clamp tran */
void float_to_pcm(const EqStream &es, const float *src, size_t samples, void *dst) {
    if (es.fmt == PAL_AUDIO_FMT_PCM_S32_LE) {
        int32_t *d = static_cast<int32_t *>(dst);
        for (size_t i = 0; i < samples; ++i) {
            float v = src[i];
            if (v > 1.0f) v = 1.0f;
            if (v < -1.0f) v = -1.0f;
            d[i] = static_cast<int32_t>(v * 2147483520.0f);
        }
        return;
    }
    int16_t *d = static_cast<int16_t *>(dst);
    for (size_t i = 0; i < samples; ++i) {
        float v = src[i];
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        d[i] = static_cast<int16_t>(v * 32767.0f);
    }
}

/* RMS theo dBFS de chung minh DSP co tac dung that, khong chi state round-trip */
float rms_dbfs(const float *buf, size_t samples) {
    if (samples == 0) return -200.0f;
    double sum = 0.0;
    for (size_t i = 0; i < samples; ++i) sum += static_cast<double>(buf[i]) * buf[i];
    double rms = sqrt(sum / static_cast<double>(samples));
    if (rms < 1e-9) return -200.0f;
    return static_cast<float>(20.0 * log10(rms));
}

bool load_lib_locked(int idx) {
    EqLib &lib = g_libs[idx];
    if (lib.tried) return lib.api != nullptr;
    lib.tried = true;

    lib.handle = dlopen(kEqLibPath[idx], RTLD_NOW | RTLD_LOCAL);
    if (!lib.handle) {
        ALOGE("dlopen that bai %s: %s", kEqLibPath[idx], dlerror() ? dlerror() : "unknown");
        return false;
    }
    auto *api = reinterpret_cast<const audio_effect_library_t *>(
        dlsym(lib.handle, AUDIO_EFFECT_LIBRARY_INFO_SYM_AS_STR));
    if (!api || api->tag != AUDIO_EFFECT_LIBRARY_TAG || !api->create_effect) {
        ALOGE("%s khong phai AELI hop le", kEqLibPath[idx]);
        dlclose(lib.handle);
        lib.handle = nullptr;
        return false;
    }
    lib.api = api;
    return true;
}

/* Tao + cau hinh + enable equalizer; tra ve slot lib da dung (0..3), -1 = that bai.
 * Moi libbundlewrapper dung chung SessionContext cho session=0, nen bat buoc khoa
 * doc quyen tung slot bang g_slot_in_use va uu tien anh xa 1-1 nhu libar-pal 1VII. */
int create_effect_locked(EqStream &es) {
    const int pref = preferred_slot_for_type(es.streamType);
    for (int step = 0; step < 4; ++step) {
        const int idx = (pref + step) % 4;
        if (g_slot_in_use[idx]) continue;
        if (!load_lib_locked(idx)) continue;
        const audio_effect_library_t *api = g_libs[idx].api;

        effect_handle_t handle = nullptr;
        /* session 0, ioId 0: effect chay inline trong tien trinh PAL */
        int32_t ret = api->create_effect(&kEqUuid[idx], 0, 0, &handle);
        if (ret != 0 || !handle) {
            ALOGE("create_effect #%d that bai ret=%d", idx + 1, ret);
            continue;
        }
        if (!(*handle)->command) {
            ALOGE("effect #%d khong co command()", idx + 1);
            api->release_effect(handle);
            continue;
        }

        int32_t reply = -1;
        uint32_t replySize = sizeof(reply);
        (*handle)->command(handle, EFFECT_CMD_INIT, 0, nullptr, &replySize, &reply);

        /* LVM chi chap nhan EFFECT_BUFFER_FORMAT = AUDIO_FORMAT_PCM_FLOAT o CA input
         * va output; gui PCM_16_BIT bi tra -EINVAL va effect chay voi config mac dinh
         * (44100 Hz / stereo / accumulate) nen khong bao gio ap dung gain. */
        effect_config_t cfg = {};
        cfg.inputCfg.samplingRate = es.sampleRate;
        cfg.inputCfg.channels =
                (es.channels == 1) ? AUDIO_CHANNEL_OUT_MONO : AUDIO_CHANNEL_OUT_STEREO;
        cfg.inputCfg.format = AUDIO_FORMAT_PCM_FLOAT;
        cfg.inputCfg.accessMode = EFFECT_BUFFER_ACCESS_WRITE;
        cfg.inputCfg.mask = EFFECT_CONFIG_ALL;
        cfg.outputCfg = cfg.inputCfg;

        reply = -1;
        replySize = sizeof(reply);
        ret = (*handle)->command(handle, EFFECT_CMD_SET_CONFIG, sizeof(cfg), &cfg, &replySize,
                                 &reply);
        if (ret != 0 || reply != 0) {
            ALOGE("effect #%d SET_CONFIG ret=%d reply=%d sr=%u ch=%u", idx + 1, ret, reply,
                  es.sampleRate, es.channels);
            api->release_effect(handle);
            continue;
        }

        reply = -1;
        replySize = sizeof(reply);
        ret = (*handle)->command(handle, EFFECT_CMD_ENABLE, 0, nullptr, &replySize, &reply);
        if (ret != 0 || reply != 0) {
            ALOGE("effect #%d ENABLE ret=%d reply=%d", idx + 1, ret, reply);
            api->release_effect(handle);
            continue;
        }

        set_volume_unity_locked(idx, handle);

        g_slot_in_use[idx] = true;
        es.handle = handle;
        es.slot = idx;
        es.bandDirty = true;
        ALOGI("effect #%d ready (type=%d float, %u Hz, %u ch)", idx + 1,
              static_cast<int>(es.streamType), es.sampleRate, es.channels);
        return idx;
    }
    ALOGW("khong con slot GameEQ trong cho stream=%p type=%d", es.stream,
          static_cast<int>(es.streamType));
    return -1;
}

void release_effect_locked(int idx, effect_handle_t handle) {
    if (!handle) return;
    if (g_libs[idx].api && g_libs[idx].api->release_effect) {
        g_libs[idx].api->release_effect(handle);
        return;
    }
    if ((*handle)->command) {
        int32_t reply = 0;
        uint32_t replySize = sizeof(reply);
        (*handle)->command(handle, EFFECT_CMD_DISABLE, 0, nullptr, &replySize, &reply);
    }
}

/* Gui EFFECT_CMD_GET_PARAM dung effect_param_t; LVM wrapper khong nhan raw param id */
bool eq_get_param_locked(effect_handle_t h, int32_t paramId, int32_t param2, int32_t *out,
                         uint32_t outSize) {
    if (!h || !(*h)->command || !out) return false;

    /* psize = 4 (chi param id) hoac 8 (param id + chi so band) */
    const uint32_t psize = (param2 < 0) ? sizeof(int32_t) : 2 * sizeof(int32_t);
    const uint32_t vOffset = psize;  /* moi tham so deu int32 nen khong can pad */
    uint8_t cmd[sizeof(effect_param_t) + 2 * sizeof(int32_t)] = {};
    auto *p = reinterpret_cast<effect_param_t *>(cmd);
    p->status = 0;
    p->psize = psize;
    p->vsize = outSize;
    int32_t *params = reinterpret_cast<int32_t *>(p->data);
    params[0] = paramId;
    if (param2 >= 0) params[1] = param2;

    const uint32_t replySize = sizeof(effect_param_t) + vOffset + outSize;
    uint8_t reply[sizeof(effect_param_t) + 2 * sizeof(int32_t) + sizeof(int32_t)] = {};
    if (replySize > sizeof(reply)) return false;
    uint32_t rs = replySize;

    int ret = (*h)->command(h, EFFECT_CMD_GET_PARAM, sizeof(effect_param_t) + psize, p, &rs,
                            reply);
    if (ret != 0) return false;

    auto *rp = reinterpret_cast<effect_param_t *>(reply);
    if (rp->status != 0) return false;

    /* Gia tri nam sau phan param da pad, do rong that su o rp->vsize */
    const uint8_t *value = reply + sizeof(effect_param_t) + vOffset;
    const uint32_t n = (outSize < rp->vsize) ? outSize : rp->vsize;
    memcpy(out, value, n);
    return true;
}

/* Gui EFFECT_CMD_SET_PARAM dung effect_param_t cho EQ_PARAM_BAND_LEVEL */
bool eq_set_band_level_locked(effect_handle_t h, int32_t band, int16_t level) {
    if (!h || !(*h)->command) return false;

    /* effect_param_t co mang mem data[] nen khong nhung duoc vao struct khac;
       dung bo dem byte: header 12 + param 8 + value 2 + pad 2 */
    const uint32_t psize = 2 * sizeof(int32_t);
    const uint32_t vOffset = psize;
    uint8_t cmd[sizeof(effect_param_t) + psize + sizeof(int32_t)] = {};
    auto *p = reinterpret_cast<effect_param_t *>(cmd);
    p->status = 0;
    p->psize = psize;
    p->vsize = sizeof(int16_t);
    int32_t *params = reinterpret_cast<int32_t *>(p->data);
    params[0] = EQ_PARAM_BAND_LEVEL;
    params[1] = band;
    *reinterpret_cast<int16_t *>(p->data + vOffset) = level;

    int32_t reply = 0;
    uint32_t replySize = sizeof(reply);
    int ret = (*h)->command(h, EFFECT_CMD_SET_PARAM, sizeof(cmd), cmd, &replySize, &reply);
    return ret == 0 && reply == 0;
}

/* Doc so band + tan so tam tu effect cua stream; cache lai cho toan tien trinh */
void update_band_info_locked(EqStream &es) {
    if (g_band_count > 0) return;
    effect_handle_t h = es.handle;
    if (!h) return;

    int32_t numBands = 0;
    if (!eq_get_param_locked(h, EQ_PARAM_NUM_BANDS, -1, &numBands, sizeof(uint16_t))) {
        ALOGW("EQ_PARAM_NUM_BANDS that bai");
        return;
    }
    /* Kieu tra ve la uint16, ghi vao int32 nen doc nua thap */
    int count = static_cast<int>(static_cast<uint16_t>(numBands));
    if (count <= 0 || count > kMaxBands) {
        ALOGW("so band DSP khong hop le: %d", count);
        return;
    }
    g_band_count = count;

    for (int b = 0; b < count; ++b) {
        int32_t freq = 0;
        if (eq_get_param_locked(h, EQ_PARAM_CENTER_FREQ, b, &freq, sizeof(int32_t))) {
            g_center_freq[b] = freq;
        }
    }
    ALOGI("band info: count=%d freqs=%d,%d,%d,%d,%d", g_band_count, g_center_freq[0],
          g_center_freq[1], g_center_freq[2], g_center_freq[3], g_center_freq[4]);
}

/* Day toan bo band level trong state xuong effect cua stream */
void apply_band_levels_locked(EqStream &es) {
    if (!es.handle) return;
    const int count = (g_band_count > 0) ? g_band_count : kMaxBands;
    int applied = 0;
    for (int b = 0; b < count; ++b) {
        int32_t level = g_band_level[b];
        if (level < kMinBandLevel) level = kMinBandLevel;
        if (level > kMaxBandLevel) level = kMaxBandLevel;
        if (eq_set_band_level_locked(es.handle, b, static_cast<int16_t>(level))) {
            ++applied;
        }
    }
    if (applied > 0) {
        ALOGI("apply_band_level bands=%d sends=%d", count, applied);
    }
}

void build_effects_locked(EqStream &es) {
    const int slot = create_effect_locked(es);
    es.enabled = (slot >= 0);
    if (es.enabled) {
        update_band_info_locked(es);
        apply_band_levels_locked(es);
        es.bandDirty = false;
        ALOGI("GameEQ Available. type=%d, slot=%d", static_cast<int>(es.streamType), slot + 1);
    } else {
        ALOGI("GameEQ Unavailable. type=%d, flag=%x", static_cast<int>(es.streamType), 0);
    }
}

void destroy_effects_locked(EqStream &es) {
    if (es.handle) {
        const int slot = es.slot;
        release_effect_locked((slot >= 0 && slot < 4) ? slot : 0, es.handle);
        if (slot >= 0 && slot < 4) {
            g_slot_in_use[slot] = false;
        }
        es.handle = nullptr;
    }
    es.slot = -1;
    es.enabled = false;
    es.bandDirty = false;
    es.pcmIn.clear();
    es.pcmOut.clear();
}

void refresh_streams_locked() {
    const bool run = game_eq_should_run_locked();
    for (EqStream &es : g_streams) {
        if (run && !es.enabled) {
            if (eq_format_supported(es)) {
                build_effects_locked(es);
            }
        } else if (!run && es.enabled) {
            destroy_effects_locked(es);
        }
    }
}

EqStream *find_stream_locked(Stream *s) {
    for (EqStream &es : g_streams) {
        if (es.stream == s) return &es;
    }
    return nullptr;
}

}  // namespace

void sony_game_eq_init(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_created = true;
    ALOGI("initialized (somc_eq_enable=%d)", game_eq_enabled_locked() ? 1 : 0);
}

void sony_game_eq_deinit(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    for (EqStream &es : g_streams) destroy_effects_locked(es);
    g_streams.clear();
    memset(g_slot_in_use, 0, sizeof(g_slot_in_use));
    g_created = false;
    ALOGI("deinitialized");
}

void sony_game_eq_dump(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    ALOGI("dump: enabled=%d streams=%zu", game_eq_enabled_locked() ? 1 : 0,
          g_streams.size());
    for (const EqStream &es : g_streams) {
        ALOGI("  stream=%p sr=%u ch=%u bw=%u fmt=0x%x active=%d writes=%llu", es.stream,
              es.sampleRate, es.channels, es.bitWidth, static_cast<unsigned>(es.fmt),
              es.enabled ? 1 : 0, static_cast<unsigned long long>(es.writeCount));
    }
}

int sony_game_eq_init_check(void) {
    if (!sony_wind_nr_get_game_enhancer_active()) {
        return -1; /* khong phai app game -> khong ap dung dolby for game */
    }
    std::lock_guard<std::mutex> lock(g_lock);
    const bool on = game_eq_enabled_locked();
    ALOGI("is_game_eq_enabled: %d", on ? 1 : 0);
    return on ? 0 : -1;
}

void sony_game_eq_stream_open(Stream *s) {
    if (!s) return;
    struct pal_stream_attributes a = {};
    if (s->getStreamAttributes(&a) != 0) return;
    if (a.direction != PAL_AUDIO_OUTPUT) return;
    if (!eq_stream_type_supported(a.type)) return;

    std::lock_guard<std::mutex> lock(g_lock);
    if (find_stream_locked(s)) return;

    EqStream es;
    es.stream = s;
    es.streamType = a.type;
    es.sampleRate = a.out_media_config.sample_rate;
    es.channels = a.out_media_config.ch_info.channels;
    es.bitWidth = a.out_media_config.bit_width;
    es.fmt = a.out_media_config.aud_fmt_id;
    es.bytesPerSample = (es.bitWidth > 0) ? (es.bitWidth / 8) : 2;
    g_streams.push_back(es);

    ALOGI("stream_open: stream=%p type=%d sr=%u ch=%u bw=%u fmt=0x%x eq=%d", s,
          static_cast<int>(es.streamType), es.sampleRate, es.channels, es.bitWidth,
          static_cast<unsigned>(es.fmt), game_eq_enabled_locked() ? 1 : 0);
}

void sony_game_eq_stream_start(Stream *s) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    EqStream *es = find_stream_locked(s);
    if (!es) return;

    /* Khong phai app game hoac chua bat Game EQ -> khong tao effect */
    if (!game_eq_should_run_locked()) {
        if (es->enabled) destroy_effects_locked(*es);
        return;
    }
    /* Chi ho tro PCM S16 (buffer goc) va PCM S32 (HAL ha float xuong 32-bit int) */
    if (!eq_format_supported(*es)) {
        if (es->enabled) destroy_effects_locked(*es);
        ALOGW("format khong ho tro: fmt=0x%x bw=%u sr=%u ch=%u",
              static_cast<unsigned>(es->fmt), es->bitWidth, es->sampleRate, es->channels);
        return;
    }
    if (es->enabled) return;

    build_effects_locked(*es);
}

void sony_game_eq_stream_close(Stream *s) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    for (auto it = g_streams.begin(); it != g_streams.end(); ++it) {
        if (it->stream != s) continue;
        destroy_effects_locked(*it);
        ALOGI("stream_close: stream=%p writes=%llu", s,
              static_cast<unsigned long long>(it->writeCount));
        g_streams.erase(it);
        return;
    }
}

size_t sony_game_eq_stream_pcm_write(Stream *s, void *buf, size_t bytes) {
    if (!s || !buf || bytes == 0) return 0;

    std::lock_guard<std::mutex> lock(g_lock);
    EqStream *es = find_stream_locked(s);
    if (!es || !es->enabled || !es->handle) return 0;

    /* Kiem tra lai trang thai: app game hoac cong tac co the tat giua 2 buffer */
    if (!game_eq_should_run_locked()) {
        destroy_effects_locked(*es);
        return 0;
    }
    if (!eq_format_supported(*es)) return 0;
    if (es->bytesPerSample == 0 || (bytes % es->bytesPerSample) != 0) return 0;

    const size_t samples = bytes / es->bytesPerSample;
    if (samples == 0) return 0;

    /* LVM chi nhan float: doi PCM -> float, xu ly, roi doi nguoc lai in-place */
    if (es->pcmIn.size() < samples) {
        es->pcmIn.resize(samples);
        es->pcmOut.resize(samples);
    }
    pcm_to_float(*es, buf, samples, es->pcmIn.data());
    memset(es->pcmOut.data(), 0, samples * sizeof(float));

    /* In mau tho mot lan de phan biet buffer goc rong hay loi chuyen doi pcm_to_float */
    if (!es->loggedFirst) {
        int32_t r0 = 0, r1 = 0, r2 = 0, r3 = 0;
        if (es->fmt == PAL_AUDIO_FMT_PCM_S32_LE) {
            const int32_t *raw = static_cast<const int32_t *>(buf);
            if (samples > 0) r0 = raw[0];
            if (samples > 1) r1 = raw[1];
            if (samples > 2) r2 = raw[2];
            if (samples > 3) r3 = raw[3];
        } else {
            const int16_t *raw = static_cast<const int16_t *>(buf);
            if (samples > 0) r0 = raw[0];
            if (samples > 1) r1 = raw[1];
            if (samples > 2) r2 = raw[2];
            if (samples > 3) r3 = raw[3];
        }
        const float in0 = (samples > 0) ? es->pcmIn[0] : 0.0f;
        const float in1 = (samples > 1) ? es->pcmIn[1] : 0.0f;
        ALOGI("pcm_probe: bytes=%zu samples=%zu raw0=%d raw1=%d raw2=%d raw3=%d "
              "in0=%.6f in1=%.6f",
              bytes, samples, r0, r1, r2, r3, in0, in1);
    }

    /* Ap band level tren audio thread theo co dirty nhu libar-pal 1VII */
    if (es->bandDirty) {
        apply_band_levels_locked(*es);
        set_volume_unity_locked(es->slot, es->handle);
        es->bandDirty = false;
    }

    const size_t frames = samples / es->channels;
    if (frames == 0) return 0;
    audio_buffer_t in = {};
    in.frameCount = frames;
    in.f32 = es->pcmIn.data();
    audio_buffer_t out = {};
    out.frameCount = frames;
    out.f32 = es->pcmOut.data();
    int ret = (*es->handle)->process(es->handle, &in, &out);

    const float rmsIn = rms_dbfs(es->pcmIn.data(), samples);
    const float rmsOut = rms_dbfs(es->pcmOut.data(), samples);

    if (ret == 0) {
        /* Guard an toan: neu DSP tra ve im lang khi dau vao co tin hieu thi giu buffer goc */
        if (rmsOut < -190.0f && rmsIn > -100.0f) {
            ALOGW("process tra ve im lang: giu buffer goc (rmsIn=%.2f dBFS rmsOut=%.2f dBFS)",
                  rmsIn, rmsOut);
            ++es->writeCount;
            es->loggedFirst = true;
            return bytes;
        }
        float_to_pcm(*es, es->pcmOut.data(), samples, buf);
    } else if (!es->loggedFirst) {
        ALOGW("process that bai ret=%d", ret);
    }

    ++es->writeCount;
    /* Do RMS in/out o cac moc dau va moi 200 buffer */
    const unsigned long long wc = static_cast<unsigned long long>(es->writeCount);
    if (!es->loggedFirst || wc == 5 || wc == 50 || (wc % 200) == 0) {
        ALOGI("pcm_write #%llu: stream=%p frames=%zu sr=%u ch=%u fmt=0x%x ret=%d "
              "rmsIn=%.2f dBFS rmsOut=%.2f dBFS delta=%.2f dB",
              wc, s, frames, es->sampleRate, es->channels, static_cast<unsigned>(es->fmt),
              ret, rmsIn, rmsOut, rmsOut - rmsIn);
        es->loggedFirst = true;
    }
    return bytes;
}

/* Parse chuoi CSV band level (don vi dB, toi da 20 so) va day xuong effect */
void set_band_levels_from_string_locked(const char *csv) {
    if (!csv) return;
    int32_t parsed[kMaxBands] = {};
    int n = 0;
    const char *cur = csv;
    while (cur && *cur && n < kMaxBands) {
        char *end = nullptr;
        long v = strtol(cur, &end, 10);
        if (end == cur) break;
        parsed[n++] = static_cast<int32_t>(v) * kDbToMillibel;
        cur = (*end == ',') ? end + 1 : nullptr;
    }
    if (n == 0) return;

    for (int i = 0; i < kMaxBands; ++i) {
        int32_t lv = (i < n) ? parsed[i] : 0;
        if (lv < kMinBandLevel) lv = kMinBandLevel;
        if (lv > kMaxBandLevel) lv = kMaxBandLevel;
        g_band_level[i] = lv;
    }
    ALOGI("set_band_level n=%d first=%d,%d,%d,%d,%d (millibel)", n, g_band_level[0],
          g_band_level[1], g_band_level[2], g_band_level[3], g_band_level[4]);

    for (EqStream &es : g_streams) {
        if (es.enabled) es.bandDirty = true;
    }
}

int sony_game_eq_set_param(void *parms) {
    if (!parms) return 0;
    auto *p = static_cast<struct str_parms *>(parms);
    int val = 0;
    char csv[256] = {};
    bool stateChanged = false;

    std::lock_guard<std::mutex> lock(g_lock);

    /* Band level gui rieng, khong return som de xu ly du cac key trong cung 1 lenh */
    if (str_parms_get_str(p, "somc_eq_set_bandlevel", csv, sizeof(csv)) >= 0) {
        set_band_levels_from_string_locked(csv);
    }

    if (str_parms_get_int(p, "somc_game_audio_active", &val) >= 0) {
        g_game_audio_active = (val != 0);
        ALOGI("somc_game_audio_active %d", g_game_audio_active ? 1 : 0);
        stateChanged = true;
    }

    if (str_parms_get_int(p, "game_enhancer_active", &val) >= 0) {
        g_game_enhancer_flag = (val != 0);
        ALOGI("game_enhancer_active %d", g_game_enhancer_flag ? 1 : 0);
        stateChanged = true;
    }

    /* somc_eq_enable do SonyDolbyExt giu; o day chi phan ung voi thay doi */
    if (str_parms_get_int(p, "somc_eq_enable", &val) >= 0) {
        ALOGI("somc_eq_enable %d", val);
        stateChanged = true;
    }

    if (stateChanged) {
        refresh_streams_locked();
    }
    return 0;
}

int sony_game_eq_get_param(void *q, void *r) {
    if (!q || !r) return 0;
    auto *query = static_cast<struct str_parms *>(q);
    auto *reply = static_cast<struct str_parms *>(r);

    std::lock_guard<std::mutex> lock(g_lock);
    char val[256] = {};

    if (str_parms_get_str(query, "somc_game_audio_active", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc_game_audio_active", g_game_audio_active ? 1 : 0);
    }
    /* somc_eq_feature: 1 = thiet bi co Game EQ (giong stock) */
    if (str_parms_get_str(query, "somc_eq_feature", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc_eq_feature", 1);
    }
    if (str_parms_get_str(query, "somc_eq_is_enabled", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc_eq_is_enabled", game_eq_enabled_locked() ? 1 : 0);
    }
    if (str_parms_get_str(query, "somc_eq_get_max_bandnum", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc_eq_get_max_bandnum", kMaxBands);
    }
    if (str_parms_get_str(query, "somc_eq_get_max_bandlevel", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc_eq_get_max_bandlevel", kMaxBandLevel / kDbToMillibel);
    }
    if (str_parms_get_str(query, "somc_eq_get_min_bandlevel", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc_eq_get_min_bandlevel", kMinBandLevel / kDbToMillibel);
    }
    if (str_parms_get_str(query, "somc_eq_get_bandnum", val, sizeof(val)) >= 0) {
        /* Chua co effect nao song thi tra so band DSP da biet, khong bia */
        str_parms_add_int(reply, "somc_eq_get_bandnum", g_band_count);
    }
    if (str_parms_get_str(query, "somc_eq_get_centerfreq", val, sizeof(val)) >= 0) {
        char out[256] = {};
        size_t used = 0;
        for (int i = 0; i < g_band_count && used + 12 < sizeof(out); ++i) {
            int wrote = snprintf(out + used, sizeof(out) - used, (i == 0) ? "%d" : ",%d",
                                 g_center_freq[i]);
            if (wrote <= 0) break;
            used += static_cast<size_t>(wrote);
        }
        str_parms_add_str(reply, "somc_eq_get_centerfreq", out);
    }
    if (str_parms_get_str(query, "somc_eq_get_bandlevel", val, sizeof(val)) >= 0) {
        char out[512] = {};
        size_t used = 0;
        for (int i = 0; i < g_band_count && used + 12 < sizeof(out); ++i) {
            int wrote = snprintf(out + used, sizeof(out) - used, (i == 0) ? "%d" : ",%d",
                                 g_band_level[i] / kDbToMillibel);
            if (wrote <= 0) break;
            used += static_cast<size_t>(wrote);
        }
        str_parms_add_str(reply, "somc_eq_get_bandlevel", out);
    }
    return 0;
}

#endif /* SONYGAMEEQ_EXT */
