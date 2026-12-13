/*
 * 360 Reality Audio / 360 Upmix — phan giu trang thai trong QTI PAL,
 * port theo cau truc libar-pal 1VII.
 *
 * DSP 360 (spatializer + upmix) do AudioFlinger chay qua libtsrspataidl.so /
 * libtsrmspataidl.so. PAL chi can: nhan trang thai tu HAL va phan anh dung
 * thiet bi ra dang dung de app SE hien thi dung upmix_device.
 */

#define LOG_TAG "Sony360Audio"

#include "Sony360AudioExt.h"

#ifdef SONY360_EXT

#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <log/log.h>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "Device.h"
#include "Stream.h"

namespace {

/* Trang thai hieu luc theo cau truc 1VII */
struct Sony360State {
    int32_t upmix_device = 0;        /* mask thiet bi ra dang dung */
    int32_t upmix_personalized = 0;
    int32_t enable_360ra = 0;
    int32_t enable_360ss = 0;
    int32_t effect_upmix_setting = 0;
    int32_t restrict_upmix = 0;
    int32_t mpha_codec_type = 0;
    int32_t mpha_profile_level = 0;
    int32_t mpha_num_objects = 0;
    bool headphone_out = false;      /* dang ra tai nghe */
    bool upmix_processed = false;    /* 360 upmix dang xu ly */
    bool spatial_processed = false;  /* 360RA dang xu ly */
};

std::mutex g_lock;
Sony360State g_state;
std::vector<Stream *> g_out_streams;

constexpr const char *kPropUpmixEffect = "vendor.360ra.effect";

/* Tai nghe: co day, USB, Bluetooth — theo dung nhom stock dung cho upmix */
bool is_headphone_device(pal_device_id_t id) {
    switch (id) {
        case PAL_DEVICE_OUT_WIRED_HEADSET:
        case PAL_DEVICE_OUT_WIRED_HEADPHONE:
        case PAL_DEVICE_OUT_USB_HEADSET:
        case PAL_DEVICE_OUT_USB_DEVICE:
        case PAL_DEVICE_OUT_BLUETOOTH_A2DP:
            return true;
        default:
            return false;
    }
}

/* Tinh lai mask + co bat upmix tu tap thiet bi cua mot stream ra */
void recompute_devices_locked() {
    int32_t mask = 0;
    bool headphone = false;

    for (Stream *s : g_out_streams) {
        if (!s) continue;
        std::vector<std::shared_ptr<Device>> devs;
        if (s->getPalDevices(devs) != 0) continue;
        for (const auto &dev : devs) {
            if (!dev) continue;
            struct pal_device dattr = {};
            if (dev->getDeviceAttributes(&dattr, s) != 0) continue;
            const pal_device_id_t id = dattr.id;
            if (id >= 0 && id < 32) mask |= (1 << id);
            if (is_headphone_device(id)) headphone = true;
        }
    }

    const int32_t setting = g_state.effect_upmix_setting;
    const bool want_upmix = (setting != 0) && headphone && (g_state.restrict_upmix == 0);

    if (mask != g_state.upmix_device || headphone != g_state.headphone_out ||
        want_upmix != g_state.upmix_processed) {
        ALOGI("update_devices: upmix_device=%#x headphone=%d setting=%d restrict=%d upmix=%d",
              mask, headphone ? 1 : 0, setting, g_state.restrict_upmix,
              want_upmix ? 1 : 0);
    }
    g_state.upmix_device = mask;
    g_state.headphone_out = headphone;
    g_state.upmix_processed = want_upmix;

    /* 360RA xu ly khi app bao co noi dung 360 that, khong phu thuoc tai nghe */
    g_state.spatial_processed = (g_state.enable_360ra != 0) && (mask != 0);
}

}  // namespace

void sony_360_audio_init(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_state = Sony360State();
    /* Co hieu ung upmix co san tren may (1 = co) — chi de phan anh trang thai */
    g_state.effect_upmix_setting = property_get_int32(kPropUpmixEffect, 1);
    ALOGI("initialized (upmix_effect=%d enable_360ra=0 enable_360ss=0)",
          g_state.effect_upmix_setting);
}

void sony_360_audio_deinit(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_out_streams.clear();
    g_state = Sony360State();
    ALOGI("deinitialized");
}

void sony_360_audio_dump(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    ALOGI("dump: upmix_device=%#x headphone=%d upmix_processed=%d spatial=%d "
          "personalized=%d mpha_codec=%d profile=%d objects=%d",
          g_state.upmix_device, g_state.headphone_out ? 1 : 0,
          g_state.upmix_processed ? 1 : 0, g_state.spatial_processed ? 1 : 0,
          g_state.upmix_personalized, g_state.mpha_codec_type,
          g_state.mpha_profile_level, g_state.mpha_num_objects);
}

void sony_360_audio_stream_open(Stream *s) {
    if (!s) return;
    struct pal_stream_attributes a = {};
    if (s->getStreamAttributes(&a) != 0) return;
    if (a.direction != PAL_AUDIO_OUTPUT) return;

    std::lock_guard<std::mutex> lock(g_lock);
    for (Stream *cur : g_out_streams) {
        if (cur == s) return;
    }
    g_out_streams.push_back(s);
    recompute_devices_locked();
}

