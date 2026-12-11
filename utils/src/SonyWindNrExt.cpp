/*
 * Quan ly trang thai Wind NR (wind_nr_enabled, game_enhancer_active,
 * luu theo user_id tai /data/vendor/audio/wind_nr_params_%d) va theo doi
 * stream input trong QTI PAL.
 */

#define LOG_TAG "SonyWindNR"

#include "SonyWindNrExt.h"

#ifdef SONYDSEE_EXT

#include <cutils/str_parms.h>
#include <errno.h>
#include <log/log.h>
#include <mutex>
#include <stdio.h>
#include <unistd.h>
#include <vector>

#include "Stream.h"

namespace {

constexpr const char *kParamFileFmt = "/data/vendor/audio/wind_nr_params_%u";

struct WindNrStreamIn {
    Stream *stream = nullptr;
    bool dnnr_active = false;
};

std::mutex g_lock;
bool g_initialized = false;
bool g_wind_nr_enabled = false;
bool g_game_enhancer_active = false;
uint32_t g_user_id = 0;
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

void ensure_init_locked() {
    if (!g_initialized) {
        load_parameters_locked(g_user_id);
        g_initialized = true;
    }
}

WindNrStreamIn *find_stream_locked(Stream *s) {
    for (auto &item : g_streams) {
        if (item.stream == s) return &item;
    }
    return nullptr;
}

}  // namespace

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
                ALOGI("wind_nr_set_parameters: update wind_nr_data->wind_nr_enabled to %d",
                      g_wind_nr_enabled ? 1 : 0);
            }
        } else {
            ALOGE("wind_nr_set_parameters: wind_nr_enabled invalid state %d", val);
        }
    }
    if (str_parms_get_int(parms, "game_enhancer_active", &val) >= 0) {
        g_game_enhancer_active = (val == 1);
    }
    return 0;
}

int sony_wind_nr_get_param(void *q, void *r) {
    if (!q || !r) return 0;
    auto *query = static_cast<struct str_parms *>(q);
    auto *reply = static_cast<struct str_parms *>(r);
    std::lock_guard<std::mutex> lock(g_lock);
    ensure_init_locked();

    char val[64] = {};
    if (str_parms_get_str(query, "wind_nr_supported", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "wind_nr_supported", 1);
    }
    if (str_parms_get_str(query, "wind_nr_enabled", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "wind_nr_enabled", g_wind_nr_enabled ? 1 : 0);
    }
    if (str_parms_get_str(query, "game_enhancer_active", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "game_enhancer_active", g_game_enhancer_active ? 1 : 0);
    }
    return 0;
}

void sony_wind_nr_stream_open(Stream *s, pal_stream_callback /*cb*/, uint64_t /*cookie*/) {
    if (!s) return;
    struct pal_stream_attributes a = {};
    if (s->getStreamAttributes(&a) != 0 || a.direction != PAL_AUDIO_INPUT) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_lock);
    ensure_init_locked();
    if (!find_stream_locked(s)) {
        g_streams.push_back({s, false});
    }
    ALOGI("wind_nr_stream_in_open: + stream=%p enabled=%d game=%d",
          s, g_wind_nr_enabled ? 1 : 0, g_game_enhancer_active ? 1 : 0);
}

void sony_wind_nr_stream_close(Stream *s) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    for (auto it = g_streams.begin(); it != g_streams.end(); ++it) {
        if (it->stream == s) {
            ALOGI("wind_nr_stream_in_close: stream=%p", s);
            g_streams.erase(it);
            return;
        }
    }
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

bool sony_wind_nr_get_enabled() {
    std::lock_guard<std::mutex> lock(g_lock);
    ensure_init_locked();
    return g_wind_nr_enabled;
}

#endif /* SONYDSEE_EXT */
