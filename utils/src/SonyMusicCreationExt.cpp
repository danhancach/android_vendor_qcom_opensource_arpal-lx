/*
 * Music Creation cho QTI PAL theo cau truc 1VII.
 *
 * Che do nay bat codec loopback de app thu (voice recorder, camera) nghe
 * tin hieu goc, dong thoi dat EQ/reverb monitoring qua mixer IIR cua codec.
 * Blob 1VII con goi EffectCreate cho game_eq; phan do thuoc P1 game_eq (chua mo),
 * o day giu dung duong mixer + state de khong phu thuoc effect lib.
 */

#define LOG_TAG "SonyMusicCreation"

#include "SonyMusicCreationExt.h"

#ifdef SONYMUSICCREATION_EXT

#include <cutils/str_parms.h>
#include <errno.h>
#include <log/log.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mutex>
#include <string>
#include <vector>

#include <tinyalsa/asoundlib.h>

#include "PalDefs.h"
#include "ResourceManager.h"

namespace {

constexpr const char *kIirVolumeCtl = "IIR1 INP1 Volume";
constexpr int kMaxBands = 3;
constexpr int kMaxMixerWords = 8;

/* Bo loc biquad peaking cho mot band */
struct Biquad {
    int32_t band = 0;       /* 0 = bass, 1 = treble, ... */
    int32_t mode = 0;       /* 0 = peaking, 1 = shelf */
    uint32_t fs = 48000;
    double f0 = 1000.0;
    double db_gain = 0.0;
    double q = 0.707;
    /* He so da luong tu */
    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
    int32_t q14[kMaxMixerWords] = {};
    int32_t q14_count = 0;
};

std::mutex g_lock;
bool g_initialized = false;
bool g_monitoring_enabled = false;
int32_t g_monitoring_volume = 0;
std::string g_eq_preset;
std::string g_eq_manual;
bool g_reverb_enabled = false;
int32_t g_reverb_volume = 0;
std::string g_reverb_preset;
int32_t g_current_mode = 0;
bool g_codec_loopback_on = false;

Biquad g_bands[kMaxBands];
int32_t g_band_count = 0;

const char *kReverbPresets[] = {
    "reverb_m", "reverb_l", "reverb_dark_s", "reverb_dark_m",
    "reverb_dark_l", "small room", "medium room",
};

/* ---------- biquad ---------- */

void compute_peaking(Biquad &bq) {
    if (bq.fs == 0) bq.fs = 48000;
    const double pi = 3.14159265358979323846;
    double A = pow(10.0, bq.db_gain / 40.0);
    double w0 = 2.0 * pi * bq.f0 / static_cast<double>(bq.fs);
    double alpha = sin(w0) / (2.0 * bq.q);
    double cosw0 = cos(w0);

    double a0 = 1.0 + alpha / A;
    bq.b0 = (1.0 + alpha * A) / a0;
    bq.b1 = (-2.0 * cosw0) / a0;
    bq.b2 = (1.0 - alpha * A) / a0;
    bq.a1 = (-2.0 * cosw0) / a0;
    bq.a2 = (1.0 - alpha / A) / a0;

    ALOGI("input: band:%d, mode:%d, fs:%u, f0:%d, dBGain:%f, q:%f",
          bq.band, bq.mode, bq.fs, static_cast<int>(bq.f0), bq.db_gain, bq.q);
    ALOGI("output: b0:%f,b1:%f,b2:%f,a1:%f,a2:%f",
          bq.b0, bq.b1, bq.b2, bq.a1, bq.a2);

    /* Dong goi Q14 cho mixer: 8 word = {b0,b1,b2,a1,a2,0,0,0} */
    bq.q14[0] = static_cast<int32_t>(bq.b0 * 16384.0);
    bq.q14[1] = static_cast<int32_t>(bq.b1 * 16384.0);
    bq.q14[2] = static_cast<int32_t>(bq.b2 * 16384.0);
    bq.q14[3] = static_cast<int32_t>(bq.a1 * 16384.0);
    bq.q14[4] = static_cast<int32_t>(bq.a2 * 16384.0);
    for (int i = 5; i < kMaxMixerWords; ++i) bq.q14[i] = 0;
    bq.q14_count = kMaxMixerWords;
    ALOGI("mixer for band%d: b0:%d, b1:%d, b2:%d, a1:%d, a2:%d", bq.band,
          bq.q14[0], bq.q14[1], bq.q14[2], bq.q14[3], bq.q14[4]);
}

/* Day he so xuong mixer cua codec; khong co mixer thi giu state (khong crash) */
int apply_band_to_mixer_locked(int band_index) {
    if (band_index < 0 || band_index >= g_band_count) return -EINVAL;
    std::shared_ptr<ResourceManager> rm = ResourceManager::getInstance();
    if (!rm) {
        ALOGW("%s: no audio route found", __func__);
        return -ENODEV;
    }
    int card = rm->getHwSndCard();
    if (card < 0) {
        ALOGW("%s: no audio route found", __func__);
        return -ENODEV;
    }
    struct mixer *mixer = mixer_open(card);
    if (!mixer) {
        ALOGW("%s: no audio mixer found", __func__);
        return -ENODEV;
    }
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(mixer, kIirVolumeCtl);
    if (!ctl) {
        ALOGW("%s: Could not get ctl for mixer cmd - %s", __func__, kIirVolumeCtl);
        mixer_close(mixer);
        return -ENOENT;
    }
    Biquad &bq = g_bands[band_index];
    int ret = mixer_ctl_set_array(ctl, bq.q14,
                                  static_cast<size_t>(bq.q14_count) * sizeof(int32_t));
    mixer_close(mixer);
    if (ret != 0) {
        ALOGW("%s: mixer set array loi %d", __func__, ret);
    }
    return ret;
}

/* ---------- IIR volume cho monitoring ---------- */

void set_codec_loopback_volume_locked(int32_t volume) {
    std::shared_ptr<ResourceManager> rm = ResourceManager::getInstance();
    if (!rm) {
        ALOGW("%s: no audio route found", __func__);
        return;
    }
    int card = rm->getHwSndCard();
    if (card < 0) {
        ALOGW("%s: no audio route found", __func__);
        return;
    }
    struct mixer *mixer = mixer_open(card);
    if (!mixer) {
        ALOGW("%s: no audio mixer found", __func__);
        return;
    }
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(mixer, kIirVolumeCtl);
    if (!ctl) {
        ALOGW("%s: Could not get ctl for mixer cmd - %s", __func__, kIirVolumeCtl);
        mixer_close(mixer);
        return;
    }
    int ret = mixer_ctl_set_value(ctl, 0, volume);
    mixer_close(mixer);
    if (ret == 0) {
        ALOGI("%s: IIR vol set to %d", __func__, volume);
    } else {
        ALOGW("%s: IIR vol set loi %d", __func__, ret);
    }
}

/* ---------- parse EQ manual ---------- */

/* Dinh dang: "band,mode,f0,dBGain,qFactor" x 3, ngan bang dau phay */
int parse_manual_eq_locked(const char *text) {
    if (!text || !text[0]) return -EINVAL;
    char copy[512] = {};
    strncpy(copy, text, sizeof(copy) - 1);
    int band_index = 0;
    char *saveptr = nullptr;
    char *tok = strtok_r(copy, ",", &saveptr);
    while (tok && band_index < kMaxBands) {
        /* moi band gom 5 truong: type, mode, f0, gain, q */
        char type[32] = {};
        int mode = 0;
        int f0 = 0;
        double gain = 0.0;
        double q = 0.707;
        int n = sscanf(tok, "%31[^,],%d,%d,%lf,%lf", type, &mode, &f0, &gain, &q);
        if (n >= 4) {
            Biquad &bq = g_bands[band_index];
            bq.band = band_index;
            bq.mode = mode;
            bq.f0 = static_cast<double>(f0);
            bq.db_gain = gain;
            bq.q = (n >= 5 && q > 0.0) ? q : 0.707;
            ALOGI("%s: iir local value for band :%d - mode:%s, f0:%d, dBGain:%f, qFactor:%f",
                  __func__, band_index, type, f0, gain, bq.q);
            compute_peaking(bq);
            ++band_index;
        } else {
            ALOGW("%s: iir type is not proper, use band with gain 0:%s", __func__, tok);
        }
        tok = strtok_r(nullptr, ",", &saveptr);
    }
    g_band_count = band_index;
    return g_band_count;
}

}  // namespace