void sony_360_audio_stream_close(Stream *s) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    for (auto it = g_out_streams.begin(); it != g_out_streams.end(); ++it) {
        if (*it == s) {
            g_out_streams.erase(it);
            recompute_devices_locked();
            return;
        }
    }
}

int sony_360_audio_update_devices(Stream *s) {
    (void)s;
    std::lock_guard<std::mutex> lock(g_lock);
    recompute_devices_locked();
    return 0;
}

int sony_360_audio_stream_update_mpha_codec_type(int codec_type) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (codec_type == g_state.mpha_codec_type) return 0;
    g_state.mpha_codec_type = codec_type;
    ALOGI("mpha_codec_type: %d", codec_type);
    return 0;
}

int sony_360_audio_set_param(void *parms) {
    if (!parms) return 0;
    auto *p = static_cast<struct str_parms *>(parms);
    int val = 0;

    std::lock_guard<std::mutex> lock(g_lock);

    if (str_parms_get_int(p, "enable_360ra", &val) >= 0) {
        g_state.enable_360ra = val;
        ALOGI("enable_360ra: %d", val);
    }
    if (str_parms_get_int(p, "enable_360ss", &val) >= 0) {
        g_state.enable_360ss = val;
        ALOGI("enable_360ss: %d", val);
    }
    if (str_parms_get_int(p, "effect_upmix_setting", &val) >= 0) {
        g_state.effect_upmix_setting = val;
        ALOGI("effect_upmix_setting: %d", val);
    }
    if (str_parms_get_int(p, "somc-restrict-upmix", &val) >= 0) {
        g_state.restrict_upmix = val;
        ALOGI("restrict_upmix: %d", val);
    }
    if (str_parms_get_int(p, "upmix_personalized", &val) >= 0) {
        g_state.upmix_personalized = val;
    }
    if (str_parms_get_int(p, "mpha_profile_level", &val) >= 0) {
        g_state.mpha_profile_level = val;
    }
    if (str_parms_get_int(p, "mpha_num_objects", &val) >= 0) {
        g_state.mpha_num_objects = val;
    }

    recompute_devices_locked();
    return 0;
}

int sony_360_audio_get_param(void *q, void *r) {
    if (!q || !r) return 0;
    auto *query = static_cast<struct str_parms *>(q);
    auto *reply = static_cast<struct str_parms *>(r);

    std::lock_guard<std::mutex> lock(g_lock);
    char val[256] = {};

    /* Recount truoc khi tra loi de khong tra so cu sau khi cam/rut tai nghe */
    recompute_devices_locked();

    /* KHONG tra loi 360ra_upmix_headphone / isUpmixSupportedPkg:
     * SonyDseeExt la chu so huu duy nhat hai key nay (tranh 2 noi cung ghi). */
    if (str_parms_get_str(query, "upmix_device", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "upmix_device", g_state.upmix_device);
    }
    if (str_parms_get_str(query, "enable_360ra", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "enable_360ra", g_state.enable_360ra);
    }
    if (str_parms_get_str(query, "enable_360ss", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "enable_360ss", g_state.enable_360ss);
    }
    if (str_parms_get_str(query, "effect_upmix_setting", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "effect_upmix_setting", g_state.effect_upmix_setting);
    }
    if (str_parms_get_str(query, "upmix_personalized", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "upmix_personalized", g_state.upmix_personalized);
    }
    if (str_parms_get_str(query, "mpha_codec_type", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "mpha_codec_type", g_state.mpha_codec_type);
    }
    if (str_parms_get_str(query, "mpha_profile_level", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "mpha_profile_level", g_state.mpha_profile_level);
    }
    if (str_parms_get_str(query, "mpha_num_objects", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "mpha_num_objects", g_state.mpha_num_objects);
    }
    if (str_parms_get_str(query, "is_360ra_processed", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "is_360ra_processed",
                          g_state.spatial_processed ? 1 : 0);
    }
    if (str_parms_get_str(query, "is_upmix_processed", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "is_upmix_processed",
                          g_state.upmix_processed ? 1 : 0);
    }
    return 0;
}

int sony_360_audio_is_360ra_processed(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_state.spatial_processed ? 1 : 0;
}

int sony_360_audio_is_upmix_processed(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_state.upmix_processed ? 1 : 0;
}

int sony_360_audio_get_upmix_enable(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_state.effect_upmix_setting != 0 ? 1 : 0;
}

int sony_360_audio_get_upmix_personalized(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_state.upmix_personalized;
}

int sony_360_audio_get_mpha_codec_type(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_state.mpha_codec_type;
}

int sony_360_audio_get_mpha_box_type(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    char buf[PROPERTY_VALUE_MAX] = {};
    property_get("ro.somc.360ra.box_type", buf, "");
    if (buf[0] == '\0') return 0;
    return atoi(buf);
}

int sony_360_audio_get_is_upmix_supported_pkg(const char *pkg) {
    if (!pkg || pkg[0] == '\0') return 0;
    /* Danh sach app ho tro do SonyDseeExt quan ly; o day chi bao co hieu ung */
    std::lock_guard<std::mutex> lock(g_lock);
    return g_state.effect_upmix_setting != 0 ? 1 : 0;
}

#endif /* SONY360_EXT */
