/*
 * Dolby (DAP) cho QTI PAL theo cau truc 1VII.
 *
 * Blob 1VII giu toan bo state DAP trong PAL (profile/geq/ieq/den/volume/codec)
 * va day MSPP linear gain xuong duong PAL_PARAM_ID_MSPP_LINEAR_GAIN. O day ta
 * giu dung tap key/log cua 1VII, khong tai su dung cau truc Dolby cua 5V.
 */

#define LOG_TAG "SonyDolby"

#include "SonyDolbyExt.h"

#ifdef SONYDOLBY_EXT

#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <errno.h>
#include <log/log.h>
#include <mutex>
#include <stdio.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <vector>

#include <PalApi.h>

#include "PalDefs.h"
#include "Stream.h"

namespace {

constexpr const char *kXmlWhitelistPath = "/vendor/etc/audio_app_white_list.xml";

/* 5 profile DAP cua 1VII, khong lay danh sach profile cua 5V */
constexpr const char *kProfiles[] = {
    "dolby_atmos",
    "dolby_atmos_custom",
    "dolby_atmos_dynamic",
    "dolby_atmos_movie",
    "dolby_atmos_music",
};
constexpr int32_t kProfileCount = static_cast<int32_t>(sizeof(kProfiles) / sizeof(kProfiles[0]));

/* Gia tri mac dinh khi chua co app nao dat */
constexpr int32_t kDefaultVolLevel = 15;
constexpr int32_t kMaxGains = 20;

struct DolbyStream {
    Stream *stream = nullptr;
    pal_stream_callback cb = nullptr;
    uint64_t cookie = 0;
    uint32_t direction = 0;
};

std::mutex g_lock;
bool g_initialized = false;

/* State DAP */
bool g_dolby_enabled = false;
int32_t g_ds_state = 0;          /* dle_ds_state */
int32_t g_profile = 0;           /* dle_profile (index trong kProfiles) */
std::string g_codec_name;        /* dl_dec_type */
int32_t g_geq_gains[kMaxGains] = {};
int32_t g_geq_count = 0;
int32_t g_ieq_gains[kMaxGains] = {};
int32_t g_ieq_count = 0;
int32_t g_ieq_preset = 0;
int32_t g_den_amount = 0;
bool g_game_eq_enabled = false;  /* somc_eq_enable */
int32_t g_vol_level = kDefaultVolLevel;
int32_t g_latest_gain = 0;
bool g_latest_gain_valid = false;
int32_t g_effect_mode = 0;
std::string g_custom_effect;
bool g_effect_enabled = false;

/* App dang phat */
std::string g_focused_app_name;
int32_t g_focused_app_uid = -1;
bool g_prioritized = false;
bool g_game_active = false;  /* game_enhancer_active */

/* Nguon du lieu app uu tien */
std::vector<std::string> g_xml_apps;
std::vector<std::string> g_pri_apps;
bool g_xml_loaded = false;

std::vector<DolbyStream *> g_streams;

void load_xml_whitelist_locked() {
    if (g_xml_loaded) return;
    g_xml_loaded = true;
    g_xml_apps.clear();
    FILE *fp = fopen(kXmlWhitelistPath, "r");
    if (!fp) {
        ALOGW("%s: khong mo duoc %s", __func__, kXmlWhitelistPath);
        return;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return;
    }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 1024 * 1024 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return;
    }
    std::string content(static_cast<size_t>(sz), '\0');
    size_t nr = fread(&content[0], 1, static_cast<size_t>(sz), fp);
    fclose(fp);
    content.resize(nr);

    const std::string open_tag = "<package-name>";
    const std::string close_tag = "</package-name>";
    size_t pos = 0;
    while ((pos = content.find(open_tag, pos)) != std::string::npos) {
        pos += open_tag.size();
        size_t end = content.find(close_tag, pos);
        if (end == std::string::npos) break;
        std::string pkg = content.substr(pos, end - pos);
        if (!pkg.empty()) g_xml_apps.push_back(pkg);
        pos = end + close_tag.size();
    }
    ALOGI("%s: loaded %zu whitelist entries", __func__, g_xml_apps.size());
}

