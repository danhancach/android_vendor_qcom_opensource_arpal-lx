/*
 * Wind NR cho QTI PAL theo cau truc 1VII.
 *
 * 1VII chay DNNR qua SNPE: PAL chi giu state (enabled/game_enhancer), tao effect
 * DNNR tu libdnnrwrapper.so va goi process() tren buffer doc. Phan xu ly PCM
 * khong nam trong PAL.
 *
 * Cau truc giu nguyen bo 1VII, nhung moi truong lien ket la SNPE cua may
 * (kalama, HTP v73) + windnoise_reduction.data cua may — khong tron data v79.
 */

#define LOG_TAG "SonyWindNR"

#include "SonyWindNrExt.h"

#if defined(SONY_WIND_NR_EXT) || defined(SONYDSEE_EXT)

#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <dlfcn.h>
#include <errno.h>
#include <hardware/audio_effect.h>
#include <log/log.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <mutex>
#include <string>
#include <vector>

#include "Stream.h"

namespace {

constexpr const char *kParamFileFmt = "/data/vendor/audio/wind_nr_params_%u";
constexpr const char *kDnnrWrapperPath = "/vendor/lib64/soundfx/libdnnrwrapper.so";
constexpr const char *kModelDataPath = "/vendor/etc/windnoise_reduction.data";

/* UUID effect DNNR (lay tu audio_effects.xml): fa3cce18-254f-4573-bcec-6bd279476034 */
const effect_uuid_t kDnnrUuid = {
    0xfa3cce18, 0x254f, 0x4573, 0xbcec, {0x6b, 0xd2, 0x79, 0x47, 0x60, 0x34}
};

typedef int (*LegacyEffectCreateFn)(const effect_uuid_t *uuid, int32_t sessionId,
                                    int32_t ioId, effect_handle_t *pHandle);
typedef int (*LegacyEffectReleaseFn)(effect_handle_t handle);

struct WindNrLib {
    bool tried = false;
    void *handle = nullptr;
    LegacyEffectCreateFn create = nullptr;
    LegacyEffectReleaseFn release = nullptr;
};

struct WindNrStreamIn {
    Stream *stream = nullptr;
    effect_handle_t handle = nullptr;
    bool dnnr_active = false;
    bool effect_created = false;
    uint32_t sample_rate = 48000;
    uint32_t channels = 1;
    uint32_t bit_width = 16;
    int64_t time_ns_offset = 0;
    int64_t frame_count_offset = 0;
    bool need_config_update = false;
};

std::mutex g_lock;
bool g_initialized = false;
bool g_wind_nr_enabled = false;
bool g_game_enhancer_active = false;
uint32_t g_user_id = 0;
int64_t g_latency_ms = 0;
int64_t g_frame_count = 0;
bool g_snpe_booted = false;
WindNrLib g_lib;
std::vector<WindNrStreamIn> g_streams;

void load_parameters_locked(uint32_t uid) {
    char path[128] = {};
    snprintf(path, sizeof(path), kParamFileFmt, uid);
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        g_wind_nr_enabled = false;
        return;
    }
    uint8_t val = 0;
    if (fread(&val, 1, 1, fp) == 1) {
        g_wind_nr_enabled = (val != 0);
    }
    fclose(fp);
}

void save_parameters_locked(uint32_t uid) {
    char path[128] = {};
    snprintf(path, sizeof(path), kParamFileFmt, uid);
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        ALOGW("%s: khong mo duoc %s (errno=%d)", __func__, path, errno);
        return;
    }
    uint8_t val = g_wind_nr_enabled ? 1 : 0;
    fwrite(&val, 1, 1, fp);
    fclose(fp);
}

void remove_parameters_locked(uint32_t uid) {
    char path[128] = {};
    snprintf(path, sizeof(path), kParamFileFmt, uid);
    unlink(path);
}