void sony_music_creation_init(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_initialized) return;
    g_initialized = true;
    g_band_count = 0;
    g_current_mode = 0;
    g_monitoring_enabled = false;
    g_monitoring_volume = 0;
    g_reverb_enabled = false;
    g_reverb_volume = 0;
    g_codec_loopback_on = false;
    ALOGI("%s: initialized", __func__);
}

void sony_music_creation_deinit(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_initialized) return;
    g_band_count = 0;
    g_initialized = false;
    ALOGI("%s: deinit", __func__);
}

void sony_music_creation_device_connect(pal_device_id_t dev_id) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (dev_id != PAL_DEVICE_OUT_SPEAKER && dev_id != PAL_DEVICE_OUT_WIRED_HEADSET &&
        dev_id != PAL_DEVICE_OUT_WIRED_HEADPHONE) {
        return;
    }
    /* Ket noi thiet bi: ap lai EQ da cau hinh cho mode hien tai */
    for (int i = 0; i < g_band_count; ++i) {
        apply_band_to_mixer_locked(i);
    }
    ALOGI("%s: device %d connected (bands=%d)", __func__, dev_id, g_band_count);
}

void sony_music_creation_device_disconnect(pal_device_id_t dev_id) {
    std::lock_guard<std::mutex> lock(g_lock);
    ALOGI("%s: device %d disconnected", __func__, dev_id);
}