bool match_app_prefix(const std::string &name, const std::vector<std::string> &list) {
    if (name.empty()) return false;
    for (const auto &prefix : list) {
        if (!prefix.empty() && name.compare(0, prefix.size(), prefix) == 0) return true;
    }
    return false;
}

bool is_prioritized_audio_app_locked() {
    if (property_get_bool("vendor.dolby.prioritized_for_debug", false)) return true;
    load_xml_whitelist_locked();
    return match_app_prefix(g_focused_app_name, g_xml_apps) ||
           match_app_prefix(g_focused_app_name, g_pri_apps);
}

bool is_available_effect_ui_3_0_locked() {
    /* 1VII: setting_ui_version = 3 (khong phai 30) moi co day du profile Atmos.
     * Default = 3 (khong phai 0): ROM nay luon dung cau truc 1VII, va blob 1VII
     * dispatch theo version 3 de xu ly profile *_custom. Prop vang mat thi
     * coi nhu 3 de khong roi khoi nhanh custom. */
    return property_get_int32("ro.vendor.audio.setting_ui_version", 3) >= 3;
}

/* Anh xa ten hoac so index profile; -1 = khong hop le */
int32_t profile_index_of(const char *name) {
    if (!name || !name[0]) return -1;
    for (int32_t i = 0; i < kProfileCount; ++i) {
        if (strcmp(name, kProfiles[i]) == 0) return i;
    }
    /* HAL stock gui xuong dang so index, khong phai ten profile */
    char *end = nullptr;
    long v = strtol(name, &end, 0);
    if (end != name && v >= 0 && v < kProfileCount) return static_cast<int32_t>(v);
    return -1;
}

/* Chuyen danh sach gain sang mang int; bo qua ca dau ngoac "[...]" cua HAL */
int32_t parse_gain_list(const char *text, int32_t *out, int32_t max) {
    if (!text || !text[0] || !out || max <= 0) return 0;
    int32_t count = 0;
    const char *p = text;
    while (p && *p && count < max) {
        while (*p == '[' || *p == ']' || *p == ',' || *p == ':' || *p == ' ' ||
               *p == '\t' || *p == '\r' || *p == '\n') {
            ++p;
        }
        if (!*p) break;
        char *end = nullptr;
        long v = strtol(p, &end, 0);
        if (end == p) break;
        out[count++] = static_cast<int32_t>(v);
        p = end;
    }
    return count;
}

std::string format_gain_list(const int32_t *gains, int32_t count) {
    std::string out;
    for (int32_t i = 0; i < count; ++i) {
        if (i) out += ":";
        char buf[16] = {};
        snprintf(buf, sizeof(buf), "%d", gains[i]);
        out += buf;
    }
    return out;
}

DolbyStream *find_stream_locked(Stream *s) {
    for (DolbyStream *ds : g_streams) {
        if (ds->stream == s) return ds;
    }
    return nullptr;
}

}  // namespace

void sony_dolby_init(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_initialized) return;
    g_initialized = true;

    g_profile = 0;
    g_vol_level = kDefaultVolLevel;
    g_effect_mode = 0;
    g_ds_state = 0;
    g_dolby_enabled = false;
    g_ieq_preset = 0;
    g_den_amount = 0;

    /* Doc cau hinh tinh: whitelist app + version UI */
    load_xml_whitelist_locked();
    bool cert_mode = property_get_bool("vendor.audio.dolby.cert_mode", false);
    ALOGI("%s: initialized (ui3.0=%d cert=%d whitelist=%zu)", __func__,
          is_available_effect_ui_3_0_locked() ? 1 : 0, cert_mode ? 1 : 0,
          g_xml_apps.size());
}

void sony_dolby_deinit(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    for (DolbyStream *ds : g_streams) delete ds;
    g_streams.clear();
    g_xml_apps.clear();
    g_pri_apps.clear();
    g_initialized = false;
    ALOGI("%s: deinit", __func__);
}