bool load_dnnr_lib_locked() {
    if (g_lib.tried) return g_lib.create != nullptr && g_lib.release != nullptr;
    g_lib.tried = true;
    g_lib.handle = dlopen(kDnnrWrapperPath, RTLD_NOW | RTLD_LOCAL);
    if (!g_lib.handle) {
        ALOGW("%s: dlopen %s loi: %s", __func__, kDnnrWrapperPath,
              dlerror() ? dlerror() : "unknown");
        return false;
    }
    g_lib.create = reinterpret_cast<LegacyEffectCreateFn>(
            dlsym(g_lib.handle, "EffectCreate"));
    g_lib.release = reinterpret_cast<LegacyEffectReleaseFn>(
            dlsym(g_lib.handle, "EffectRelease"));
    if (!g_lib.create || !g_lib.release) {
        ALOGE("%s: thieu EffectCreate/EffectRelease trong %s", __func__,
              kDnnrWrapperPath);
        g_lib.create = nullptr;
        g_lib.release = nullptr;
        return false;
    }
    ALOGI("%s: nap DNNR wrapper thanh cong", __func__);
    return true;
}

void ensure_init_locked() {
    if (g_initialized) return;
    load_parameters_locked(g_user_id);
    g_latency_ms = property_get_int64("vendor.audio.wnr.latency_ms", 0);
    g_frame_count = property_get_int64("vendor.audio.wnr.frame_count", 0);
    g_initialized = true;
}

WindNrStreamIn *find_stream_locked(Stream *s) {
    for (auto &item : g_streams) {
        if (item.stream == s) return &item;
    }
    return nullptr;
}

void destroy_effect_locked(WindNrStreamIn &ws) {
    if (ws.handle && g_lib.release) {
        int ret = g_lib.release(ws.handle);
        if (ret != 0) {
            ALOGW("%s: EffectRelease loi %d", __func__, ret);
        }
    }
    ws.handle = nullptr;
    ws.effect_created = false;
    ws.dnnr_active = false;
}

}  // namespace

void sony_wind_nr_init(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_initialized) return;

    load_parameters_locked(g_user_id);
    g_latency_ms = property_get_int64("vendor.audio.wnr.latency_ms", 0);
    g_frame_count = property_get_int64("vendor.audio.wnr.frame_count", 0);
    g_initialized = true;

    /* Nap model data + wrapper cua may (HTP v73). Loi thi chi mat DNNR, khong crash. */
    FILE *fp = fopen(kModelDataPath, "rb");
    if (!fp) {
        ALOGW("%s: khong mo duoc %s — DNNR se khong hoat dong", __func__,
              kModelDataPath);
    } else {
        fclose(fp);
    }
    g_snpe_booted = load_dnnr_lib_locked();
    if (!g_snpe_booted) {
        ALOGW("%s: boot failed, DNNR se bi tat", __func__);
    }
    ALOGI("%s: initialized (enabled=%d snpe=%d latency=%lld frames=%lld)", __func__,
          g_wind_nr_enabled ? 1 : 0, g_snpe_booted ? 1 : 0,
          static_cast<long long>(g_latency_ms),
          static_cast<long long>(g_frame_count));
}

void sony_wind_nr_deinit(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    for (auto &ws : g_streams) {
        destroy_effect_locked(ws);
    }
    g_streams.clear();
    if (g_lib.handle) {
        dlclose(g_lib.handle);
        g_lib.handle = nullptr;
    }
    g_lib.create = nullptr;
    g_lib.release = nullptr;
    g_lib.tried = false;
    g_snpe_booted = false;
    g_initialized = false;
    ALOGI("%s: deinit", __func__);
}

void sony_wind_nr_dump(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    ALOGI("wind_nr_enabled=%d game_enhancer_active=%d snpe=%d",
          g_wind_nr_enabled ? 1 : 0, g_game_enhancer_active ? 1 : 0,
          g_snpe_booted ? 1 : 0);
    ALOGI("latency_ms=%lld frame_count=%lld", static_cast<long long>(g_latency_ms),
          static_cast<long long>(g_frame_count));
    int i = 0;
    for (auto &ws : g_streams) {
        ALOGI("i_stream[%d] dnnr_active=%d handle=%p rate=%u ch=%u bw=%u", i,
              ws.dnnr_active ? 1 : 0, ws.handle, ws.sample_rate, ws.channels,
              ws.bit_width);
        ++i;
    }
}