void sony_music_creation_set_mode(int mode) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_current_mode == mode) return;
    g_current_mode = mode;
    bool want_loopback = (mode != 0);
    if (want_loopback != g_codec_loopback_on) {
        g_codec_loopback_on = want_loopback;
        ALOGI("%s: %s codec loopback since mode is %d", __func__,
              want_loopback ? "enable" : "disable", mode);
    }
    if (!want_loopback) {
        /* Tat monitoring: ha IIR ve 0 de khong con xu ly */
        set_codec_loopback_volume_locked(0);
        return;
    }
    set_codec_loopback_volume_locked(g_monitoring_volume);
    for (int i = 0; i < g_band_count; ++i) {
        apply_band_to_mixer_locked(i);
    }
}

int sony_music_creation_is_active(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return (g_current_mode != 0 && g_monitoring_enabled) ? 1 : 0;
}

int sony_music_creation_set_param(void *p) {
    if (!p) return 0;
    auto *parms = static_cast<struct str_parms *>(p);
    std::lock_guard<std::mutex> lock(g_lock);

    char buf[512] = {};
    int val = 0;
    int len = 0;

    if (str_parms_get_int(parms, "somc-monitoring-enable", &val) >= 0) {
        g_monitoring_enabled = (val != 0);
        ALOGI("%s: somc-monitoring-enable: %d", __func__, g_monitoring_enabled ? 1 : 0);
    }

    if (str_parms_get_int(parms, "somc-monitoring-volume", &val) >= 0) {
        g_monitoring_volume = val;
        ALOGI("%s: somc-monitoring-volume: %d", __func__, val);
        if (g_monitoring_enabled) {
            set_codec_loopback_volume_locked(val);
        }
    }

    len = str_parms_get_str(parms, "somc-monitoring-eq-preset", buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        g_eq_preset = buf;
        ALOGI("%s: somc-monitoring-eq-preset: %s", __func__, g_eq_preset.c_str());
    }

    len = str_parms_get_str(parms, "somc-monitoring-eq-manual", buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        g_eq_manual = buf;
        ALOGI("%s: somc-monitoring-eq-manual: %s", __func__, g_eq_manual.c_str());
        int bands = parse_manual_eq_locked(buf);
        if (bands > 0) {
            ALOGI("%s: set somc-monitoring-eq-manual: %s", __func__, g_eq_manual.c_str());
            for (int i = 0; i < g_band_count; ++i) {
                apply_band_to_mixer_locked(i);
            }
        }
    }

    if (str_parms_get_int(parms, "somc-monitoring-reverb-enable", &val) >= 0) {
        g_reverb_enabled = (val != 0);
        ALOGI("%s: somc-monitoring-reverb-enable: %d", __func__,
              g_reverb_enabled ? 1 : 0);
    }
    if (str_parms_get_int(parms, "somc-monitoring-reverb-volume", &val) >= 0) {
        g_reverb_volume = val;
        ALOGI("%s: somc-monitoring-reverb-volume: %d", __func__, val);
    }
    if (str_parms_get_int(parms, "somc-monitoring-reverb-reset", &val) >= 0) {
        ALOGI("%s: somc-monitoring-reverb-reset: %d", __func__, val);
        g_reverb_volume = 0;
    }
    len = str_parms_get_str(parms, "somc-monitoring-reverb-preset", buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        g_reverb_preset = buf;
        bool known = false;
        for (const char *preset : kReverbPresets) {
            if (g_reverb_preset == preset) {
                known = true;
                break;
            }
        }
        if (!known) {
            ALOGW("%s: reverb preset khong biet: %s", __func__, g_reverb_preset.c_str());
        }
    }

    return 0;
}

int sony_music_creation_get_param(void *q, void *r) {
    if (!q || !r) return 0;
    auto *query = static_cast<struct str_parms *>(q);
    auto *reply = static_cast<struct str_parms *>(r);
    std::lock_guard<std::mutex> lock(g_lock);

    char val[256] = {};

    if (str_parms_get_str(query, "somc-monitoring-enable", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc-monitoring-enable", g_monitoring_enabled ? 1 : 0);
    }
    if (str_parms_get_str(query, "somc-monitoring-volume", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc-monitoring-volume", g_monitoring_volume);
    }
    if (str_parms_get_str(query, "somc-monitoring-eq-preset", val, sizeof(val)) >= 0) {
        str_parms_add_str(reply, "somc-monitoring-eq-preset", g_eq_preset.c_str());
    }
    if (str_parms_get_str(query, "somc-monitoring-eq-manual", val, sizeof(val)) >= 0) {
        str_parms_add_str(reply, "somc-monitoring-eq-manual", g_eq_manual.c_str());
    }
    if (str_parms_get_str(query, "somc-monitoring-reverb-enable", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc-monitoring-reverb-enable",
                          g_reverb_enabled ? 1 : 0);
    }
    if (str_parms_get_str(query, "somc-monitoring-reverb-volume", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc-monitoring-reverb-volume", g_reverb_volume);
    }
    if (str_parms_get_str(query, "somc-monitoring-reverb-preset", val, sizeof(val)) >= 0) {
        str_parms_add_str(reply, "somc-monitoring-reverb-preset", g_reverb_preset.c_str());
    }
    if (str_parms_get_str(query, "music_creation_mode", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "music_creation_mode", g_current_mode);
    }
    return 0;
}

#endif /* SONYMUSICCREATION_EXT */