void sony_dolby_dump(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    ALOGI("\nDolby status\n");
    ALOGI("dle_ds_state=%d", g_ds_state);
    ALOGI("dl_dec_type=%s", g_codec_name.empty() ? "none" : g_codec_name.c_str());
    ALOGI("dle_profile=%d", g_profile);
    ALOGI("dle_geq_gains=%s", format_gain_list(g_geq_gains, g_geq_count).c_str());
    ALOGI("dle_ieq_preset=%d", g_ieq_preset);
    ALOGI("dle_den_amount=%d", g_den_amount);
    ALOGI("is_prioritized_app=%d", g_prioritized ? 1 : 0);
    ALOGI("game_enhancer_active=%d", g_game_active ? 1 : 0);
    ALOGI("focused_app_name: %s", g_focused_app_name.c_str());
    ALOGI("vol_level: %d", g_vol_level);
    ALOGI("latest_gain: 0x%X", g_latest_gain);
    ALOGI("is_game_eq_enabled: %d", g_game_eq_enabled ? 1 : 0);
    ALOGI("effect_mode: %s", g_effect_mode ? "somc" : "off");
    ALOGI("custom_effect: %s", g_custom_effect.c_str());
}

int32_t sony_dolby_get_dap_status(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_dolby_enabled ? 1 : 0;
}

int32_t sony_dolby_get_dap_profile(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_profile;
}

const char *sony_dolby_get_codec_name(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_codec_name.empty() ? "none" : g_codec_name.c_str();
}

int32_t sony_dolby_get_dap_geq_gains(int32_t *gains, size_t max) {
    if (!gains || max == 0) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    int32_t n = g_geq_count;
    if (static_cast<size_t>(n) > max) n = static_cast<int32_t>(max);
    memcpy(gains, g_geq_gains, sizeof(int32_t) * static_cast<size_t>(n));
    return n;
}

int32_t sony_dolby_get_dap_ieq_gains(int32_t *gains, size_t max) {
    if (!gains || max == 0) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    int32_t n = g_ieq_count;
    if (static_cast<size_t>(n) > max) n = static_cast<int32_t>(max);
    memcpy(gains, g_ieq_gains, sizeof(int32_t) * static_cast<size_t>(n));
    return n;
}

int32_t sony_dolby_get_dap_den_amount(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_den_amount;
}

int32_t sony_dolby_get_game_eq_enabled(void) {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_game_eq_enabled ? 1 : 0;
}