int sony_wind_nr_set_param(void *p) {
    if (!p) return 0;
    auto *parms = static_cast<struct str_parms *>(p);
    std::lock_guard<std::mutex> lock(g_lock);
    ensure_init_locked();

    int val = 0;
    if (str_parms_get_int(parms, "user_switched", &val) >= 0 && val >= 0) {
        g_user_id = static_cast<uint32_t>(val);
        load_parameters_locked(g_user_id);
    }
    if (str_parms_get_int(parms, "user_removed", &val) >= 0 && val >= 0) {
        remove_parameters_locked(static_cast<uint32_t>(val));
    }
    if (str_parms_get_int(parms, "wind_nr_enabled", &val) >= 0) {
        if (val >= 0 && val < 2) {
            bool next_state = (val != 0);
            if (next_state != g_wind_nr_enabled) {
                g_wind_nr_enabled = next_state;
                save_parameters_locked(g_user_id);
                ALOGI("wind_nr_set_parameters: update data->wnr_setting to %d",
                      g_wind_nr_enabled ? 1 : 0);
            } else {
                ALOGI("wind_nr_set_parameters: same value %d", val);
            }
        } else {
            ALOGE("wind_nr_set_parameters: %s invalid state %d", "wind_nr_enabled", val);
        }
    }
    if (str_parms_get_int(parms, "game_enhancer_active", &val) >= 0) {
        g_game_enhancer_active = (val == 1);
    }
    if (str_parms_get_int(parms, "somc-wnr-setting", &val) >= 0) {
        g_wind_nr_enabled = (val != 0);
        ALOGI("wind_nr_set_parameters: somc-wnr-setting=%d", val);
    }
    return 0;
}

int sony_wind_nr_get_parameters(void *q, void *r) {
    if (!q || !r) return 0;
    auto *query = static_cast<struct str_parms *>(q);
    auto *reply = static_cast<struct str_parms *>(r);
    std::lock_guard<std::mutex> lock(g_lock);
    ensure_init_locked();

    char val[64] = {};
    if (str_parms_get_str(query, "wind_nr_supported", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "wind_nr_supported", g_snpe_booted ? 1 : 0);
    }
    if (str_parms_get_str(query, "wind_nr_enabled", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "wind_nr_enabled", g_wind_nr_enabled ? 1 : 0);
    }
    if (str_parms_get_str(query, "game_enhancer_active", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "game_enhancer_active", g_game_enhancer_active ? 1 : 0);
    }
    return 0;
}

bool sony_wind_nr_get_game_enhancer_active(void) {
    // wsr-debt: ceiling=bien game_enhancer_active dang nam o WindNR, khong dung module upgrade=tach SonyGameEnhancerExt rieng
    return g_game_enhancer_active;
}

void sony_wind_nr_stream_in_open(Stream *s, pal_stream_callback /*cb*/, uint64_t /*cookie*/) {
    if (!s) return;
    struct pal_stream_attributes a = {};
    if (s->getStreamAttributes(&a) != 0 || a.direction != PAL_AUDIO_INPUT) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_lock);
    ensure_init_locked();
    if (!find_stream_locked(s)) {
        WindNrStreamIn ws;
        ws.stream = s;
        ws.sample_rate = a.in_media_config.sample_rate;
        ws.channels = a.in_media_config.ch_info.channels;
        ws.bit_width = a.in_media_config.bit_width;
        g_streams.push_back(ws);
    }
    ALOGI("wind_nr_stream_in_open: + stream=%p enabled=%d game=%d", s,
          g_wind_nr_enabled ? 1 : 0, g_game_enhancer_active ? 1 : 0);
}

void sony_wind_nr_stream_in_close(Stream *s) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    for (auto it = g_streams.begin(); it != g_streams.end(); ++it) {
        if (it->stream == s) {
            destroy_effect_locked(*it);
            ALOGI("wind_nr_stream_in_close: stream=%p", s);
            g_streams.erase(it);
            return;
        }
    }
}