int sony_dolby_set_param(void *p) {
    if (!p) return 0;
    auto *parms = static_cast<struct str_parms *>(p);
    int32_t apply_gain = 0;
    bool apply = false;
    {
    std::lock_guard<std::mutex> lock(g_lock);

    char buf[5120] = {};
    int len = 0;
    int val = 0;
    int32_t gain = 0;

    len = str_parms_get_str(parms, "dl_dec_type", buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        g_codec_name = buf;
    }

    if (str_parms_get_int(parms, "stream_music_volume", &val) >= 0) {
        if (val >= 0 && val <= 100) {
            g_vol_level = val;
        }
    }

    if (str_parms_get_int(parms, "game_enhancer_active", &val) >= 0) {
        g_game_active = (val != 0);
    }

    if (str_parms_get_int(parms, "somc_eq_enable", &val) >= 0) {
        g_game_eq_enabled = (val != 0);
    }

    if (str_parms_get_int(parms, "dle_ds_state", &val) >= 0) {
        g_ds_state = val;
        g_dolby_enabled = (val != 0);
    }

    len = str_parms_get_str(parms, "dle_profile", buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        int32_t idx = profile_index_of(buf);
        if (idx >= 0) {
            g_profile = idx;
        } else {
            ALOGW("%s: dle_profile khong hop le '%s'", __func__, buf);
        }
    }

    len = str_parms_get_str(parms, "dle_geq_gains", buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        if (!strcmp(buf, "Default")) {
            g_geq_count = 0;
        } else if (!strcmp(buf, "Updated")) {
            /* Giu nguyen bang gain da co; HAL se cap nhat qua duong khac */
        } else {
            g_geq_count = parse_gain_list(buf, g_geq_gains, kMaxGains);
        }
    }

    if (str_parms_get_int(parms, "dle_ieq_preset", &val) >= 0) {
        g_ieq_preset = val;
    }

    len = str_parms_get_str(parms, "dle_ieq_gains", buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        g_ieq_count = parse_gain_list(buf, g_ieq_gains, kMaxGains);
    }

    if (str_parms_get_int(parms, "dle_den_amount", &val) >= 0) {
        g_den_amount = val;
    }

    len = str_parms_get_str(parms, "package_name", buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        g_focused_app_name = buf;
        g_prioritized = is_prioritized_audio_app_locked();
        ALOGV("%s: tp:%s prioritized=%d", __func__, g_focused_app_name.c_str(),
              g_prioritized ? 1 : 0);
    }

    if (str_parms_get_int(parms, "package_uid", &val) >= 0) {
        g_focused_app_uid = val;
    }

    if (str_parms_get_int(parms, "somc-audioeffect-enable", &val) >= 0) {
        g_effect_enabled = (val != 0);
    }

    if (str_parms_get_int(parms, "somc-audioeffect-mode", &val) >= 0) {
        g_effect_mode = val;
    }

    len = str_parms_get_str(parms, "somc-audioeffect-custom-effect", buf, sizeof(buf));
    if (len >= 0 && len < static_cast<int>(sizeof(buf))) {
        g_custom_effect = buf;
    }

    /* somc-prioritized-apps: danh sach app uu tien do HAL day xuong */
    len = str_parms_get_str(parms, "somc-prioritized-apps", buf, sizeof(buf));
    if (len > 0 && len < static_cast<int>(sizeof(buf))) {
        g_pri_apps.clear();
        std::string copy(buf);
        char *saveptr = nullptr;
        for (char *tok = strtok_r(&copy[0], ",", &saveptr); tok != nullptr;
             tok = strtok_r(nullptr, ",", &saveptr)) {
            if (tok[0]) g_pri_apps.emplace_back(tok);
        }
    }

    /* Volume tong cua thiet bi: chi cap nhat state, MSPP gain di duong rieng */
    if (str_parms_get_int(parms, "update_device_volume", &val) >= 0) {
        g_vol_level = val;
    }
    if (str_parms_get_int(parms, "update_device_volume_all", &val) >= 0) {
        g_vol_level = val;
    }

    /* MSPP gain: HAL gui kem khi doi volume/effect.
     * Khong goi pal_set_param trong luc giu g_lock: ResourceManager::setParameter
     * co the goi nguoc vao Sony duong khac gay deadlock. Chi ghi nhan, apply sau. */
    if (str_parms_get_int(parms, "mspp_linear_gain", &val) >= 0) {
        apply_gain = val;
        // Khi dang o game mode van luu gain de khoi phuc sau nhung khong ap xuong DSP
        apply = !g_game_active;
        g_latest_gain = val;
        g_latest_gain_valid = true;
    }

    } /* het scope g_lock */

    if (apply) {
        int ret = sony_dolby_apply_mspp_gain(apply_gain);
        ALOGI("%s: Dolby gain optimization (ret=%d, gain=%X)", __func__, ret, apply_gain);
    }

    return 0;
}

int sony_dolby_get_param(void *q, void *r) {
    if (!q || !r) return 0;
    auto *query = static_cast<struct str_parms *>(q);
    auto *reply = static_cast<struct str_parms *>(r);
    std::lock_guard<std::mutex> lock(g_lock);

    char val[5120] = {};

    if (str_parms_get_str(query, "dl_dec_type", val, sizeof(val)) >= 0) {
        str_parms_add_str(reply, "dl_dec_type",
                          g_codec_name.empty() ? "none" : g_codec_name.c_str());
    }
    if (str_parms_get_str(query, "dle_ds_state", val, sizeof(val)) >= 0) {
        str_parms_add_str(reply, "dle_ds_state",
                          (!g_game_active && g_ds_state) ? "true" : "false");
    }
    if (str_parms_get_str(query, "dle_profile", val, sizeof(val)) >= 0) {
        str_parms_add_str(reply, "dle_profile", kProfiles[g_profile]);
    }
    if (str_parms_get_str(query, "dle_geq_gains", val, sizeof(val)) >= 0) {
        str_parms_add_str(reply, "dle_geq_gains",
                          format_gain_list(g_geq_gains, g_geq_count).c_str());
    }
    if (str_parms_get_str(query, "dle_ieq_preset", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "dle_ieq_preset", g_ieq_preset);
    }
    if (str_parms_get_str(query, "dle_den_amount", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "dle_den_amount", g_den_amount);
    }
    if (str_parms_get_str(query, "dolby_enable", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "dolby_enable", (!g_game_active && g_dolby_enabled) ? 1 : 0);
    }
    if (str_parms_get_str(query, "somc-audioeffect-enable", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc-audioeffect-enable", g_effect_enabled ? 1 : 0);
    }
    if (str_parms_get_str(query, "somc-audioeffect-mode", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "somc-audioeffect-mode", g_effect_mode);
    }
    if (str_parms_get_str(query, "somc-audioeffect-custom-effect", val, sizeof(val)) >= 0) {
        str_parms_add_str(reply, "somc-audioeffect-custom-effect", g_custom_effect.c_str());
    }
    if (str_parms_get_str(query, "is_dolby_prioritized", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "is_dolby_prioritized", (!g_game_active && g_prioritized) ? 1 : 0);
    }
    if (str_parms_get_str(query, "is_game_eq_enabled", val, sizeof(val)) >= 0) {
        str_parms_add_int(reply, "is_game_eq_enabled", g_game_eq_enabled ? 1 : 0);
    }
    if (str_parms_get_str(query, "dle_profile_list", val, sizeof(val)) >= 0) {
        std::string list;
        for (int32_t i = 0; i < kProfileCount; ++i) {
            if (i) list += ",";
            list += kProfiles[i];
        }
        str_parms_add_str(reply, "dle_profile_list", list.c_str());
    }
    return 0;
}

void sony_dolby_stream_open(Stream *s, pal_stream_callback cb, uint64_t cookie) {
    if (!s) return;
    struct pal_stream_attributes a = {};
    if (s->getStreamAttributes(&a) != 0) return;
    std::lock_guard<std::mutex> lock(g_lock);
    if (find_stream_locked(s)) return;
    auto *ds = new DolbyStream();
    ds->stream = s;
    ds->cb = cb;
    ds->cookie = cookie;
    ds->direction = a.direction;
    g_streams.push_back(ds);
}

void sony_dolby_stream_close(Stream *s) {
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_lock);
    for (auto it = g_streams.begin(); it != g_streams.end(); ++it) {
        if ((*it)->stream == s) {
            delete *it;
            g_streams.erase(it);
            return;
        }
    }
}

void sony_dolby_stream_start(Stream *s) {
    if (!s) return;
    int32_t gain = 0;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        DolbyStream *ds = find_stream_locked(s);
        if (!ds) return;
        if (!g_latest_gain_valid) return;
        gain = g_latest_gain;
    }
    /* Stream bat dau: day lai gain da luu de MSPP khop trang thai UI */
    sony_dolby_apply_mspp_gain(gain);
    ALOGV("%s: re-apply mspp gain 0x%X", __func__, gain);
}

void sony_dolby_device_start(pal_device_id_t dev_id) {
    if (dev_id != PAL_DEVICE_OUT_SPEAKER) return;
    int32_t gain = 0;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (!g_latest_gain_valid) return;
        gain = g_latest_gain;
    }
    sony_dolby_apply_mspp_gain(gain);
    ALOGV("%s: speaker start, apply mspp gain 0x%X", __func__, gain);
}

void sony_dolby_device_stop(pal_device_id_t /*dev_id*/) {
    /* Khong can lam gi: MSPP gain thuoc ve duong device, PAL tu ha khi stop */
}

int sony_dolby_apply_mspp_gain(int32_t gain) {
    /* wsr-debt: ceiling=1VII dung DVL pregain bus (libdlbpreg) + DAP dvla/dvlc/dvle/dvli/dvlo,
     * khong co ai goi pal_set_param(59) o ca 1VII lan EvoX; MSPP param 59 la nhanh chet.
     * upgrade=xac nhan tren 1VII runtime bang capture setParameters; chi noi lai caller khi
     * 1VII that su sinh mspp_linear_gain, khong dung lam dieu kien PASS. */
    /* Goi thang duong PAL de ResourceManager day MSPP xuong mixer cua speaker */
    pal_param_mspp_linear_gain_t payload = {};
    payload.gain = gain;
    int ret = pal_set_param(PAL_PARAM_ID_MSPP_LINEAR_GAIN, &payload, sizeof(payload));
    ALOGI("Set mspp linear gain (gain=0x%X ret=%d)", gain, ret);
    return ret;
}

#endif /* SONYDOLBY_EXT */