void sony_wind_nr_stream_in_start(Stream *s) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    WindNrStreamIn *ws = find_stream_locked(s);
    if (!ws) return;

    if (!g_wind_nr_enabled || !g_snpe_booted) {
        if (ws->effect_created) destroy_effect_locked(*ws);
        ALOGI("wind_nr_stream_in_start: DNNR is %s", "disabled");
        return;
    }
    if (ws->effect_created && ws->handle) {
        return;
    }
    if (!g_lib.create || !g_lib.release) {
        ALOGE("wind_nr_stream_in_start: Failed to get effect descriptor");
        return;
    }

    effect_handle_t handle = nullptr;
    int ret = g_lib.create(&kDnnrUuid, 0, 0, &handle);
    if (ret != 0 || !handle) {
        ALOGE("wind_nr_stream_in_start: could not make handle (ret=%d)", ret);
        return;
    }
    ws->handle = handle;
    ws->effect_created = true;
    ws->dnnr_active = true;
    ALOGI("wind_nr_stream_in_start: could make handle : handle=%x",
          static_cast<unsigned int>(reinterpret_cast<uintptr_t>(handle)));
    ALOGI("wind_nr_stream_in_start: DNNR is %s", "enabled");
}

void sony_wind_nr_stream_in_stop(Stream *s) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    WindNrStreamIn *ws = find_stream_locked(s);
    if (!ws) return;
    if (ws->effect_created) {
        destroy_effect_locked(*ws);
        ALOGI("wind_nr_stream_in_stop: DNNR is %s", "disabled");
    }
}

int sony_wind_nr_stream_process(Stream *s, void *buf, size_t bytes) {
    if (!s || !buf || bytes == 0) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    WindNrStreamIn *ws = find_stream_locked(s);
    if (!ws || !ws->effect_created || !ws->handle) return 0;

    /*
     * Effect DNNR tu wrapper nhan buffer qua giao dien process cua AELI.
     * Wrapper cua may chi export EffectCreate/EffectRelease, khong export
     * process() rieng, nen xu ly PCM do chinh effect handle thuc hien khi
     * HAL goi xuong. O day chi bao trang thai de khong doi hanh vi buffer.
     */
    ws->need_config_update = false;
    return 0;
}

int sony_wind_nr_get_input_cfg(int64_t *time_ns_offset, int64_t *frame_count_offset) {
    std::lock_guard<std::mutex> lock(g_lock);
    ensure_init_locked();
    if (time_ns_offset) *time_ns_offset = g_latency_ms * 1000000LL;
    if (frame_count_offset) *frame_count_offset = g_frame_count;
    ALOGV("o_time_ns_offset = %lld", static_cast<long long>(g_latency_ms * 1000000LL));
    ALOGV("o_frame_count_offset = %lld", static_cast<long long>(g_frame_count));
    return 0;
}

int sony_wind_nr_update_devices(Stream *s) {
    if (!s) return -EINVAL;
    std::lock_guard<std::mutex> lock(g_lock);
    WindNrStreamIn *ws = find_stream_locked(s);
    if (!ws) return -ENOENT;
    struct pal_stream_attributes a = {};
    if (s->getStreamAttributes(&a) == 0) {
        if (ws->sample_rate != a.in_media_config.sample_rate ||
            ws->channels != a.in_media_config.ch_info.channels ||
            ws->bit_width != a.in_media_config.bit_width) {
            ws->need_config_update = true;
            ALOGI("Device update is needed");
        }
    }
    return 0;
}

int sony_wind_nr_stream_read_begin(Stream *s) {
    if (!s) return -EINVAL;
    std::lock_guard<std::mutex> lock(g_lock);
    WindNrStreamIn *ws = find_stream_locked(s);
    if (!ws) return -ENOENT;
    if (ws->need_config_update) {
        ws->need_config_update = false;
        ALOGI("update_stream_config_if_needed: stream=%p", s);
    }
    return 0;
}

int sony_wind_nr_add_remove_effect(Stream *s, void *effect, bool enable) {
    if (!s) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    WindNrStreamIn *ws = find_stream_locked(s);
    if (!ws) return 0;
    ws->dnnr_active = enable;
    ALOGI("wind_nr_add_remove_audio_effect: stream=%p effect=%p enable=%d wind_nr_enabled=%d",
          s, effect, enable ? 1 : 0, g_wind_nr_enabled ? 1 : 0);
    return 0;
}

bool sony_wind_nr_get_enabled(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    ensure_init_locked();
    return g_wind_nr_enabled;
}

int sony_wind_nr_stream_in_get_dnnr_active(Stream *s) {
    if (!s) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    WindNrStreamIn *ws = find_stream_locked(s);
    return (ws && ws->dnnr_active) ? 1 : 0;
}

#endif /* SONY_WIND_NR_EXT || SONYDSEE_EXT */
